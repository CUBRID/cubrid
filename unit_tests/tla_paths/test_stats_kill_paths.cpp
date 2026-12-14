/*
 * Copyright 2008 Search Solution Corporation
 * Copyright 2016 CUBRID Corporation
 *
 *  Licensed under the Apache License, Version 2.0 (the "License");
 *  you may not use this file except in compliance with the License.
 *  You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 *  Unless required by applicable law or agreed to in writing, software
 *  distributed under the License is distributed on an "AS IS" BASIS,
 *  WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 *  See the License for the specific language governing permissions and
 *  limitations under the License.
 *
 */

/*
 * test_stats_kill_paths.cpp - what another thread reads or reaches of a driver session, driven along the paths of
 * StatsKill
 *
 * The spec (tooling repository docs/tla/CBRD-27430-B2, StatsKill.tla) and its refinement map (MAP.md) describe the row
 * a session publishes into its registry binding, the reader that copies the rows (registry_stats_snapshot) and the
 * administrative kill that shuts a session's descriptor down (registry_shutdown_session), against the session's
 * cleanup. A path file is a TLC counterexample of one cfg. This test boots the server in-process on a database of its
 * own and runs the broker's code in the same process (broker_direct.cpp is compiled in):
 *   s<k>, the session thread of model session k, started by a real handoff (dp, the broker's dispatch of a job the
 *      test queued). Its requests: SReqA and SReqB are update_query_execution_count of a SELECT, run in the session's
 *      thread at its request boundary (parked at stat.count.a between its two counters); SPublish is the login's row
 *      or a GET_DB_VERSION request; SLook is the driver's close of its connection, then the session's end:
 *      adopt.cleanup.found (SLook), .closing (SCleanup), .cleared (SDrain), adopt.finish.erased (SErase),
 *      drv.sess.closed (SClose);
 *   rd, the reader: registry_stats_snapshot, at status.scan.begun and at status.scan.row after each binding (the
 *      path's RRow sessions first, bridge_adoption_status_scan);
 *   k, the killer: registry_shutdown_session of the transaction of the session the path's next KPin names, at
 *      skill.locked and skill.pinned.
 * After every step the code's state is compared with the model's: each live session's slot counters (sa, sb, the
 * thread's as_info), its row (ra, rb, pub), its binding (bfd, users, closing) and the registry (reg, when no scan holds
 * it), the reader's copy (ga, gb), and the kill: a shutdown that reached a descriptor that is not the pinned session's
 * open one (badShut), the shutdowns (shuts).
 *   - a witness path, or a recorded run's path, must be followed state by state;
 *   - a mutant path and a reject path must be left by the code before the end. The same test fails on a build with
 *     the defect planted (the mutant's patch).
 */

#include "model_path.hpp"

#include "adoption.hpp"
#include "boot_sr.h"
#include "connection_defs.h"
#include "critical_section.h"
#include "error_manager.h"
#include "message_catalog.h"
#include "system_parameter.h"
#include "thread_entry.hpp"
#include "thread_manager.hpp"
#include "tz_support.h"
#include "cas_common_execute.h"
#include "cas_common_vars.h"

#include "gtest/gtest.h"

#include "cas_protocol.h"
#include "broker_config.h"
#include "broker_shm.h"
#include "broker_max_heap.h"
#include "broker_direct.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>

extern void bridge_net_server_init (void);
extern bool bridge_brd_dial (const char *db_name);
extern bool bridge_brd_queue_job (int job_id, const char *db_info);
extern void bridge_brd_resync_pending (bool pending);

namespace
{
  namespace adopt = cubconn::adoption;

  std::string g_path_file;
  THREAD_ENTRY *g_boot_thread = nullptr;

  const char *database ()
  {
    const char *name = getenv ("STATS_KILL_PATHS_DB");
    return name != nullptr ? name : "skpdb";
  }

