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
 * test_config_push_paths.cpp - a broker's conf reaching its sessions, driven along the paths of ConfigPush
 *
 * The spec (tooling repository docs/tla/CBRD-27430-B2, ConfigPush.tla) and its refinement map (MAP.md) describe the
 * conf a session of the folded server has: the broker's snapshot of its shared memory in every HANDOFF and in a
 * SESSION_CONFIG to every server after broker_changer changed the memory, the server's latest conf per broker, the
 * session's copy and the copy its thread takes at a request boundary. A path file is a TLC counterexample of one cfg.
 * This test boots the server in-process on a database of its own and runs the broker's code in the same process:
 *   dp, the broker's dispatcher (brd_dispatch_job of a job the test queued): brd.disp.start (DStart), conf.disp.snap
 *      after its snapshot (DSnap), its HANDOFF sent (DSend), its return (DReply, DTimeout by chan.reply.expired);
 *   c, the broker's control thread (control_broadcast through bridge_brd_control): conf.ctl.begin (CStart), its
 *      dial of every server (CDial, conf.ctl.start), conf.ctl.snap (CSnap), a request sent (CSend), conf.ctl.replied
 *      (CReply, CTimeout), its return (CDone);
 *   r<g>, the server's channel threads in the order the broker dialed them: handle_handoff from adopt.handoff.checked
 *      to adopt.handoff.registered (SHandoff; SRefuse by adopt.clients_exceeded), handle_session_config at
 *      conf.handle.begun, conf.write, conf.flag, conf.handle.end (SConfigBegin, SWrite, SFlag, SConfigEnd);
 *   s<k>, the session thread of model session k, logged in as soon as it is handed over; TClear and TRead are a
 *      request's take of the change (conf.take.cleared, conf.take.applied), TFinish its client's end.
 * broker_changer's write of the shared memory is the test's (AChange): the conf version v is LONG_QUERY_TIME 60000 +
 * 1000 v. A seq of the code is the model's by the order the broker took them. After every step the code's state is
 * compared with the model's: the broker's seq and its channels (known), the server's latest conf (lv, lq), each
 * session's place (st), its binding (bv, bq, changed), its thread's copy (hv, hq, tpc), the handler (rl, wph), and
 * whether the control thread answered a push as delivered (cok).
 *   - a witness path, or a recorded run's path, must be followed state by state;
 *   - a mutant path and a reject path must be left by the code before the end. The same test fails on a build with
 *     the defect planted (the mutant's patch).
 */

#include "model_path.hpp"

#include "adoption.hpp"
#include "boot_sr.h"
#include "connection_defs.h"
#include "critical_section.h"
#include "environment_variable.h"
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
#include <fcntl.h>
#include <signal.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <climits>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <regex>
#include <set>
#include <string>
#include <vector>

extern void bridge_net_server_init (void);
extern bool bridge_brd_dial (const char *db_name);
extern bool bridge_brd_queue_job (int job_id, const char *db_info);
extern void bridge_brd_resync_pending (bool pending);
extern bool bridge_brd_restart (void);
extern int bridge_brd_channels (void);
extern int bridge_brd_control (unsigned int op, int log_index, int sql_log_mode);
extern bool bridge_brd_conf (std::uint64_t *seq, std::uint64_t *sql_log_seq, std::uint32_t *seen);
extern int bridge_cas_session_conf (cubconn::adoption::session_config *config, cubconn::adoption::session_log_own *own);

namespace
{
  namespace adopt = cubconn::adoption;

  std::string g_path_file;
  THREAD_ENTRY *g_boot_thread = nullptr;

  const char *database ()
  {
    const char *name = getenv ("CONFIG_PUSH_PATHS_DB");
    return name != nullptr ? name : "cfpdb";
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

  // the model's conf version v of the broker is its LONG_QUERY_TIME, copied verbatim into a session's conf
  constexpr int BASE_LONG_QUERY = 60000;

  int version_of (int long_query_time)
  {
    return (long_query_time - BASE_LONG_QUERY) / 1000;
  }

  // the broker: its shared memory (a heap copy) and job queue, started before the server boots (brd_init reloads
  // cubrid.conf, which in a booted server sets the session parameters through the calling thread's session)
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
    g_broker_shm->session_timeout = 300;
    g_broker_shm->max_string_length = -1;
    g_broker_shm->max_prepared_stmt_count = 2000;
    g_broker_shm->trigger_action_flag = 1;
    g_broker_shm->statement_pooling = 1;
    g_broker_shm->sql_log_mode = SQL_LOG_MODE_ERROR;
    g_broker_shm->long_query_time = BASE_LONG_QUERY;
    g_broker_queue.assign (BROKER_JOB_QUEUE_SIZE + 1, T_MAX_HEAP_NODE ());
    return brd_init ("cfpbrk", max_slots, g_broker_shm, 0, "", g_broker_queue.data (), BROKER_JOB_QUEUE_SIZE,
		     &g_broker_queue_mutex, &g_broker_queue_cond) == 0;
  }

  // the names the driver has ready for the next session thread; channel threads take r1, r2, ... in their order
  std::mutex g_names_mutex;
  std::deque<std::string> g_session_names;
  int g_channels = 0;
  bool g_ctl_sending = false;	// c parks after it sent its request (not after a dial's HELLO)
  bool g_disp_sending = false;	// dp parks after its HANDOFF is sent

  bool parks (const std::string &name, const char *site)
  {
    static const std::set<std::string> reader =
    {
      "conf.handle.asked", "conf.handle.begun", "conf.write", "conf.flag", "conf.handle.end", "adopt.handoff.checked",
      "adopt.handoff.registered"
    };
    static const std::set<std::string> session =
    {
      "drv.sess.login", "status.pub", "drv.sess.top", "conf.take.cleared", "conf.take.applied", "adopt.finish.erased"
    };
    static const std::set<std::string> control = { "conf.ctl.begin", "conf.ctl.start", "conf.ctl.snap", "conf.ctl.replied" };
    static const std::set<std::string> dispatcher = { "brd.disp.start", "conf.disp.read", "conf.disp.snap" };
    if (name[0] == 'r')
      {
	return reader.count (site) != 0;
      }
    if (name[0] == 's')
      {
	return session.count (site) != 0;
      }
    if (name == "c")
      {
	return control.count (site) != 0 || (g_ctl_sending && strcmp (site, "brd.req.sent") == 0);
      }
    if (name == "dp")
      {
	return dispatcher.count (site) != 0 || (g_disp_sending && strcmp (site, "brd.req.sent") == 0);
      }
    return false;
  }

  void on_step (const char *site)
  {
    model_path::scheduler &s = model_path::scheduler::instance ();
    if (model_path::scheduler::current ().empty ())
      {
	std::string name;
	{
	  std::lock_guard<std::mutex> lock (g_names_mutex);
	  if (strcmp (site, "adopt.chan.start") == 0)
	    {
	      name = "r" + std::to_string (++g_channels);
	    }
	  else if (strcmp (site, "drv.sess.start") == 0 && !g_session_names.empty ())
	    {
	      name = g_session_names.front ();
	      g_session_names.pop_front ();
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

  // the rank of a token in the registry walk the path takes; a token it does not name goes last
  std::map<std::uint32_t, int> g_walk_rank;

  int walk_rank (std::uint32_t token)
  {
    auto it = g_walk_rank.find (token);
    return it != g_walk_rank.end () ? it->second : 1 << 20;
  }

  class config_push_driver
  {
    public:
      explicit config_push_driver (const model_path::path &p)
	: m_path (p)
	, m_ns (std::atoi (p.constant ("NS").c_str ()))
	, m_mutant (p.constant ("Mutant"))
      {
	for (const char *name : { "dp", "c" })
	  {
	    m_actor[name].reset (new model_path::actor (name));
	    THREAD_ENTRY **slot = &m_entries[name];
	    m_actor[name]->post ([slot] { *slot = claim_server_entry (); });
	  }
	m_s.resize (m_ns + 1);
	m_listen = loopback_listener (m_port);
	sched ().set_choice ([this] (const std::string &choice, const void *, bool computed)
	{
	  return choice == "chan.reply.expired" ? m_expire : choice == "adopt.clients_exceeded" ? m_refuse : computed;
	});
	adopt::bridge_adoption_status_scan (&walk_rank, 0);
	// no channel before the path (known is empty): the dispatcher and the control thread dial
	m_ok = m_listen >= 0 && cubconn::adoption::start (database ()) == NO_ERROR;
	bridge_brd_resync_pending (false);
	std::uint64_t seq, sql_log_seq;
	std::uint32_t seen;
	m_ok = m_ok && bridge_brd_conf (&seq, &sql_log_seq, &seen);
	m_seq_of[0] = 0;
	m_seq_of[seq] = 0;
      }

      ~config_push_driver ()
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
	    why = " the adoption manager, the broker or the drivers' port could not be set up";
	    return 0;
	  }
	for (i = 1; i < m_path.steps.size (); i++)
	  {
	    if (getenv ("MODEL_PATH_TRACE") != NULL)
	      {
		std::cerr << "step " << m_path.steps[i].n << " " << action_of (i) << " " << session_of (i) << std::endl;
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
	bool live = false;
	bool done = false;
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

      static int num (const std::map<std::string, std::string> &state, const std::string &var)
      {
	return std::atoi (state.at (var).c_str ());
      }

      // the messages of a net value: (kind, session, q) of each
      struct message
      {
	char t;
	int s, q;
      };
      static std::vector<message> messages (const std::string &net)
      {
	std::vector<message> out;
	static const std::regex rec ("\\{[^}]*\\}"), t ("'t': '([HC])'"), s ("'s': ([0-9]+)"), q ("'q': ([0-9]+)");
	for (std::sregex_iterator it (net.begin (), net.end (), rec), end; it != end; ++it)
	  {
	    const std::string r = it->str ();
	    std::smatch mt, ms, mq;
	    if (std::regex_search (r, mt, t) && std::regex_search (r, ms, s) && std::regex_search (r, mq, q))
	      {
		out.push_back ({ mt[1].str ()[0], std::atoi (ms[1].str ().c_str ()), std::atoi (mq[1].str ().c_str ()) });
	      }
	  }
	return out;
      }

      // the action of a step tla2path could not name (an action quantified over messages)
      std::string action_of (std::size_t i) const
      {
	const std::string &a = m_path.steps[i].action;
	if (a != "Next")
	  {
	    return a;
	  }
	const std::map<std::string, std::string> &from = m_path.steps[i - 1].state, &to = m_path.steps[i].state;
	for (int s = 1; s <= m_ns; s++)
	  {
	    if (at (from, "st", s) == "none" && at (to, "st", s) == "live")
	      {
		return "SHandoff";
	      }
	    if (at (from, "st", s) == "none" && at (to, "st", s) == "done")
	      {
		return "SRefuse";
	      }
	  }
	if (from.at ("rl") != to.at ("rl"))
	  {
	    return to.at ("rl") == "0" ? "SConfigEnd" : "SConfigBegin";
	  }
	return a;
      }

      // the session a step is about: the one whose session variables changed, else the dispatcher's
      int session_of (std::size_t i) const
      {
	const std::map<std::string, std::string> &from = m_path.steps[i - 1].state, &to = m_path.steps[i].state;
	for (const char *var : { "st", "tpc", "wph", "changed", "bq", "hq" })
	  {
	    for (int s = 1; s <= m_ns; s++)
	      {
		if (at (from, var, s) != at (to, var, s))
		  {
		    return s;
		  }
	      }
	  }
	return num (to, "ds");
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
	char info[adopt::DRIVER_DB_INFO_SIZE];
	memset (info, 0, sizeof (info));
	memcpy (info, database (), std::min<std::size_t> (strlen (database ()), 31));
	memcpy (info + 32, "dba", 3);
	memset (&n, 0, sizeof (n));
	n.id = 4500 + k;
	n.clt_sock_fd = server_end;
	n.ip_addr[0] = 10;
	n.ip_addr[3] = (unsigned char) k;
	n.port = (unsigned short) (41000 + k);
	memcpy (n.driver_info, "CUBRK", 5);
	n.driver_info[5] = 1;	// CAS_CLIENT_CCI
	n.driver_info[6] = (char) (0x40 | 13);	// CAS_PROTO_INDICATOR | the protocol
	n.driver_info[7] = (char) (0x80 | 0x40);	// BROKER_RENEWED_ERROR_CODE | BROKER_SUPPORT_HOLDABLE_RESULT
	return bridge_brd_queue_job (n.id, info);
      }

      // the model's seq of a seq of the code (-1: one the driver never saw taken)
      int seq_of (std::uint64_t code) const
      {
	auto it = m_seq_of.find (code);
	return it != m_seq_of.end () ? it->second : -1;
      }

      // the broker took a seq in this step: the code's last seq is the model's
      void note_seq (const std::map<std::string, std::string> &want)
      {
	std::uint64_t seq, sql_log_seq;
	std::uint32_t seen;
	if (bridge_brd_conf (&seq, &sql_log_seq, &seen))
	  {
	    m_seq_of[seq] = num (want, "seq");
	  }
      }

      // the walk the path's handler of the message at step i takes: its SWrite sessions in their order
      void name_walk_order (std::size_t i)
      {
	g_walk_rank.clear ();
	int rank = 0;
	for (std::size_t j = i + 1; j < m_path.steps.size () && action_of (j) != "SConfigEnd"; j++)
	  {
	    if (action_of (j) == "SWrite")
	      {
		const int s = session_of (j);
		if (s >= 1 && m_s[s].token != 0 && g_walk_rank.count (m_s[s].token) == 0)
		  {
		    g_walk_rank[m_s[s].token] = rank++;
		  }
	      }
	  }
      }

      // the newest channel thread: the one the broker's last dial made
      std::string newest_reader () const
      {
	return "r" + std::to_string (g_channels);
      }

      // the session's thread after its handoff: its login, the connect reply, the top of its request loop
      bool log_in (int k, std::string &why)
      {
	const std::string sn = "s" + std::to_string (k);
	if (!at_site (sn, "drv.sess.login", sched ().site_of (sn), why)
	    || !at_site (sn, "status.pub", sched ().advance (sn), why))
	  {
	    return false;
	  }
	drain_reply (m_s[k].client);
	return at_site (sn, "drv.sess.top", sched ().advance (sn), why);
      }

      bool to_top (const std::string &sn, std::string site, std::string &why)
      {
	for (int hop = 0; hop < 3 && site == "status.pub"; hop++)
	  {
	    site = sched ().advance (sn);
	  }
	return at_site (sn, "drv.sess.top", site, why);
      }

      bool take (std::size_t i, std::string &why)
      {
	const model_path::step &st = m_path.steps[i];
	const std::string a = action_of (i);
	const int k = session_of (i);
	const std::string sn = "s" + std::to_string (k);
	const std::map<std::string, std::string> &from = m_path.steps[i - 1].state;
	const bool flag_first = m_mutant.find ("flag_before_write") != std::string::npos;

	if (a == "AChange")
	  {
	    g_broker_shm->long_query_time = BASE_LONG_QUERY + 1000 * num (st.state, "shmv");
	    return true;
	  }
	if (a == "BRestart")
	  {
	    if (!bridge_brd_restart ())
	      {
		why = " the broker did not start again";
		return false;
	      }
	    bridge_brd_resync_pending (false);
	    note_seq (st.state);
	    return true;
	  }
	if (a == "DStart")
	  {
	    T_MAX_HEAP_NODE &n = m_node[k];
	    if (!queue_job (k, n, why))
	      {
		return false;
	      }
	    {
	      std::lock_guard<std::mutex> lock (g_names_mutex);
	      g_session_names.push_back (sn);
	    }
	    T_MAX_HEAP_NODE *job = &n;
	    m_disp_session = k;
	    return at_site ("dp", "brd.disp.start", m_actor["dp"]->post ([job] { brd_dispatch_job (job); }), why);
	  }
	if (a == "DSnap")
	  {
	    // the mutant snap_unlocked reads the shared memory, and takes the seq in a second step
	    const bool split_snap = st.state.at ("dpc") == "seqn";
	    if (!at_site ("dp", split_snap ? "conf.disp.read" : "conf.disp.snap", sched ().advance ("dp"), why))
	      {
		return false;
	      }
	    if (!split_snap)
	      {
		note_seq (st.state);
	      }
	    return true;
	  }
	if (a == "DSnapSeq")
	  {
	    if (!at_site ("dp", "conf.disp.snap", sched ().advance ("dp"), why))
	      {
		return false;
	      }
	    note_seq (st.state);
	    return true;
	  }
	if (a == "DSend")
	  {
	    g_disp_sending = true;
	    const std::string sent = sched ().advance ("dp");
	    g_disp_sending = false;
	    if (!at_site ("dp", "brd.req.sent", sent, why))
	      {
		return false;
	      }
	    const std::string reader = newest_reader ();
	    m_handoff_reader[m_disp_session] = reader;
	    return at_site (reader, "adopt.handoff.checked", sched ().site_of (reader), why);
	  }
	if (a == "DReply" || a == "DTimeout")
	  {
	    m_expire = a == "DTimeout";
	    const std::string got = sched ().advance ("dp");
	    m_expire = false;
	    return at_site ("dp", model_path::scheduler::IDLE, got, why);
	  }
	if (a == "SHandoff" || a == "SRefuse")
	  {
	    const std::string reader = m_handoff_reader[k];
	    if (reader.empty ())
	      {
		why = " no channel thread holds the HANDOFF of s" + std::to_string (k);
		return false;
	      }
	    if (a == "SRefuse")
	      {
		m_refuse = true;
		const std::string got = sched ().advance (reader, std::chrono::milliseconds (500));
		m_refuse = false;
		m_s[k].done = true;
		return got != "adopt.handoff.registered" || (why = " the server registered the session", false);
	      }
	    if (!at_site (reader, "adopt.handoff.registered", sched ().advance (reader), why))
	      {
		return false;
	      }
	    (void) sched ().advance (reader, std::chrono::milliseconds (200));	// the ACK, then the channel's next read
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
	    m_s[k].live = true;
	    return log_in (k, why);
	  }
	if (a == "CStart")
	  {
	    m_answered = false;
	    int *result = &m_result;
	    return at_site ("c", "conf.ctl.begin", m_actor["c"]->post ([result]
	    {
	      *result = bridge_brd_control (BRD_CONTROL_CONFIG, 0, 0);
	    }), why);
	  }
	if (a == "CDial")
	  {
	    return at_site ("c", "conf.ctl.start", sched ().advance ("c"), why);
	  }
	if (a == "CSnap")
	  {
	    if (!at_site ("c", "conf.ctl.snap", sched ().advance ("c"), why))
	      {
		return false;
	      }
	    note_seq (st.state);
	    return true;
	  }
	if (a == "CSend")
	  {
	    g_ctl_sending = true;
	    const std::string sent = sched ().advance ("c");
	    g_ctl_sending = false;
	    if (!at_site ("c", "brd.req.sent", sent, why))
	      {
		return false;
	      }
	    const std::string reader = newest_reader ();
	    for (const message &m : messages (st.state.at ("net")))
	      {
		if (m.t == 'C' && m_reader_of.count (m.q) == 0)
		  {
		    m_reader_of[m.q] = reader;
		  }
	      }
	    return at_site (reader, "conf.handle.asked", sched ().site_of (reader), why);
	  }
	if (a == "CReply" || a == "CTimeout" || a == "CFail")	// CFail: the dead channel refuses the request at once
	  {
	    m_expire = a == "CTimeout";
	    const std::string next = sched ().advance ("c");
	    m_expire = false;
	    return at_site ("c", "conf.ctl.replied", next, why);
	  }
	if (a == "CDone")
	  {
	    if (!at_site ("c", model_path::scheduler::IDLE, sched ().advance ("c"), why))
	      {
		return false;
	      }
	    m_answered = true;
	    return true;
	  }
	if (a == "SConfigBegin")
	  {
	    const int q = num (st.state, "rl");
	    const std::string reader = m_reader_of.count (q) != 0 ? m_reader_of[q] : "";
	    if (reader.empty ())
	      {
		why = " no channel thread holds the SESSION_CONFIG";
		return false;
	      }
	    m_handler = reader;
	    m_handler_q = q;
	    name_walk_order (i);
	    return at_site (reader, "conf.handle.begun", sched ().advance (reader), why);
	  }
	if (a == "SWrite")
	  {
	    const bool newer = at (st.state, "wph", k) == "flag";
	    // the planted flag_before_write sets the flag of a newer conf before its write
	    const char *site = flag_first && newer ? "conf.flag" : "conf.write";
	    if (!at_site (m_handler, site, sched ().advance (m_handler), why))
	      {
		return false;
	      }
	    if (flag_first && newer)
	      {
		m_flag_pending = true;
		return true;
	      }
	    m_at = adopt::bridge_adoption_conf_session ();
	    if (m_at != m_s[k].token)
	      {
		why = " the handler came to another session than s" + std::to_string (k);
		return false;
	      }
	    // written: the binding has the message's seq now
	    adopt::session_config config;
	    adopt::session_log_own own;
	    bool flag;
	    (void) sched ().inject (sn, [&] () { (void) adopt::bridge_adoption_current_config (&config, &own, &flag); });
	    m_flag_pending = seq_of (config.seq) == m_handler_q;
	    return true;
	  }
	if (a == "SFlag")
	  {
	    m_flag_pending = false;
	    if (!at_site (m_handler, flag_first ? "conf.write" : "conf.flag", sched ().advance (m_handler), why))
	      {
		return false;
	      }
	    if (flag_first)
	      {
		m_at = adopt::bridge_adoption_conf_session ();
	      }
	    return true;
	  }
	if (a == "SConfigEnd")
	  {
	    if (!at_site (m_handler, "conf.handle.end", sched ().advance (m_handler), why))
	      {
		return false;
	      }
	    (void) sched ().advance (m_handler, std::chrono::milliseconds (100));
	    m_handler.clear ();
	    m_at = 0;
	    return true;
	  }
	if (a == "TClear" || a == "TRead")
	  {
	    const bool first = at (from, "tpc", k) == "run";
	    if (first && !send_request (m_s[k].client, std::string (1, (char) CAS_FC_GET_DB_VERSION) + arg_char (0)))
	      {
		why = " the driver could not send its request";
		return false;
	      }
	    if (!at_site (sn, a == "TClear" ? "conf.take.cleared" : "conf.take.applied", sched ().advance (sn), why))
	      {
		return false;
	      }
	    if (first)
	      {
		return true;
	      }
	    std::string top = sched ().advance (sn);
	    if (top == "conf.take.applied")
	      {
		top = sched ().advance (sn);
	      }
	    drain_reply (m_s[k].client);
	    return to_top (sn, top, why);
	  }
	if (a == "TFinish")
	  {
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
	    m_s[k].done = true;
	    (void) sched ().advance (sn, std::chrono::milliseconds (100));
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

      static std::string join (const std::vector<std::string> &values)
      {
	std::string out;
	for (std::size_t j = 0; j < values.size (); j++)
	  {
	    out += (j > 0 ? ":" : "") + values[j];
	  }
	return out;
      }

      bool compare (const std::map<std::string, std::string> &want, std::string &why)
      {
	std::uint64_t seq, sql_log_seq;
	std::uint32_t seen;
	if (!bridge_brd_conf (&seq, &sql_log_seq, &seen))
	  {
	    why = " no broker";
	    return false;
	  }
	std::vector<std::string> st, bq, bv, changed, tpc, hq, hv, wph;
	for (int k = 1; k <= m_ns; k++)
	  {
	    const std::string sn = "s" + std::to_string (k);
	    const bool live = m_s[k].live && !m_s[k].done;
	    const std::string place = live ? sched ().site_of (sn, std::chrono::milliseconds (20)) : "";
	    adopt::session_config config, copy;
	    adopt::session_log_own own = { 0, 0 }, own_copy = { 0, 0 };
	    bool flag = false, bound = false;
	    if (live)
	      {
		(void) sched ().inject (sn, [&] ()
		{
		  bound = adopt::bridge_adoption_current_config (&config, &own, &flag);
		  (void) bridge_cas_session_conf (&copy, &own_copy);
		});
	      }
	    st.push_back (m_s[k].done ? "done" : live ? "live" : "none");
	    if (!bound)
	      {
		// a session not handed over or ended: the model keeps its last values, which the code does not hold
		bq.push_back (at (want, "bq", k));
		bv.push_back (at (want, "bv", k));
		changed.push_back (at (want, "changed", k));
		hq.push_back (at (want, "hq", k));
		hv.push_back (at (want, "hv", k));
	      }
	    else
	      {
		bq.push_back (std::to_string (seq_of (config.seq)));
		bv.push_back (std::to_string (version_of (config.long_query_time)));
		changed.push_back (flag ? "TRUE" : "FALSE");
		hq.push_back (std::to_string (seq_of (copy.seq)));
		hv.push_back (std::to_string (version_of (copy.long_query_time)));
	      }
	    tpc.push_back (place == "conf.take.cleared" ? "read" : place == "conf.take.applied" ? "clear" : "run");
	    // the handler's place at this session: the model's until the handler comes to it, then its write's flag
	    std::string w = "none";
	    if (!m_handler.empty () && m_s[k].token != 0)
	      {
		const int my_rank = g_walk_rank.count (m_s[k].token) != 0 ? g_walk_rank[m_s[k].token] : 1 << 20;
		const int at_rank = m_at != 0 && g_walk_rank.count (m_at) != 0 ? g_walk_rank[m_at] : -1;
		const std::string model_w = at (want, "wph", k);
		if (my_rank > at_rank && (model_w == "todo" || model_w == "flag"))
		  {
		    w = model_w;	// not come to by the code yet (the planted flag_before_write flags before it writes)
		  }
		else if (my_rank == at_rank && m_flag_pending)
		  {
		    w = "flag";
		  }
	      }
	    wph.push_back (w);
	  }
	bool ok = expect (want, "seq", std::to_string (seq_of (seq)), why)
		  && expect (want, "st", join (st), why)
		  && expect (want, "bq", join (bq), why) && expect (want, "bv", join (bv), why)
		  && expect (want, "changed", join (changed), why) && expect (want, "tpc", join (tpc), why)
		  && expect (want, "hq", join (hq), why) && expect (want, "hv", join (hv), why)
		  && expect (want, "wph", join (wph), why);
	// the broker's channels
	const std::string known = want.at ("known");
	const int model_known = known.empty () ? 0 : (int) split (known, ',').size ();
	if (ok && bridge_brd_channels () != model_known)
	  {
	    why = " known: the model has {" + known + "}, the broker " + std::to_string (bridge_brd_channels ()) + " channels";
	    ok = false;
	  }
	// the server's latest conf of the broker, when no handler holds registry_mutex
	if (ok && m_handler.empty ())
	  {
	    adopt::session_config latest;
	    const bool have = adopt::bridge_adoption_latest ("cfpbrk", &latest);
	    ok = expect (want, "lq", have ? std::to_string (seq_of (latest.seq)) : "0", why)
		 && expect (want, "lv", have ? std::to_string (version_of (latest.long_query_time)) : "0", why);
	  }
	// the push's answer, once the control thread gave it: delivered to every server or not
	if (ok && m_answered && want.at ("cpc") == "idle")
	  {
	    ok = expect (want, "cok", m_result >= 0 ? "TRUE" : "FALSE", why);
	  }
	return ok;
      }

      const model_path::path &m_path;
      const int m_ns;
      const std::string m_mutant;
      std::map<std::string, std::unique_ptr<model_path::actor>> m_actor;
      std::map<std::string, THREAD_ENTRY *> m_entries;
      std::vector<session> m_s;
      std::map<int, T_MAX_HEAP_NODE> m_node;
      std::map<std::uint64_t, int> m_seq_of;	// a seq of the code -> the model's
      std::map<int, std::string> m_reader_of;	// a SESSION_CONFIG's seq -> the channel thread that read it
      std::map<int, std::string> m_handoff_reader;	// a session -> the channel thread that read its HANDOFF
      std::string m_handler;	// the channel thread handling a SESSION_CONFIG
      int m_handler_q = 0;
      std::uint32_t m_at = 0;	// the session the handler came to last
      bool m_flag_pending = false;	// the handler wrote a newer conf (or, planted, set the flag) and owes the other
      int m_disp_session = 0;
      int m_result = 0;
      bool m_answered = false;
      bool m_expire = false;
      bool m_refuse = false;
      int m_listen = -1;
      int m_port = 0;
      bool m_ok = false;
  };
}

TEST (ConfigPushPath, Follow)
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
    config_push_driver d (p);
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
      std::cerr << "usage: test_config_push_paths <path file>" << std::endl;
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
