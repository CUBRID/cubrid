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
 * test_status_rows_paths.cpp - what 'cubrid broker status' reads of the sessions of a DIRECT_HANDOFF broker, driven
 *                              along the paths of StatusRows
 *
 * The spec (tooling repository docs/tla/CBRD-27430-status, StatusRows.tla) and its refinement map (MAP.md) describe
 * the row a session publishes into its registry binding, the server's scan of the rows for a SESSION_STATUS request
 * and the broker's paged listing. A path file is a TLC counterexample of one cfg. This test boots the server
 * in-process on a database of its own, starts the adoption manager, and runs the broker's code in the same process
 * (broker_direct.cpp is compiled into the binary):
 *   s<k>, the session thread the adoption manager makes for model session k (session_thread_run ->
 *      driver_session_run), named at its first site; its driver is a loopback connection of the test that sends a
 *      GET_DB_VERSION (a request with no SQL text) or a PREPARE (one with its text) as the path's next steps say;
 *   r, the server's channel thread of the broker's channel: its HANDOFF (SNew) and its SESSION_STATUS (RBegin ..
 *      RReply, handle_session_status);
 *   dp, the broker's dispatch (brd_dispatch_job of a job the test queued as the peek thread does);
 *   l, the broker's control thread for BRD_CONTROL_STATUS (control_status, through bridge_brd_status).
 * The scan's order, which the model leaves open, is the path's (bridge_adoption_status_scan), and so is the page of
 * a reply (Page). A session's token is its thread's kernel id: StatusRowsPaths makes the sessions in the order of
 * their tokens. After every step the code's state is compared with the model's: the place of each session and its
 * row (ph, rst, rtext), the reader's place (rpc, req) and its copies (cst, ctext), the listing (lpc, listed, after,
 * incomplete).
 *   - a witness path, or a recorded run's path, must be followed state by state;
 *   - a mutant path (the counterexample of the spec with a planted defect) and a reject path must be left by the
 *     code before the end. The same test fails on a build with the defect planted (the mutant's patch).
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
extern bool bridge_brd_status (std::vector<cubconn::adoption::broker_status_row> *rows);

namespace
{
  namespace adopt = cubconn::adoption;

  std::string g_path_file;
  THREAD_ENTRY *g_boot_thread = nullptr;

  const char *database ()
  {
    const char *name = getenv ("STATUS_PATHS_DB");
    return name != nullptr ? name : "stpdb";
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

  bool start_broker (int max_slots)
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
    // the model pages the sessions in the order they started, as the server pages by token: the broker draws 1, 2, 3
    bridge_brd_token_source ([] () -> unsigned int
    {
      static unsigned int next = 0;
      return ++next;
    });
    return brd_init ("stpbrk", max_slots, g_broker_shm, 0, "", g_broker_queue.data (), BROKER_JOB_QUEUE_SIZE,
		     &g_broker_queue_mutex, &g_broker_queue_cond) == 0;
  }

  // the names the driver has ready for the next channel thread and the next session thread of the engine
  std::mutex g_names_mutex;
  std::deque<std::string> g_channel_names, g_session_names;
  bool g_dispatching = false;	// dp parks after its HANDOFF is sent (not after a dial's HELLO)

  // the sites each actor parks at; every other site, and every thread the test did not name, passes
  bool parks (const std::string &name, const char *site)
  {
    static const std::set<std::string> reader =
    {
      "adopt.handoff.registered", "status.scan.asked", "status.scan.begun", "status.scan.row", "status.scan.done",
      "status.reply.sent"
    };
    static const std::set<std::string> session =
    {
      "drv.sess.login", "status.pub", "status.req", "status.sql", "drv.sess.top", "adopt.finish.erased"
    };
    if (name == "r")
      {
	return reader.count (site) != 0;
      }
    if (name[0] == 's')
      {
	return session.count (site) != 0;
      }
    if (name == "l")
      {
	return strcmp (site, "brd.req.sent") == 0 || strcmp (site, "status.list.took") == 0;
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
    if (model_path::scheduler::current ().empty ())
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
	if (name.empty ())
	  {
	    return;		// a thread the path does not name
	  }
	s.bind (name);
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

  class status_driver
  {
    public:
      explicit status_driver (const model_path::path &p)
	: m_path (p)
	, m_ns (std::atoi (p.constant ("NS").c_str ()))
      {
	for (const char *name : { "dp", "l" })
	  {
	    m_actor[name].reset (new model_path::actor (name));
	    THREAD_ENTRY **slot = &m_entries[name];
	    m_actor[name]->post ([slot] { *slot = claim_server_entry (); });
	  }
	m_s.resize (m_ns + 1);
	m_listen = loopback_listener (m_port);
	sched ().set_choice ([this] (const std::string &choice, const void *, bool computed)
	{
	  return choice == "chan.reply.expired" ? m_expire : computed;
	});
	adopt::bridge_adoption_status_scan (&scan_rank, (std::size_t) std::atoi (p.constant ("Page").c_str ()));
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

      ~status_driver ()
      {
	sched ().set_choice (nullptr);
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
	int q = 0;		// the requests its driver sent
	bool gone = false;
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

      static std::vector<std::string> split (const std::string &value, char sep)
      {
	std::vector<std::string> out (1);
	for (char ch : value)
	  {
	    if (ch == sep)
	      {
		out.emplace_back ();
	      }
	    else
	      {
		out.back () += ch;
	      }
	  }
	return out;
      }

      static std::string at (const std::map<std::string, std::string> &state, const std::string &var, int k)
      {
	const std::vector<std::string> e = split (state.at (var), ':');
	return k >= 1 && k <= (int) e.size () ? e[k - 1] : "";
      }

      static std::set<int> set_of (const std::string &value)
      {
	std::set<int> out;
	for (const std::string &e : split (value, ','))
	  {
	    if (!e.empty ())
	      {
		out.insert (std::atoi (e.c_str ()));
	      }
	  }
	return out;
      }

      // the session a step is about: its key, else the one the step took out of the scan's todo, else the one whose
      // place changed
      int who (std::size_t i) const
      {
	const model_path::step &st = m_path.steps[i];
	if (!st.keys.empty ())
	  {
	    return std::atoi (st.keys.front ().c_str ());
	  }
	const std::map<std::string, std::string> &from = m_path.steps[i - 1].state;
	if (st.action == "RRow" || st.action == "RRowP")
	  {
	    std::set<int> before = set_of (from.at ("todo")), after = set_of (st.state.at ("todo"));
	    for (int s : before)
	      {
		if (after.count (s) == 0)
		  {
		    return s;
		  }
	      }
	  }
	for (int s = 1; s <= m_ns; s++)
	  {
	    if (at (from, "ph", s) != at (st.state, "ph", s))
	      {
		return s;
	      }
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

      static std::string arg_str (const std::string &text)
      {
	std::string out;
	const uint32_t n = htonl ((uint32_t) text.size () + 1);
	out.append ((const char *) &n, 4);
	out += text;
	out.push_back ('\0');
	return out;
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

      // one reply of the session (a length, the CAS info, the body), read so that the connection never fills up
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

      // the SQL text of session k's request q: the driver reads the request number back out of a row's text
      static std::string sql_of (int k, int q)
      {
	return "SELECT 's" + std::to_string (k) + "q" + std::to_string (q) + "' FROM db_root";
      }

      // the request number a row's text names: none (""), the text of a request, or the function name alone of the
      // request that runs
      int text_number (int k, const char *sql) const
      {
	if (sql[0] == '\0')
	  {
	    return 0;
	  }
	const std::string mark = "'s" + std::to_string (k) + "q";
	const char *at_mark = strstr (sql, mark.c_str ());
	return at_mark != nullptr ? std::atoi (at_mark + mark.size ()) : m_s[k].q;
      }

      // the job of model session k: a driver connects to the broker and the test queues the job as the peek thread
      // leaves it (its db_info stored under the job's id)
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
	n.id = 3000 + k;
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
	for (std::size_t j = i + 1; j < m_path.steps.size () && m_path.steps[j].action != "RUnlock"; j++)
	  {
	    if (m_path.steps[j].action == "RRow" || m_path.steps[j].action == "RRowP")
	      {
		const int s = who (j);
		if (s >= 1 && m_s[s].token != 0)
		  {
		    g_scan_rank[m_s[s].token] = rank++;
		  }
	      }
	  }
      }

      // the number of SSql steps of session k between step i and its next SEnd: the request it runs has a text
      bool request_has_text (std::size_t i, int k) const
      {
	for (std::size_t j = i + 1; j < m_path.steps.size (); j++)
	  {
	    const std::string &a = m_path.steps[j].action;
	    if ((a == "SSql" || a == "SEnd" || a == "SPub" || a == "SGone") && who (j) == k)
	      {
		return a == "SSql";
	      }
	  }
	return false;
      }

      // the thread that runs no model step goes on to its next wait: it parks nowhere, or at the next site it parks at
      void release (const std::string &name)
      {
	(void) sched ().advance (name, std::chrono::milliseconds (100));
      }

      bool take (std::size_t i, std::string &why)
      {
	const model_path::step &st = m_path.steps[i];
	const std::string &a = st.action;
	const int k = who (i);
	const std::string sn = "s" + std::to_string (k);
	const std::map<std::string, std::string> &from = m_path.steps[i - 1].state;

	if (a == "SNew" || a == "SNewP")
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
	    release ("r");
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
	    if (m_s[k].token == 0)
	      {
		why = " the handoff registered no new session";
		return false;
	      }
	    return true;
	  }
	if (a == "SPub" && at (from, "ph", k) == "new")
	  {
	    return first (k, why);
	  }
	if (a == "SFirst")
	  {
	    return first (k, why);
	  }
	if (a == "SBegin")
	  {
	    m_s[k].q++;
	    const std::string req = request_has_text (i, k)
				    ? std::string (1, (char) CAS_FC_PREPARE) + arg_str (sql_of (k, m_s[k].q)) + arg_char (0)
				    + arg_char (0)
				    : std::string (1, (char) CAS_FC_GET_DB_VERSION) + arg_char (0);
	    if (!send_request (m_s[k].client, req))
	      {
		why = " the driver could not send its request";
		return false;
	      }
	    return at_site (sn, "status.req", sched ().advance (sn), why);
	  }
	if (a == "SSql")
	  {
	    return at_site (sn, "status.sql", sched ().advance (sn), why);
	  }
	if (a == "SEnd" || a == "SPub")
	  {
	    if (!at_site (sn, "status.pub", sched ().advance (sn), why))
	      {
		return false;
	      }
	    drain_reply (m_s[k].client);
	    return at_site (sn, "drv.sess.top", sched ().advance (sn), why);
	  }
	if (a == "SGone")
	  {
	    // the driver closes its connection: the session's read fails, its row is published again (SAgain) and the
	    // session signs off
	    shut (m_s[k].client);
	    std::string site = sched ().advance (sn);
	    for (int hop = 0; hop < 4 && site != "adopt.finish.erased" && !site.empty (); hop++)
	      {
		site = sched ().advance (sn);
	      }
	    if (!at_site (sn, "adopt.finish.erased", site, why))
	      {
		return false;
	      }
	    m_s[k].gone = true;
	    release (sn);
	    return true;
	  }
	if (a == "LBegin")
	  {
	    m_rows.clear ();
	    m_page_from = 0;
	    m_page_taken = false;
	    m_lpc = "ask";
	    std::vector<adopt::broker_status_row> *rows = &m_rows;
	    bool *complete = &m_complete;
	    if (!at_site ("l", "brd.req.sent", m_actor["l"]->post ([rows, complete] { *complete = bridge_brd_status (rows); }),
			  why))
	      {
		return false;
	      }
	    return at_site ("r", "status.scan.asked", sched ().site_of ("r"), why);
	  }
	if (a == "RBegin")
	  {
	    name_scan_order (i);
	    return at_site ("r", "status.scan.begun", sched ().advance ("r"), why);
	  }
	if (a == "RRow" || a == "RRowP")
	  {
	    if (!at_site ("r", "status.scan.row", sched ().advance ("r"), why))
	      {
		return false;
	      }
	    adopt::session_stat_row row;
	    const std::uint32_t token = adopt::bridge_adoption_status_copied (&row);
	    if (token != m_s[k].token)
	      {
		why = " the scan read another session than s" + std::to_string (k);
		return false;
	      }
	    if (row.token != 0)
	      {
		m_cst[k] = row.status == adopt::SESSION_BUSY ? "busy" : "wait";
		m_ctext[k] = text_number (k, row.sql);
	      }
	    return true;
	  }
	if (a == "RUnlock")
	  {
	    return at_site ("r", "status.scan.done", sched ().advance ("r"), why);
	  }
	if (a == "RReply")
	  {
	    if (!at_site ("r", "status.reply.sent", sched ().advance ("r"), why))
	      {
		return false;
	      }
	    if (m_lpc == "ask")
	      {
		m_lpc = "got";
		m_page_taken = false;	// the model's pg is this reply's page, which the broker has not read
	      }
	    release ("r");
	    return true;
	  }
	if (a == "LTake")
	  {
	    m_page_from = m_rows.size ();
	    m_page_taken = true;
	    if (!at_site ("l", "status.list.took", sched ().advance ("l"), why))
	      {
		return false;
	      }
	    const std::string next = sched ().advance ("l");
	    if (next == "brd.req.sent")
	      {
		m_lpc = "ask";
		return at_site ("r", "status.scan.asked", sched ().site_of ("r"), why);
	      }
	    m_lpc = "done";
	    return at_site ("l", model_path::scheduler::IDLE, next, why);
	  }
	if (a == "LTimeout")
	  {
	    m_expire = true;
	    const std::string next = sched ().advance ("l");
	    m_expire = false;
	    m_lpc = "done";
	    return at_site ("l", model_path::scheduler::IDLE, next, why);
	  }
	why = " no driver for action " + a;
	return false;
      }

      // the login done, the session publishes its first row and goes to the top of its request loop
      bool first (int k, std::string &why)
      {
	const std::string sn = "s" + std::to_string (k);
	if (!at_site (sn, "status.pub", sched ().advance (sn), why))
	  {
	    return false;
	  }
	drain_reply (m_s[k].client);	// the connect reply
	return at_site (sn, "drv.sess.top", sched ().advance (sn), why);
      }

      // the session's row as its own thread reads it: the place (ph), the state (rst) and the text's request (rtext)
      void session_state (int k, std::string &ph, std::string &rst, int &rtext)
      {
	if (m_s[k].gone)
	  {
	    ph = "gone";
	    return;
	  }
	if (m_s[k].token == 0)
	  {
	    ph = "none";
	    return;
	  }
	adopt::session_stat_row row;
	bool published = false;
	(void) sched ().inject ("s" + std::to_string (k), [&row, &published] { published = adopt::bridge_adoption_current_row (&row); });
	if (!published)
	  {
	    ph = "new";
	    return;
	  }
	rst = row.status == adopt::SESSION_BUSY ? "busy" : "wait";
	rtext = text_number (k, row.sql);
	const bool texted = strstr (row.sql, ("'s" + std::to_string (k) + "q").c_str ()) != nullptr;
	ph = rst == "wait" ? "wait" : texted ? "texted" : "named";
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

      std::string join (const std::vector<std::string> &values, const char *sep) const
      {
	std::string out;
	for (std::size_t j = 0; j < values.size (); j++)
	  {
	    out += (j > 0 ? sep : "") + values[j];
	  }
	return out;
      }

      bool compare (const std::map<std::string, std::string> &want, std::string &why)
      {
	std::vector<std::string> ph, rst, rtext, cst, ctext;
	for (int k = 1; k <= m_ns; k++)
	  {
	    std::string p, s = at (want, "rst", k);
	    int t = std::atoi (at (want, "rtext", k).c_str ());
	    session_state (k, p, s, t);
	    ph.push_back (p);
	    rst.push_back (s);
	    rtext.push_back (std::to_string (t));
	    cst.push_back (m_cst.count (k) != 0 ? m_cst[k] : "wait");
	    ctext.push_back (std::to_string (m_ctext.count (k) != 0 ? m_ctext[k] : 0));
	  }
	const std::string r = sched ().site_of ("r", std::chrono::milliseconds (20));
	const std::string rpc = r == "status.scan.begun" || r == "status.scan.row" ? "scan" : r == "status.scan.done" ? "cut"
				: "idle";
	std::set<int> listed, page;
	int after = 0;
	bool dup = false;
	for (std::size_t j = 0; j < m_rows.size (); j++)
	  {
	    const int k = number_of (m_rows[j].row.token);
	    dup = dup || listed.count (k) != 0;
	    listed.insert (k);
	    after = k;
	    if (j >= m_page_from)
	      {
		page.insert (k);
	      }
	  }
	bool ok = expect (want, "ph", join (ph, ":"), why) && expect (want, "rst", join (rst, ":"), why)
		  && expect (want, "rtext", join (rtext, ":"), why) && expect (want, "cst", join (cst, ":"), why)
		  && expect (want, "ctext", join (ctext, ":"), why) && expect (want, "rpc", rpc, why)
		  && expect (want, "req", r == "status.scan.asked" ? "TRUE" : "FALSE", why)
		  && expect (want, "lpc", m_lpc, why) && expect_set (want, "listed", listed, why)
		  && expect (want, "after", std::to_string (after), why)
		  && expect (want, "dup", dup ? "TRUE" : "FALSE", why)
		  && expect (want, "incomplete", m_lpc == "done" && !m_complete ? "TRUE" : "FALSE", why);
	// the page the broker took last: the rows its last LTake appended (pg keeps the reply until the next one)
	return ok && (!m_page_taken || expect_set (want, "pg", page, why));
      }

      // the model's number of a session's token (0: a token of no session of the path)
      int number_of (std::uint32_t token) const
      {
	for (int k = 1; k <= m_ns; k++)
	  {
	    if (m_s[k].token == token)
	      {
		return k;
	      }
	  }
	return 0;
      }

      bool expect_set (const std::map<std::string, std::string> &want, const std::string &var, const std::set<int> &got,
		       std::string &why)
      {
	if (set_of (want.at (var)) == got)
	  {
	    return true;
	  }
	std::vector<std::string> values;
	for (int k : got)
	  {
	    values.push_back (std::to_string (k));
	  }
	why = " " + var + ": the model has " + want.at (var) + ", the code " + join (values, ",");
	return false;
      }

      const model_path::path &m_path;
      const int m_ns;
      std::map<std::string, std::unique_ptr<model_path::actor>> m_actor;
      std::map<std::string, THREAD_ENTRY *> m_entries;
      std::vector<session> m_s;
      std::map<int, T_MAX_HEAP_NODE> m_node;
      std::map<int, std::string> m_cst;
      std::map<int, int> m_ctext;
      std::vector<adopt::broker_status_row> m_rows;
      std::size_t m_page_from = 0;	// the first row of the broker's last page
      bool m_page_taken = false;	// a page was taken: the model's pg is the broker's last page
      std::string m_lpc = "idle";
      bool m_complete = true;
      bool m_expire = false;
      int m_listen = -1;
      int m_port = 0;
      bool m_ok = false;
  };
}

TEST (StatusRowsPath, Follow)
{
  model_path::path p = model_path::load (g_path_file);
  ASSERT_FALSE (p.steps.empty ()) << g_path_file;
  signal (SIGPIPE, SIG_IGN);
  ASSERT_EQ (er_init (NULL, ER_NEVER_EXIT), NO_ERROR);
  ASSERT_TRUE (start_broker (std::atoi (p.constant ("NS").c_str ()) + 2)) << "the broker did not start";
  ASSERT_NO_FATAL_FAILURE (boot ());
  model_path::scheduler::instance ().install ();
  unit_test_set_step_hook (&on_step);

  std::string why;
  std::size_t followed;
  {
    status_driver d (p);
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
      // the defect's path must be left before its last state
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
      std::cerr << "usage: test_status_rows_paths <path file>" << std::endl;
      return 2;
    }
  g_path_file = argv[1];
  // the adoption sockets of this test's server, away from every other server of the host: the broker's listing
  // dials every server whose socket is in the directory
  const char *dbs = getenv ("CUBRID_DATABASES");
  static std::string tmp = std::string (dbs != nullptr ? dbs : ".") + "/t";
  (void) mkdir (tmp.c_str (), 0700);
  setenv ("CUBRID_TMP", tmp.c_str (), 1);
  return RUN_ALL_TESTS ();
}