  // the boot of cub_server (net_server_start) without its network layer, as unit_tests/oos boots its server
  void boot ()
  {
    cubthread::initialize (g_boot_thread);
    ASSERT_NE (g_boot_thread, nullptr);
    ASSERT_EQ (msgcat_init (), NO_ERROR);
    ASSERT_EQ (tz_load (), NO_ERROR);
    (void) sysprm_load_and_init (database (), NULL, SYSPRM_LOAD_ALL);
    ASSERT_EQ (sync_initialize_sync_stats (), NO_ERROR);
    ASSERT_EQ (csect_initialize_static_critical_sections (), NO_ERROR);
    CHECK_ARGS check_args = { true, true };
    bridge_net_server_init ();
    ASSERT_EQ (boot_restart_server (g_boot_thread, false, database (), false, &check_args, NULL, true), NO_ERROR);
    // an error of a session that ends dumps its call stack through addr2line, which takes seconds on a loaded host
    prm_set_bool_value (PRM_ID_CALL_STACK_DUMP_ON_ERROR, false);
    prm_set_integer_list_value (PRM_ID_CALL_STACK_DUMP_ACTIVATION, NULL);
  }

  // the broker: its shared memory (a heap copy) and job queue. brd_init reads cubrid.conf as a broker process does;
  // in a server that has booted that reload sets the session parameters through the calling thread's session, which a
  // thread of the test has not, so the broker starts before the server boots
  constexpr int BROKER_JOB_QUEUE_SIZE = 16;
  T_SHM_APPL_SERVER *g_broker_shm = nullptr;
  std::vector<T_MAX_HEAP_NODE> g_broker_queue;
  pthread_mutex_t g_broker_queue_mutex = PTHREAD_MUTEX_INITIALIZER;
  pthread_cond_t g_broker_queue_cond = PTHREAD_COND_INITIALIZER;

  bool start_broker ()
  {
    g_broker_shm = (T_SHM_APPL_SERVER *) calloc (1, sizeof (T_SHM_APPL_SERVER));
    if (g_broker_shm == nullptr)
      {
	return false;
      }
    g_broker_shm->access_mode = READ_WRITE_ACCESS_MODE;
    g_broker_shm->keep_connection = KEEP_CON_ON;
    // the defaults a broker's conf gives what the handoff passes to its sessions (config_snapshot)
    g_broker_shm->session_timeout = 300;
    g_broker_shm->max_string_length = -1;
    g_broker_shm->max_prepared_stmt_count = 2000;
    g_broker_shm->trigger_action_flag = 1;
    g_broker_shm->statement_pooling = 1;
    g_broker_queue.assign (BROKER_JOB_QUEUE_SIZE + 1, T_MAX_HEAP_NODE ());
    return brd_init ("skpbrk", g_broker_shm, 0, "", g_broker_queue.data (), BROKER_JOB_QUEUE_SIZE,
		     &g_broker_queue_mutex, &g_broker_queue_cond) == 0;
  }

  // the names the driver has ready for the next channel thread and the next session thread of the engine
  std::mutex g_names_mutex;
  std::deque<std::string> g_channel_names, g_session_names;
  bool g_dispatching = false;	// dp parks after its HANDOFF is sent (not after a dial's HELLO)

  // the sites each actor parks at; every other site, and every thread the test did not name, passes
  bool parks (const std::string &name, const char *site)
  {
    static const std::set<std::string> reader = { "status.scan.begun", "status.scan.row", "status.scan.half" };
    static const std::set<std::string> killer = { "skill.locked", "skill.pinned" };
    static const std::set<std::string> session =
    {
      "drv.sess.login", "status.pub", "drv.sess.top", "stat.count.a", "adopt.cleanup.found", "adopt.cleanup.closing",
      "adopt.cleanup.cleared", "adopt.finish.erased", "drv.sess.closed"
    };
    if (name == "rd")
      {
	return reader.count (site) != 0;
      }
    if (name == "k")
      {
	return killer.count (site) != 0;
      }
    if (name[0] == 's')
      {
	return session.count (site) != 0;
      }
    if (name == "r")
      {
	return strcmp (site, "adopt.handoff.registered") == 0;
      }
    if (name == "dp")
      {
	return g_dispatching && strcmp (site, "brd.req.sent") == 0;
      }
    return false;
  }

