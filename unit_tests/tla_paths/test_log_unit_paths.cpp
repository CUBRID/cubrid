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
 * test_log_unit_paths.cpp - which sessions of a broker write the SQL log, driven along the paths of LogUnit
 *
 * The spec (tooling repository docs/tla/CBRD-27430-I9, LogUnit.tla) and its refinement map (MAP.md) describe the
 * broker's SQL_LOG conf and a session's own SQL_LOG mode: the broker's shared memory, its snapshots and their seq,
 * the SESSION_CONFIG and SESSION_LOG a server handles into its sessions' bindings, and the copies a session's thread
 * takes at a request boundary. A path file is a TLC counterexample of one cfg. This test boots the server in-process on
 * a database of its own and runs the broker's code in the same process (broker_direct.cpp is compiled in):
 *   s<k>, the session thread of model session k (driver_session_run), started by a real handoff (dp, the broker's
 *      dispatch of a job the test queued) and named at its first site; its driver is a loopback connection of the
 *      test, which sends a GET_DB_VERSION at the request boundary where the path takes the session's copies;
 *   r<g>, the server's channel threads in the order the broker dialed them: SESSION_CONFIG and SESSION_LOG;
 *   c, the broker's control thread (control_broadcast, through bridge_brd_control).
 * broker_changer's write of the shared memory is the test's (AChangeSql, AChangeOther): the SQL_LOG conf c of the
 * model is a mode (ERROR for 0, NOTICE for 1) with SQL_LOG_CLIENT_IP leaving out the last session (odd c) or
 * SQL_LOG_USER leaving out the first (even c); a change for one session k is the mode TIMEOUT (k = 1) or ALL (k = 2).
 * A seq of the code (microseconds of the broker's start, then one more per snapshot) is the model's by the order the
 * broker took them. The registry's walk order, which the model leaves open, is the path's. After every step the code's
 * state is compared with the model's: the broker's seq, sql_log_seq and seen count, each session's place (st), its
 * binding (bq, bsq, bv, boq, bok, changed), its thread's copies (hq, hsq, hv, hoq, hok) and what it writes (eff), the
 * server's handler (rl, wph) and the answer to broker_changer (caff).
 *   - a witness path, or a recorded run's path, must be followed state by state;
 *   - a mutant path (the counterexample of the spec with a planted defect) must be left by the code before the end.
 *     The same test fails on a build with the defect planted (the mutant's patch).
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
    const char *name = getenv ("LOG_UNIT_PATHS_DB");
    return name != nullptr ? name : "lupdb";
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

  // the model's SQL_LOG confs and changes for one session as modes of the code
  constexpr int CONF_MODE[] = { SQL_LOG_MODE_ERROR, SQL_LOG_MODE_NOTICE };
  constexpr int OWN_MODE[] = { 0, SQL_LOG_MODE_TIMEOUT, SQL_LOG_MODE_ALL };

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
    g_broker_shm->sql_log_mode = CONF_MODE[0];
    g_broker_shm->long_query_time = 60000;
    g_broker_queue.assign (BROKER_JOB_QUEUE_SIZE + 1, T_MAX_HEAP_NODE ());
    return brd_init ("lupbrk", max_slots, g_broker_shm, 0, "", g_broker_queue.data (), BROKER_JOB_QUEUE_SIZE,
		     &g_broker_queue_mutex, &g_broker_queue_cond) == 0;
  }

  // the names the driver has ready for the next session thread; channel threads take r1, r2, ... in their order
  std::mutex g_names_mutex;
  std::deque<std::string> g_session_names;
  int g_channels = 0;
  bool g_ctl_sending = false;	// c parks after it sent its request (not after a dial's HELLO)

  bool parks (const std::string &name, const char *site)
  {
    static const std::set<std::string> reader =
    {
      "conf.handle.asked", "conf.handle.begun", "conf.write", "conf.flag", "conf.handle.end"
    };
    static const std::set<std::string> session =
    {
      "drv.sess.login", "status.pub", "drv.sess.top", "conf.take.cleared", "conf.take.applied", "adopt.finish.erased"
    };
    static const std::set<std::string> control = { "conf.ctl.start", "conf.ctl.snap", "conf.ctl.replied" };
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

  class log_unit_driver
  {
    public:
      explicit log_unit_driver (const model_path::path &p)
	: m_path (p)
	, m_ns (std::atoi (p.constant ("NS").c_str ()))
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
	  return choice == "chan.reply.expired" ? m_expire : computed;
	});
	adopt::bridge_adoption_status_scan (&walk_rank, 0);
	m_ok = m_listen >= 0 && cubconn::adoption::start (database ()) == NO_ERROR;
	bridge_brd_resync_pending (false);
	if (m_ok)
	  {
	    bool dialed = false;
	    (void) m_actor["dp"]->post ([&dialed] { dialed = bridge_brd_dial (database ()); });
	    m_ok = dialed;
	  }
	// the model's seq 0 is the broker's seq after its start, and its sql_log_seq; 0 stays 0 (no own mode)
	m_seq_of[0] = 0;
	std::uint64_t seq, sql_log_seq;
	std::uint32_t seen;
	m_ok = m_ok && bridge_brd_conf (&seq, &sql_log_seq, &seen);
	m_seq_of[seq] = 0;
      }

      ~log_unit_driver ()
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
		std::cerr << "step " << m_path.steps[i].n << " " << m_path.steps[i].action << std::endl;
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

      // the seqs (q) of the messages of a net value
      static std::set<int> messages (const std::string &net)
      {
	std::set<int> out;
	static const std::regex q ("'q': ([0-9]+)");
	for (std::sregex_iterator it (net.begin (), net.end (), q), end; it != end; ++it)
	  {
	    out.insert (std::atoi ((*it)[1].str ().c_str ()));
	  }
	return out;
      }

      // the session a step is about: the one whose session variables changed, else the step's first key
      int session_of (std::size_t i) const
      {
	const std::map<std::string, std::string> &from = m_path.steps[i - 1].state, &to = m_path.steps[i].state;
	for (const char *var : { "st", "tpc", "wph", "changed", "eff" })
	  {
	    for (int s = 1; s <= m_ns; s++)
	      {
		if (at (from, var, s) != at (to, var, s))
		  {
		    return s;
		  }
	      }
	  }
	const std::vector<std::string> &keys = m_path.steps[i].keys;
	return keys.empty () ? 0 : std::atoi (keys.front ().c_str ());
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

      // the job of model session k: its user (dba for the first, public for the others) and its address 10.0.0.k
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
	const char *user = k == 1 ? "dba" : "public";
	memcpy (info + 32, user, strlen (user));
	memset (&n, 0, sizeof (n));
	n.id = 4000 + k;
	n.clt_sock_fd = server_end;
	n.ip_addr[0] = 10;
	n.ip_addr[3] = (unsigned char) k;
	n.port = (unsigned short) (40000 + k);
	memcpy (n.driver_info, "CUBRK", 5);
	n.driver_info[5] = 1;	// CAS_CLIENT_CCI
	n.driver_info[6] = (char) (0x40 | 13);	// CAS_PROTO_INDICATOR | the protocol
	n.driver_info[7] = (char) (0x80 | 0x40);	// BROKER_RENEWED_ERROR_CODE | BROKER_SUPPORT_HOLDABLE_RESULT
	return bridge_brd_queue_job (n.id, info);
      }

      // the broker's SQL_LOG conf c in its shared memory, as admin_conf_change writes it, and its change count
      void write_conf (int c)
      {
	g_broker_shm->sql_log_mode = CONF_MODE[c % 2];
	g_broker_shm->sql_log_user[0] = '\0';
	g_broker_shm->sql_log_client_ip[0] = '\0';
	if (c % 2 == 1)
	  {
	    std::string ips;
	    for (int s = 1; s < m_ns; s++)
	      {
		ips += (ips.empty () ? "" : ",") + std::string ("10.0.0.") + std::to_string (s);
	      }
	    snprintf (g_broker_shm->sql_log_client_ip, sizeof (g_broker_shm->sql_log_client_ip), "%s",
		      ips.empty () ? "192.0.2.1" : ips.c_str ());
	  }
	else if (c > 0)
	  {
	    snprintf (g_broker_shm->sql_log_user, sizeof (g_broker_shm->sql_log_user), "public");
	  }
	g_broker_shm->sql_log_change_count++;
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

      static int conf_of_mode (int mode)
      {
	return mode == CONF_MODE[0] ? 0 : mode == CONF_MODE[1] ? 1 : -1;
      }

      static int own_of_mode (int mode)
      {
	return mode == OWN_MODE[1] ? 1 : mode == OWN_MODE[2] ? 2 : 0;
      }

      // what the session writes as the model names it: 0 nothing, c + 1 the broker's conf c, 100 + k change k
      static int eff_of_mode (int mode)
      {
	return mode == SQL_LOG_MODE_NONE ? 0 : conf_of_mode (mode) >= 0 ? conf_of_mode (mode) + 1 : 100 + own_of_mode (mode);
      }

      // the walk the path's handler of the message at step i takes: its HWrite sessions in their order
      void name_walk_order (std::size_t i)
      {
	g_walk_rank.clear ();
	int rank = 0;
	for (std::size_t j = i + 1; j < m_path.steps.size () && m_path.steps[j].action != "HEnd"; j++)
	  {
	    if (m_path.steps[j].action == "HWrite" || m_path.steps[j].action == "HFlagFirst")
	      {
		const int s = session_of (j);
		if (s >= 1 && m_s[s].token != 0 && g_walk_rank.count (m_s[s].token) == 0)
		  {
		    g_walk_rank[m_s[s].token] = rank++;
		  }
	      }
	  }
      }

      // the action of a step tla2path could not name (an action quantified over messages or requests)
      std::string action_of (std::size_t i) const
      {
	const std::string &a = m_path.steps[i].action;
	if (a != "Next" && a != "NextP")
	  {
	    return a;
	  }
	const std::map<std::string, std::string> &from = m_path.steps[i - 1].state, &to = m_path.steps[i].state;
	if (from.at ("cpc") == "idle" && to.at ("cpc") == "snap")
	  {
	    return to.at ("ckind") == "T" ? "CStartTarget" : "CStartPush";
	  }
	if (from.at ("rl") != to.at ("rl"))
	  {
	    return "HBegin";
	  }
	return a;
      }

      // the session's request ended: it publishes its row (registry_publish_stats) and waits at the top of its loop
      bool to_top (const std::string &sn, std::string site, std::string &why)
      {
	for (int hop = 0; hop < 3 && site == "status.pub"; hop++)
	  {
	    site = sched ().advance (sn);
	  }
	return at_site (sn, "drv.sess.top", site, why);
      }

      // the sessions the message of step i names, by what the code has: a conf names every live session of the
      // broker, a change for one session the session whose row has the log number
      std::set<int> named_by (std::size_t i)
      {
	std::set<int> out;
	const std::map<std::string, std::string> &st = m_path.steps[i].state;
	const std::string rm = st.at ("rm");
	const bool conf = rm.find ("'t': 'C'") != std::string::npos;
	static const std::regex id ("'id': ([0-9]+)");
	std::smatch mid;
	const int log_index = std::regex_search (rm, mid, id) ? std::atoi (mid[1].str ().c_str ()) : 0;
	for (int k = 1; k <= m_ns; k++)
	  {
	    if (m_s[k].token == 0 || m_s[k].done)
	      {
		continue;
	      }
	    adopt::session_stat_row row;
	    bool published = false;
	    (void) sched ().inject ("s" + std::to_string (k), [&row, &published] { published = adopt::bridge_adoption_current_row (&row); });
	    if (conf || (published && row.log_index == log_index))
	      {
		out.insert (k);
	      }
	  }
	return out;
      }

      bool take (std::size_t i, std::string &why)
      {
	const model_path::step &st = m_path.steps[i];
	const std::string a = action_of (i);
	const int k = session_of (i);
	const std::string sn = "s" + std::to_string (k);
	const std::map<std::string, std::string> &from = m_path.steps[i - 1].state;

	if (a == "AChangeSql")
	  {
	    write_conf (num (st.state, "shmc"));
	    return true;
	  }
	if (a == "AChangeOther")
	  {
	    g_broker_shm->long_query_time += 1000;	// any other parameter of the broker
	    return true;
	  }
	if (a == "ATarget")
	  {
	    return true;	// the request waits on the control socket until the control thread takes it
	  }
	if (a == "BRestart")
	  {
	    if (!bridge_brd_restart ())
	      {
		why = " the broker did not start again";
		return false;
	      }
	    note_seq (st.state);
	    return true;
	  }
	if (a == "CStartPush" || a == "CStartTarget")
	  {
	    m_answered = false;
	    int *result = &m_result;
	    const unsigned int op = a == "CStartPush" ? BRD_CONTROL_CONFIG : BRD_CONTROL_SESSION_LOG;
	    const int log_index = std::atoi (st.state.at ("ct.id").c_str ());
	    const int mode = OWN_MODE[std::atoi (st.state.at ("ct.k").c_str ())];
	    return at_site ("c", "conf.ctl.start", m_actor["c"]->post ([result, op, log_index, mode]
	    {
	      *result = bridge_brd_control (op, log_index, mode);
	    }), why);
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
	    // the message is with the thread of the broker's live channel, which read it
	    const std::string reader = "r" + std::to_string (g_channels);
	    for (int q : messages (st.state.at ("net")))
	      {
		if (m_reader_of.count (q) == 0)
		  {
		    m_reader_of[q] = reader;
		  }
	      }
	    return at_site (reader, "conf.handle.asked", sched ().site_of (reader), why);
	  }
	if (a == "CReply" || a == "CTimeout")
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
	if (a == "HBegin")
	  {
	    // the message HBegin takes: the one the handler holds now (rm)
	    const std::set<int> q = messages (st.state.at ("rm"));
	    const std::string reader = q.empty () || m_reader_of.count (*q.begin ()) == 0 ? "" : m_reader_of[*q.begin ()];
	    if (reader.empty ())
	      {
		why = " no channel thread holds the message";
		return false;
	      }
	    m_handler = reader;
	    m_named = named_by (i);
	    name_walk_order (i);
	    return at_site (reader, "conf.handle.begun", sched ().advance (reader), why);
	  }
	if (a == "HWrite")
	  {
	    if (!at_site (m_handler, "conf.write", sched ().advance (m_handler), why))
	      {
		return false;
	      }
	    m_at = adopt::bridge_adoption_conf_session ();
	    m_flagged = false;
	    if (m_at != m_s[k].token)
	      {
		why = " the handler came to another session than s" + std::to_string (k);
		return false;
	      }
	    // written: the binding has the message's seq now (a seq is one message's)
	    const std::set<int> q = messages (st.state.at ("rm"));
	    std::uint64_t code_q = 0;
	    for (const auto &e : m_seq_of)
	      {
		code_q = !q.empty () && e.second == *q.begin () && e.first != 0 ? e.first : code_q;
	      }
	    adopt::session_config config;
	    adopt::session_log_own own;
	    bool flag;
	    (void) sched ().inject (sn, [&] () { (void) adopt::bridge_adoption_current_config (&config, &own, &flag); });
	    m_newer = code_q != 0 && (config.seq == code_q || own.seq == code_q);
	    return true;
	  }
	if (a == "HFlag" || a == "HFlagFirst")
	  {
	    m_flagged = true;
	    return at_site (m_handler, "conf.flag", sched ().advance (m_handler), why);
	  }
	if (a == "HEnd")
	  {
	    if (!at_site (m_handler, "conf.handle.end", sched ().advance (m_handler), why))
	      {
		return false;
	      }
	    // the sessions the reply counts: the model counted them when the handler began (rn of the message's database)
	    static const std::regex db ("'d': ([0-9]+)");
	    std::smatch md;
	    const std::string rm = from.at ("rm");
	    const int d = std::regex_search (rm, md, db) ? std::atoi (md[1].str ().c_str ()) : 1;
	    const std::string affected = std::to_string (adopt::bridge_adoption_conf_affected ());
	    if (affected != at (from, "rn", d))
	      {
		why = " rn: the model counted " + at (from, "rn", d) + " sessions, the reply " + affected;
		return false;
	      }
	    // the thread goes back to its channel: it reads the next frame or the channel's end
	    (void) sched ().advance (m_handler, std::chrono::milliseconds (100));
	    m_handler.clear ();
	    m_named.clear ();
	    m_at = 0;
	    return true;
	  }
	if (a == "SStart" || a == "SStartP")
	  {
	    // the model's session k has log number k (SidOf): the driver holds the leases of the lower numbers no
	    // session holds (LogLease: a session takes the lowest free one) until the session took its own
	    std::vector<int> held;
	    char slots[PATH_MAX];
	    (void) mkdir (envvar_vardir_file (slots, sizeof (slots), "cas_log_slots"), 0770);
	    for (int n = 1; n < k; n++)
	      {
		char path[PATH_MAX];
		(void) envvar_vardir_file (path, sizeof (path), ("cas_log_slots/lupbrk_" + std::to_string (n) + ".lock").c_str ());
		const int fd = open (path, O_CREAT | O_RDWR | O_CLOEXEC, 0660);
		if (fd >= 0 && flock (fd, LOCK_EX | LOCK_NB) == 0)
		  {
		    held.push_back (fd);
		  }
		else if (fd >= 0)
		  {
		    close (fd);
		  }
	      }
	    struct release_leases
	    {
	      std::vector<int> &fds;
	      ~release_leases ()
	      {
		for (int fd : fds)
		  {
		    close (fd);
		  }
	      }
	    } leases { held };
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
	    if (!at_site ("dp", model_path::scheduler::IDLE, m_actor["dp"]->post ([job] { brd_dispatch_job (job); }), why)
		|| !at_site (sn, "drv.sess.login", sched ().site_of (sn), why))
	      {
		return false;
	      }
	    note_seq (st.state);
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
	    return m_s[k].token != 0 || (why = " the handoff registered no new session", false);
	  }
	if (a == "SLogin")
	  {
	    if (!at_site (sn, "status.pub", sched ().advance (sn), why))
	      {
		return false;
	      }
	    drain_reply (m_s[k].client);	// the connect reply
	    return at_site (sn, "drv.sess.top", sched ().advance (sn), why);
	  }
	if (a == "TClear" || a == "TRead")
	  {
	    // a request: at its boundary the session takes what changed (registry_take_config); the step that comes
	    // first sends it, and the one that ends the take lets the request run on to its reply
	    const std::string before = at (from, "tpc", k);
	    const bool first = before == "run";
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
		top = sched ().advance (sn);	// the copies were taken before the flag was cleared
	      }
	    drain_reply (m_s[k].client);
	    return to_top (sn, top, why);
	  }
	if (a == "SFinish")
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
	(void) from;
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
	std::vector<std::string> st, bq, bsq, bv, boq, bok, changed, tpc, hq, hsq, hv, hoq, hok, eff, wph;
	for (int k = 1; k <= m_ns; k++)
	  {
	    const std::string sn = "s" + std::to_string (k);
	    const std::string place = m_s[k].token == 0 || m_s[k].done ? "" : sched ().site_of (sn, std::chrono::milliseconds (20));
	    adopt::session_config config, copy;
	    adopt::session_log_own own = { 0, 0 }, own_copy = { 0, 0 };
	    bool flag = false, bound = false;
	    int mode = 0;
	    if (m_s[k].token != 0 && !m_s[k].done)
	      {
		(void) sched ().inject (sn, [&] ()
		{
		  bound = adopt::bridge_adoption_current_config (&config, &own, &flag);
		  mode = bridge_cas_session_conf (&copy, &own_copy);
		});
	      }
	    if (!bound)
	      {
		// a session not started or ended: the model keeps its last values, which the code does not hold
		const char *vars[] = { "bq", "bsq", "bv", "boq", "bok", "changed", "hq", "hsq", "hv", "hoq", "hok", "eff" };
		std::vector<std::string> *outs[] = { &bq, &bsq, &bv, &boq, &bok, &changed, &hq, &hsq, &hv, &hoq, &hok, &eff };
		for (int j = 0; j < 12; j++)
		  {
		    outs[j]->push_back (at (want, vars[j], k));
		  }
		st.push_back (m_s[k].done ? "done" : "none");
	      }
	    else
	      {
		adopt::session_stat_row row;
		bool published = false;
		(void) sched ().inject (sn, [&row, &published] { published = adopt::bridge_adoption_current_row (&row); });
		st.push_back (published ? "logged" : "live");
		bq.push_back (std::to_string (seq_of (config.seq)));
		bsq.push_back (std::to_string (seq_of (config.sql_log_seq)));
		bv.push_back (std::to_string (conf_of_mode (config.sql_log_mode)));
		boq.push_back (std::to_string (seq_of (own.seq)));
		bok.push_back (std::to_string (own.seq == 0 ? 0 : own_of_mode (own.sql_log_mode)));
		changed.push_back (flag ? "TRUE" : "FALSE");
		hq.push_back (std::to_string (seq_of (copy.seq)));
		hsq.push_back (std::to_string (seq_of (copy.sql_log_seq)));
		hv.push_back (std::to_string (conf_of_mode (copy.sql_log_mode)));
		hoq.push_back (std::to_string (seq_of (own_copy.seq)));
		hok.push_back (std::to_string (own_copy.seq == 0 ? 0 : own_of_mode (own_copy.sql_log_mode)));
		eff.push_back (std::to_string (eff_of_mode (mode)));
	      }
	    tpc.push_back (place == "conf.take.cleared" ? "read" : place == "conf.take.applied" ? "clear" : "run");
	    // the handler's place at this session: written and the flag not set yet, or not come to yet
	    std::string w = "none";
	    if (!m_handler.empty () && m_s[k].token != 0)
	      {
		const bool named = m_named.count (k) != 0;
		const int my_rank = g_walk_rank.count (m_s[k].token) != 0 ? g_walk_rank[m_s[k].token] : 1 << 20;
		const int at_rank = m_at != 0 && g_walk_rank.count (m_at) != 0 ? g_walk_rank[m_at] : -1;
		if (named && my_rank > at_rank)
		  {
		    w = "todo";
		  }
		else if (named && my_rank == at_rank && m_newer && !m_flagged)
		  {
		    w = "flag";
		  }
	      }
	    wph.push_back (w);
	  }
	const bool locked = !m_handler.empty ();
	bool ok = expect (want, "seq", std::to_string (seq_of (seq)), why)
		  && expect (want, "sqlq", std::to_string (seq_of (sql_log_seq)), why)
		  && expect (want, "seen", std::to_string (seen), why)
		  && expect (want, "st", join (st), why)
		  && expect (want, "bq", join (bq), why) && expect (want, "bsq", join (bsq), why)
		  && expect (want, "bv", join (bv), why) && expect (want, "boq", join (boq), why)
		  && expect (want, "bok", join (bok), why) && expect (want, "changed", join (changed), why)
		  && expect (want, "tpc", join (tpc), why)
		  && expect (want, "hq", join (hq), why) && expect (want, "hsq", join (hsq), why)
		  && expect (want, "hv", join (hv), why) && expect (want, "hoq", join (hoq), why)
		  && expect (want, "hok", join (hok), why) && expect (want, "eff", join (eff), why)
		  && expect (want, "wph", join (wph), why)
		  && expect (want, "rl", locked ? "TRUE" : "FALSE", why);
	// the answer to broker_changer for one session, once the control thread gave it (an incomplete push answers
	// -1); the model counts no sessions for a conf push, whose answer only tells it was delivered
	return ok && (!m_answered || want.at ("cpc") != "idle" || want.at ("ckind") != "T" || m_result < 0
		      || expect (want, "caff", std::to_string (m_result), why));
      }

      const model_path::path &m_path;
      const int m_ns;
      std::map<std::string, std::unique_ptr<model_path::actor>> m_actor;
      std::map<std::string, THREAD_ENTRY *> m_entries;
      std::vector<session> m_s;
      std::map<int, T_MAX_HEAP_NODE> m_node;
      std::map<std::uint64_t, int> m_seq_of;
      std::map<int, std::string> m_reader_of;	// the channel thread that read each message (by its seq)
      std::string m_handler;	// the channel thread handling a message
      std::uint32_t m_at = 0;	// the session it came to last
      bool m_flagged = false;
      bool m_newer = false;	// the handler wrote the session it came to last
      std::set<int> m_named;	// the sessions the message being handled names
      int m_result = 0;
      bool m_answered = false;
      bool m_expire = false;
      int m_listen = -1;
      int m_port = 0;
      bool m_ok = false;
  };
}

TEST (LogUnitPath, Follow)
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
    log_unit_driver d (p);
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
      std::cerr << "usage: test_log_unit_paths <path file>" << std::endl;
      return 2;
    }
  g_path_file = argv[1];
  // the adoption sockets of this test's server, away from every other server of the host: the broker's push dials
  // every server whose socket is in the directory
  const char *dbs = getenv ("CUBRID_DATABASES");
  static std::string tmp = std::string (dbs != nullptr ? dbs : ".") + "/t";
  (void) mkdir (tmp.c_str (), 0700);
  setenv ("CUBRID_TMP", tmp.c_str (), 1);
  return RUN_ALL_TESTS ();
}