  void on_step (const char *site)
  {
    model_path::scheduler &s = model_path::scheduler::instance ();
    // a session thread comes from the pool (#672): at the start of its next session it takes the name of that one
    if (model_path::scheduler::current ().empty () || strcmp (site, "drv.sess.start") == 0)
      {
	std::deque<std::string> *names = strcmp (site, "adopt.chan.start") == 0 ? &g_channel_names
					 : strcmp (site, "drv.sess.start") == 0 ? &g_session_names : nullptr;
	std::string name;
	if (names != nullptr)
	  {
	    std::lock_guard<std::mutex> lock (g_names_mutex);
	    if (!names->empty ())
	      {
		name = names->front ();
		names->pop_front ();
	      }
	  }
	if (name.empty () && model_path::scheduler::current ().empty ())
	  {
	    return;		// a thread the path does not name
	  }
	if (!name.empty ())
	  {
	    s.bind (name);
	  }
      }
    if (parks (model_path::scheduler::current (), site))
      {
	s.park (site);
      }
  }

  void expect_thread (std::deque<std::string> &names, const std::string &name)
  {
    std::lock_guard<std::mutex> lock (g_names_mutex);
    names.push_back (name);
  }

  // a thread of the test that runs code of the server takes a thread entry of the server
  THREAD_ENTRY *claim_server_entry ()
  {
    THREAD_ENTRY *e = cubthread::get_manager ()->claim_entry ();
    e->register_id ();
    e->type = TT_SERVER;
    e->tran_index = NULL_TRAN_INDEX;
    e->m_status = cubthread::entry::status::TS_RUN;
    e->shutdown = false;
    e->get_error_context ().register_thread_local ();
    return e;
  }

  // the port a driver connects to on this host (the broker's), over the loopback; -1 when it cannot listen
  int loopback_listener (int &port)
  {
    struct sockaddr_in addr;
    socklen_t len = sizeof (addr);
    int on = 1;
    int fd = socket (AF_INET, SOCK_STREAM, 0);
    (void) setsockopt (fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof (on));
    memset (&addr, 0, sizeof (addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl (INADDR_LOOPBACK);
    if (bind (fd, (struct sockaddr *) &addr, sizeof (addr)) != 0 || listen (fd, 32) != 0
	|| getsockname (fd, (struct sockaddr *) &addr, &len) != 0)
      {
	close (fd);
	return -1;
      }
    port = ntohs (addr.sin_port);
    return fd;
  }

  // the rank of a token in the scan the path takes (bridge_adoption_status_scan); a token it does not name goes last
  std::map<std::uint32_t, int> g_scan_rank;

  int scan_rank (std::uint32_t token)
  {
    auto it = g_scan_rank.find (token);
    return it != g_scan_rank.end () ? it->second : 1 << 20;
  }

  class stats_kill_driver
  {
    public:
      explicit stats_kill_driver (const model_path::path &p)
	: m_path (p)
	, m_ns (std::atoi (p.constant ("NS").c_str ()))
      {
	for (const char *name : { "dp", "rd", "k" })
	  {
	    m_actor[name].reset (new model_path::actor (name));
	    THREAD_ENTRY **slot = &m_entries[name];
	    m_actor[name]->post ([slot] { *slot = claim_server_entry (); });
	  }
	m_s.resize (m_ns + 1);
	m_rows.resize (m_ns + 4);
	m_listen = loopback_listener (m_port);
	adopt::bridge_adoption_status_scan (&scan_rank, 0);
	// the broker's channel, dialed before the path: its HELLO and RESYNC are no step of the model
	expect_thread (g_channel_names, "r");
	m_ok = m_listen >= 0 && cubconn::adoption::start (database ()) == NO_ERROR;
	bridge_brd_resync_pending (false);
	if (m_ok)
	  {
	    bool dialed = false;
	    (void) m_actor["dp"]->post ([&dialed] { dialed = bridge_brd_dial (database ()); });
	    m_ok = dialed;
	  }
      }

      ~stats_kill_driver ()
      {
	sched ().uninstall ();
	for (session &v : m_s)
	  {
	    shut (v.client);
	  }
	shut (m_listen);
	for (auto &a : m_actor)
	  {
	    a.second.reset ();
	  }
	adopt::bridge_adoption_status_scan (nullptr, 0);
	cubconn::adoption::stop ();
	for (auto &e : m_entries)
	  {
	    if (e.second != nullptr)
	      {
		e.second->tran_index = NULL_TRAN_INDEX;
		e.second->m_status = cubthread::entry::status::TS_DEAD;
	      }
	  }
      }

      std::size_t follow (std::string &why)
      {
	std::size_t i;
	if (!m_ok)
	  {
	    why = " the adoption manager, the broker's channel or the drivers' port could not be set up";
	    return 0;
	  }
	for (i = 1; i < m_path.steps.size (); i++)
	  {
	    if (getenv ("MODEL_PATH_TRACE") != NULL)
	      {
		std::cerr << "step " << m_path.steps[i].n << " " << m_path.steps[i].action << " " << who (i) << std::endl;
	      }
	    if (!take (i, why) || !compare (m_path.steps[i].state, why))
	      {
		break;
	      }
	  }
	return i;
      }

    private:
      struct session
      {
	int client = -1;
	std::uint32_t token = 0;
	int fd = -1;		// the server's descriptor of its connection
	bool logged = false;	// the login's row is published
	bool closed = false;	// the session closed its descriptor
      };

      static model_path::scheduler &sched ()
      {
	return model_path::scheduler::instance ();
      }

      static void shut (int &fd)
      {
	if (fd >= 0)
	  {
	    close (fd);
	    fd = -1;
	  }
      }

      static std::string at (const std::map<std::string, std::string> &state, const std::string &var, int k)
      {
	std::vector<std::string> e (1);
	for (char ch : state.at (var))
	  {
	    if (ch == ':')
	      {
		e.emplace_back ();
	      }
	    else
	      {
		e.back () += ch;
	      }
	  }
	return k >= 1 && k <= (int) e.size () ? e[k - 1] : "";
      }

      // the session a step is about: the one whose place changed, else the one the reader or the killer came to
      int who (std::size_t i) const
      {
	const std::map<std::string, std::string> &from = m_path.steps[i - 1].state, &to = m_path.steps[i].state;
	for (int s = 1; s <= m_ns; s++)
	  {
	    if (at (from, "pc", s) != at (to, "pc", s))
	      {
		return s;
	      }
	  }
	const std::string &a = m_path.steps[i].action;
	if (a == "RRow")
	  {
	    return std::atoi (to.at ("rs").c_str ());
	  }
	if (a == "KPin")
	  {
	    return std::atoi (to.at ("ks").c_str ());
	  }
	return 0;
      }

      bool at_site (const std::string &name, const char *site, const std::string &got, std::string &why)
      {
	if (got == site)
	  {
	    return true;
	  }
	why = " " + name + " is at '" + got + "', not at " + site;
	return false;
      }

      static std::string arg_char (char c)
      {
	std::string out;
	const uint32_t one = htonl (1);
	out.append ((const char *) &one, 4);
	out.push_back (c);
	return out;
      }

      static bool send_request (int fd, const std::string &req)
      {
	std::string frame (8, '\0');
	const uint32_t n = htonl ((uint32_t) req.size ());
	memcpy (&frame[0], &n, 4);
	frame += req;
	return send (fd, frame.data (), frame.size (), MSG_NOSIGNAL) == (ssize_t) frame.size ();
      }

      static void drain_reply (int fd)
      {
	struct timeval limit = { 3, 0 };
	(void) setsockopt (fd, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof (limit));
	uint32_t n = 0;
	if (recv (fd, &n, 4, MSG_WAITALL) == 4)
	  {
	    std::string body (4 + ntohl (n), '\0');
	    (void) recv (fd, &body[0], body.size (), MSG_WAITALL);
	  }
      }

      bool queue_job (int k, T_MAX_HEAP_NODE &n, std::string &why)
      {
	struct sockaddr_in addr;
	socklen_t len = sizeof (addr);
	memset (&addr, 0, sizeof (addr));
	addr.sin_family = AF_INET;
	addr.sin_addr.s_addr = htonl (INADDR_LOOPBACK);
	addr.sin_port = htons ((unsigned short) m_port);
	session &v = m_s[k];
	v.client = socket (AF_INET, SOCK_STREAM, 0);
	int server_end = -1;
	if (connect (v.client, (struct sockaddr *) &addr, sizeof (addr)) != 0
	    || (server_end = accept (m_listen, NULL, NULL)) < 0)
	  {
	    why = " the driver could not connect";
	    return false;
	  }
	(void) getsockname (v.client, (struct sockaddr *) &addr, &len);
	char info[adopt::DRIVER_DB_INFO_SIZE];
	memset (info, 0, sizeof (info));
	memcpy (info, database (), std::min<std::size_t> (strlen (database ()), 31));
	memcpy (info + 32, "dba", 3);
	memset (&n, 0, sizeof (n));
	n.id = 3100 + k;
	n.clt_sock_fd = server_end;
	n.ip_addr[0] = 127;
	n.ip_addr[3] = 1;
	n.port = ntohs (addr.sin_port);
	memcpy (n.driver_info, "CUBRK", 5);
	n.driver_info[5] = 1;	// CAS_CLIENT_CCI
	n.driver_info[6] = (char) (0x40 | 13);	// CAS_PROTO_INDICATOR | the protocol
	n.driver_info[7] = (char) (0x80 | 0x40);	// BROKER_RENEWED_ERROR_CODE | BROKER_SUPPORT_HOLDABLE_RESULT
	return bridge_brd_queue_job (n.id, info);
      }

      // the scan's order: the sessions the path's RRow steps take after the RBegin at step i, in their order
      void name_scan_order (std::size_t i)
      {
	g_scan_rank.clear ();
	int rank = 0;
	for (std::size_t j = i + 1; j < m_path.steps.size () && m_path.steps[j].action != "REnd"; j++)
	  {
	    if (m_path.steps[j].action == "RRow")
	      {
		const int s = who (j);
		if (s >= 1 && m_s[s].token != 0)
		  {
		    g_scan_rank[m_s[s].token] = rank++;
		  }
	      }
	  }
      }

      // the session's binding as its own thread reads it (false: the thread has no binding, or does not answer)
      bool binding_of (int k, int &fd, int &users, bool &closing, int &tran)
      {
	bool got = false;
	(void) sched ().inject ("s" + std::to_string (k), [&] () { got = adopt::bridge_adoption_current_binding (&fd, &users, &closing, &tran); },
				std::chrono::milliseconds (500));
	return got;
      }

      // the session thread goes on to the site, through the sites it passes on the way (a row published at the end
      // of its request loop)
      bool session_to (int k, const char *site, std::string &why)
      {
	const std::string sn = "s" + std::to_string (k);
	std::string got = sched ().advance (sn);
	for (int hop = 0; hop < 4 && got != site && (got == "status.pub" || got == "drv.sess.top"); hop++)
	  {
	    got = sched ().advance (sn);
	  }
	return at_site (sn, site, got, why);
      }

      bool take (std::size_t i, std::string &why)
      {
	const model_path::step &st = m_path.steps[i];
	const std::string &a = st.action;
	const int k = who (i);
	const std::string sn = "s" + std::to_string (k);

	if (a == "SNew")
	  {
	    T_MAX_HEAP_NODE &n = m_node[k];
	    if (!queue_job (k, n, why))
	      {
		return false;
	      }
	    expect_thread (g_session_names, sn);
	    g_dispatching = true;
	    T_MAX_HEAP_NODE *job = &n;
	    const std::string sent = m_actor["dp"]->post ([job] { brd_dispatch_job (job); });
	    g_dispatching = false;
	    if (!at_site ("dp", "brd.req.sent", sent, why)
		|| !at_site ("r", "adopt.handoff.registered", sched ().site_of ("r"), why))
	      {
		return false;
	      }
	    (void) sched ().advance ("r", std::chrono::milliseconds (100));
	    if (!at_site ("dp", model_path::scheduler::IDLE, sched ().advance ("dp"), why)
		|| !at_site (sn, "drv.sess.login", sched ().site_of (sn), why))
	      {
		return false;
	      }
	    std::vector<std::uint32_t> tokens;
	    (void) adopt::bridge_adoption_registry (&tokens);
	    for (std::uint32_t t : tokens)
	      {
		bool known = false;
		for (const session &v : m_s)
		  {
		    known = known || v.token == t;
		  }
		if (!known)
		  {
		    m_s[k].token = t;
		  }
	      }
	    int users, tran;
	    bool closing;
	    if (m_s[k].token == 0 || !binding_of (k, m_s[k].fd, users, closing, tran))
	      {
		why = " the handoff registered no new session";
		return false;
	      }
	    return true;
	  }
	if (a == "SPublish" && k == 0)
	  {
	    // a publication that changes nothing (the trace's row at the end of a killed session's loop): the session's
	    // next step passes the code's own
	    return true;
	  }
	if (a == "SPublish")
	  {
	    if (!m_s[k].logged)
	      {
		// the login's row
		m_s[k].logged = true;
		if (!at_site (sn, "status.pub", sched ().advance (sn), why))
		  {
		    return false;
		  }
		drain_reply (m_s[k].client);
		return at_site (sn, "drv.sess.top", sched ().advance (sn), why);
	      }
	    if (!send_request (m_s[k].client, std::string (1, (char) CAS_FC_GET_DB_VERSION) + arg_char (0))
		|| !at_site (sn, "status.pub", sched ().advance (sn), why))
	      {
		why += " (a request's row)";
		return false;
	      }
	    drain_reply (m_s[k].client);
	    return at_site (sn, "drv.sess.top", sched ().advance (sn), why);
	  }
	if (a == "SReqA")
	  {
	    return at_site (sn, "stat.count.a", sched ().inject (sn, [] { update_query_execution_count (as_info, CUBRID_STMT_SELECT); }), why);
	  }
	if (a == "SReqB")
	  {
	    return at_site (sn, "drv.sess.top", sched ().advance (sn), why);
	  }
	if (a == "SLook" || a == "SLookP" || a == "Hidden")	// Hidden: the trace's unlogged lookup
	  {
	    shut (m_s[k].client);
	    return session_to (k, "adopt.cleanup.found", why);
	  }
	if (a == "SCleanup")
	  {
	    return session_to (k, "adopt.cleanup.closing", why);
	  }
	if (a == "SDrain")
	  {
	    return session_to (k, "adopt.cleanup.cleared", why);
	  }
	if (a == "SErase")
	  {
	    return session_to (k, "adopt.finish.erased", why);
	  }
	if (a == "SClose")
	  {
	    if (!session_to (k, "drv.sess.closed", why))
	      {
		return false;
	      }
	    m_s[k].closed = true;
	    (void) sched ().advance (sn, std::chrono::milliseconds (100));
	    return true;
	  }
	if (a == "RBegin")
	  {
	    name_scan_order (i);
	    m_reading = true;
	    adopt::session_stat_row *rows = m_rows.data ();
	    const std::size_t max = m_rows.size ();
	    return at_site ("rd", "status.scan.begun", m_actor["rd"]->post ([rows, max] { (void) adopt::registry_stats_snapshot (rows, max); }), why);
	  }
	if (a == "RRow")
	  {
	    const bool half = st.state.at ("rpc") == "half";
	    if (!at_site ("rd", half ? "status.scan.half" : "status.scan.row", sched ().advance ("rd"), why))
	      {
		return false;
	      }
	    m_half = half;
	    if (!half && adopt::bridge_adoption_status_copied (&m_copied) != m_s[k].token)
	      {
		why = " the reader copied another session's row than s" + std::to_string (k);
		return false;
	      }
	    return true;
	  }
	if (a == "RSlotB")
	  {
	    m_half = false;
	    if (!at_site ("rd", "status.scan.row", sched ().advance ("rd"), why))
	      {
		return false;
	      }
	    (void) adopt::bridge_adoption_status_copied (&m_copied);
	    return true;
	  }
	if (a == "REnd")
	  {
	    // the bindings the path reads no row of, then the scan's end
	    std::string site = sched ().advance ("rd");
	    for (int hop = 0; hop <= m_ns + 2 && site == "status.scan.row"; hop++)
	      {
		site = sched ().advance ("rd");
	      }
	    m_reading = false;
	    return at_site ("rd", model_path::scheduler::IDLE, site, why);
	  }
	if (a == "KBegin")
	  {
	    // the transaction the kill is for: the session the path's next KPin names
	    int tran = -1000;
	    for (std::size_t j = i + 1; j < m_path.steps.size () && m_path.steps[j].action != "KEnd"; j++)
	      {
		if (m_path.steps[j].action == "KPin")
		  {
		    const int target = who (j);
		    int fd, users;
		    bool closing;
		    if (target >= 1 && m_s[target].token != 0)
		      {
			(void) binding_of (target, fd, users, closing, tran);
		      }
		    break;
		  }
	      }
	    m_killing = true;
	    return at_site ("k", "skill.locked", m_actor["k"]->post ([tran] { (void) adopt::registry_shutdown_session (tran); }), why);
	  }
	if (a == "KPin")
	  {
	    if (!at_site ("k", "skill.pinned", sched ().advance ("k"), why))
	      {
		return false;
	      }
	    m_ks = k;
	    m_kfd = adopt::bridge_adoption_kill_fd ();
	    return true;
	  }
	if (a == "KShut")
	  {
	    // the shutdown reaches the pinned session's open descriptor, or another
	    m_bad = m_bad || m_s[m_ks].closed || m_kfd != m_s[m_ks].fd;
	    m_shuts++;
	    m_killing = false;
	    return at_site ("k", model_path::scheduler::IDLE, sched ().advance ("k"), why);
	  }
	if (a == "KEnd")
	  {
	    // a kill that found no session ends its scan here; one that shut a session down ended with it (KShut)
	    if (m_killing)
	      {
		m_killing = false;
		return at_site ("k", model_path::scheduler::IDLE, sched ().advance ("k"), why);
	      }
	    return true;
	  }
	why = " no driver for action " + a;
	return false;
      }

      bool expect (const std::map<std::string, std::string> &want, const std::string &var, const std::string &got,
		   std::string &why)
      {
	if (want.at (var) == got)
	  {
	    return true;
	  }
	why = " " + var + ": the model has " + want.at (var) + ", the code " + got;
	return false;
      }

      static std::string join (const std::vector<std::string> &v)
      {
	std::string out;
	for (std::size_t j = 1; j < v.size (); j++)
	  {
	    out += (j > 1 ? ":" : "") + v[j];
	  }
	return out;
      }

      bool compare (const std::map<std::string, std::string> &want, std::string &why)
      {
	// what the code shows of each session that has a thread, the model's value of one that has none
	std::vector<std::string> sa (m_ns + 1), sb (m_ns + 1), ra (m_ns + 1), rb (m_ns + 1), pub (m_ns + 1),
	    users (m_ns + 1), closing (m_ns + 1), bound (m_ns + 1), model_bound (m_ns + 1);
	for (int k = 1; k <= m_ns; k++)
	  {
	    sa[k] = at (want, "sa", k);
	    sb[k] = at (want, "sb", k);
	    ra[k] = at (want, "ra", k);
	    rb[k] = at (want, "rb", k);
	    pub[k] = at (want, "pub", k);
	    users[k] = at (want, "users", k);
	    closing[k] = at (want, "closing", k);
	    model_bound[k] = at (want, "bfd", k) != "0" ? "TRUE" : "FALSE";
	    bound[k] = model_bound[k];
	    if (m_s[k].token == 0 || m_s[k].closed)
	      {
		continue;
	      }
	    const std::string sn = "s" + std::to_string (k);
	    int fd, n, tran;
	    bool c;
	    if (!binding_of (k, fd, n, c, tran))
	      {
		continue;	// erased: its row and binding are the model's
	      }
	    users[k] = std::to_string (n);
	    closing[k] = c ? "TRUE" : "FALSE";
	    bound[k] = fd >= 0 ? "TRUE" : "FALSE";
	    std::int64_t a = 0, b = 0;
	    bool slot = false, published = false;
	    adopt::session_stat_row row;
	    (void) sched ().inject (sn, [&] ()
	    {
	      slot = as_info != nullptr;
	      if (slot)
		{
		  a = as_info->num_queries_processed;
		  b = as_info->num_select_queries;
		}
	      published = adopt::bridge_adoption_current_row (&row);
	    }, std::chrono::milliseconds (500));
	    if (slot)
	      {
		sa[k] = std::to_string (a);
		sb[k] = std::to_string (b);
	      }
	    pub[k] = published ? "TRUE" : "FALSE";
	    if (published)
	      {
		ra[k] = std::to_string (row.num_queries);
		rb[k] = std::to_string (row.num_selects);
	      }
	  }
	bool ok = expect (want, "sa", join (sa), why) && expect (want, "sb", join (sb), why)
		  && expect (want, "ra", join (ra), why) && expect (want, "rb", join (rb), why)
		  && expect (want, "pub", join (pub), why) && expect (want, "users", join (users), why)
		  && expect (want, "closing", join (closing), why);
	if (ok && join (bound) != join (model_bound))
	  {
	    why = " bfd: the model has " + want.at ("bfd") + ", the code's bindings " + join (bound);
	    ok = false;
	  }
	// the registry, when no scan of the code holds registry_mutex
	if (ok && !m_killing && !m_reading)
	  {
	    std::vector<std::uint32_t> tokens;
	    (void) adopt::bridge_adoption_registry (&tokens);
	    std::vector<std::string> reg (m_ns + 1, "FALSE");
	    for (int k = 1; k <= m_ns; k++)
	      {
		for (std::uint32_t t : tokens)
		  {
		    reg[k] = m_s[k].token != 0 && t == m_s[k].token ? "TRUE" : reg[k];
		  }
	      }
	    ok = expect (want, "reg", join (reg), why);
	  }
	// the reader's copy (the mutant read_slot shows its row once it read its second field)
	if (ok && !m_half && want.at ("rpc") != "idle" && m_copied.token != 0)
	  {
	    ok = expect (want, "ga", std::to_string (m_copied.num_queries), why)
		 && expect (want, "gb", std::to_string (m_copied.num_selects), why);
	  }
	return ok && expect (want, "badShut", m_bad ? "TRUE" : "FALSE", why)
	       && expect (want, "shuts", std::to_string (m_shuts), why);
      }

      const model_path::path &m_path;
      const int m_ns;
      std::map<std::string, std::unique_ptr<model_path::actor>> m_actor;
      std::map<std::string, THREAD_ENTRY *> m_entries;
      std::vector<session> m_s;
      std::map<int, T_MAX_HEAP_NODE> m_node;
      std::vector<adopt::session_stat_row> m_rows;
      adopt::session_stat_row m_copied {};
      bool m_half = false;	// the reader is between the two fields of the mutant read_slot
      bool m_killing = false;	// the kill is inside registry_shutdown_session
      bool m_reading = false;	// the reader is inside registry_stats_snapshot
      int m_ks = 0, m_kfd = -1;
      bool m_bad = false;
      int m_shuts = 0;
      int m_listen = -1;
      int m_port = 0;
      bool m_ok = false;
  };
}

TEST (StatsKillPath, Follow)
{
  model_path::path p = model_path::load (g_path_file);
  ASSERT_FALSE (p.steps.empty ()) << g_path_file;
  signal (SIGPIPE, SIG_IGN);
  ASSERT_EQ (er_init (NULL, ER_NEVER_EXIT), NO_ERROR);
  ASSERT_TRUE (start_broker ()) << "the broker did not start";
  ASSERT_NO_FATAL_FAILURE (boot ());
  model_path::scheduler::instance ().install ();
  unit_test_set_step_hook (&on_step);

  std::string why;
  std::size_t followed;
  {
    stats_kill_driver d (p);
    followed = d.follow (why);
    if (followed < p.steps.size () && getenv ("MODEL_PATH_TRACE") != NULL)
      {
	std::cerr << p.cfg << ": left at step " << p.steps[followed].n << " (" << p.steps[followed].action << "):" << why
		  << std::endl;
      }
  }
  (void) xboot_shutdown_server (g_boot_thread, ER_THREAD_FINAL);

  if (p.is_mutant () || p.expect.compare (0, 6, "reject") == 0)
    {
      EXPECT_LT (followed, p.steps.size ()) << p.cfg << ": the code followed the mutant path to the end";
      if (followed < p.steps.size ())
	{
	  std::cout << p.cfg << ": the code left the mutant path at step " << p.steps[followed].n << " ("
		    << p.steps[followed].action << "):" << why << std::endl;
	}
    }
  else
    {
      EXPECT_EQ (followed, p.steps.size ()) << p.cfg << ": diverged at step "
					    << (followed < p.steps.size () ? p.steps[followed].n : 0) << " ("
					    << (followed < p.steps.size () ? p.steps[followed].action : "") << "):" << why;
    }
}

int
main (int argc, char **argv)
{
  ::testing::InitGoogleTest (&argc, argv);
  if (argc != 2)
    {
      std::cerr << "usage: test_stats_kill_paths <path file>" << std::endl;
      return 2;
    }
  g_path_file = argv[1];
  // the adoption sockets of this test's server, away from every other server of the host
  const char *dbs = getenv ("CUBRID_DATABASES");
  static std::string tmp = std::string (dbs != nullptr ? dbs : ".") + "/t";
  (void) mkdir (tmp.c_str (), 0700);
  setenv ("CUBRID_TMP", tmp.c_str (), 1);
  return RUN_ALL_TESTS ();
}
