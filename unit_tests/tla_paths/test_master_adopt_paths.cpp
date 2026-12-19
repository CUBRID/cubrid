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
 * test_master_adopt_paths.cpp - a socket cub_master hands over, adopted as a session, driven along the paths of
 *                               MasterAdopt
 *
 * The spec (tooling repository docs/tla/CBRD-27430-remote, MasterAdopt.tla) and its refinement map (MAP.md) describe
 * the descriptor of a tool's connection from cub_master's accept to the session's end, against the server's stop,
 * a cub_master crash and a broken master connection. A path file is a TLC counterexample of one cfg. This test boots
 * the server in-process on a database of its own, starts the adoption manager and runs:
 *   the channel threads and the session threads the adoption manager itself starts (channel_thread_run,
 *      session_thread_run -> driver_session_run): a thread of the engine that reaches the first site of its kind
 *      takes the name the driver has ready for it (ch<c>, s<c>) and is parked at its sites from then on;
 *   k, the thread of the master connector, which later stops the manager: RecvInsert and RecvRefuse are
 *      css_open_new_socket_from_master () and cubconn::adoption::adopt_remote (), as request_new_client () calls
 *      them, StopBegin .. StopJoinFree are cubconn::adoption::stop (), parked at its sites;
 *   cub_master and the tool: the test itself. The tool connects to a port of the test over the loopback,
 *      MasterTransfer puts a reference in flight, which css_transfer_fd () sends into a socket pair that stands for
 *      the server's connection with cub_master when the path receives it (the model receives what is in flight in
 *      any order, the socket in the order sent), MasterFree and MasterCrash close the test's descriptors, LinkDown
 *      and ProcClose close the server's end of the pair and what is in flight.
 * ToolConnect, MasterReject, MasterRestart, LinkUp and LoopExit have no code of the server and are marks of the test.
 * A descriptor the server receives is moved to a number the test keeps for the model's descriptor number, so the
 * model's descriptor table (fdOpen) is read off the process's own. After every step the code's state is compared
 * with the model's: the open descriptors (fdOpen), which descriptor a channel or a session holds (chFd, sessFd), the
 * registry (inReg), the connection seats (seat), the sign-offs inside the manager (finishers), where the stop is
 * (stopPhase), where each connection's channel and session threads are (ss), and whether a session's end goes to a
 * broker (sessEnd).
 *   - a witness path, or a recorded run's path, must be followed state by state;
 *   - a mutant path (the counterexample of the spec with a planted defect) and a reject path must be left by the
 *     code before the end. The same test fails on a build with the defect planted (the mutant's patch).
 */

#include "model_path.hpp"
#include "tla_tmp.hpp"

#include "adoption.hpp"
#include "boot_sr.h"
#include "connection_defs.h"
#include "connection_globals.h"
#include "connection_sr.h"
#include "critical_section.h"
#include "db_client_type.hpp"
#include "environment_variable.h"
#include "error_manager.h"
#include "log_impl.h"
#include "log_manager.h"
#include "message_catalog.h"
#include "system_parameter.h"
#include "server_support.h"
#include "tcp.h"
#include "thread_entry.hpp"
#include "thread_manager.hpp"
#include "tz_support.h"

#include "gtest/gtest.h"

// the CAS wire of a tool's session, last (cubrid-unit-test P29)
#undef FREE
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wredundant-decls"
#include "cas_protocol.h"
#include "cas_error.h"
#include "broker_cas_cci.h"
#include "broker_config.h"
#include "broker_shm.h"
#include "broker_max_heap.h"
#include "broker_direct.h"
#include "client_session_context.hpp"
#pragma GCC diagnostic pop

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <unistd.h>

#include <cerrno>
#include <algorithm>
#include <sstream>
#include <set>
#include <fstream>
#include <chrono>
#include <thread>
#include <cstring>
#include <deque>
#include <map>
#include <vector>
#include <memory>
#include <mutex>

// network_sr.c, under CUBRID_UNIT_TEST_ENABLED: the request table, which net_server_start fills
extern void bridge_net_server_init (void);
// server_support.c and broker_direct.cpp, under CUBRID_UNIT_TEST_ENABLED: the HA state's write, and the broker's dial,
// channel table and channel kill
extern void bridge_ha_server_state_set (HA_SERVER_STATE state);
extern bool bridge_brd_dial (const char *db_name);
extern bool bridge_brd_channel (const char *db_name, std::uint32_t *refused_types);
extern void bridge_brd_kill (const char *db_name);
extern bool bridge_brd_state (const char *db_name, int *slots, std::uint64_t *published_gen,
			      std::vector<std::pair<unsigned int, std::uint64_t>> *tokens);
extern bool bridge_brd_queue_job (int job_id, const char *db_info);
extern void bridge_brd_reset_broker (void);
extern bool bridge_brd_restart (void);
extern int bridge_session_remove_expired_sessions (THREAD_ENTRY *thread_p);
extern void bridge_css_seats_reset (int max_clients, int reserved_dba_clients);
extern void bridge_css_seats (int *normal, int *admin, int *reserve, int *admitted);
// cas_network.c, under CUBRID_UNIT_TEST_ENABLED: the bytes the calling thread's read-ahead holds
extern int bridge_net_read_ahead_held (void);

namespace
{
  std::string g_path_file;
  THREAD_ENTRY *g_boot_thread = nullptr;

  const char *database ()
  {
    const char *name = getenv ("REMOTE_PATHS_DB");
    return name != nullptr ? name : "remotepathsdb";
  }

  // the boot of cub_server (net_server_start) without its network layer, as unit_tests/oos boots its server
  void boot ()
  {
    ASSERT_EQ (er_init (NULL, ER_NEVER_EXIT), NO_ERROR);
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

  // the names the driver has ready for the next channel thread and the next session thread of the engine
  std::mutex g_names_mutex;
  std::deque<std::string> g_channel_names, g_session_names;
  // AdmissionPush: the server's channel thread of the broker's channel, at its HELLO; the broker's channel reader
  std::deque<std::string> g_hello_names, g_reader_names;
  // Handoff: the server's accept thread
  std::deque<std::string> g_accept_names;
  // HaGate: its sessions, named at drv.sess.admitted; its sites alone park (the other specs' sessions never stop there)
  std::deque<std::string> g_b3_names;
  bool g_b3 = false;

  bool b3_site (const char *site)
  {
    return strcmp (site, "drv.sess.admitted") == 0 || strcmp (site, "drv.sess.loop_done") == 0
	   || strncmp (site, "ha.", 3) == 0;
  }

  // AdmissionPush's broker: its shared memory (a heap copy) and job queue. brd_init reads cubrid.conf as a broker
  // process does; in a server that has booted that reload sets the session parameters through the calling thread's
  // session, which a thread of the test has not, so the broker starts before the server boots
  constexpr int BROKER_JOB_QUEUE_SIZE = 16;
  T_SHM_APPL_SERVER *g_broker_shm = nullptr;
  std::vector<T_MAX_HEAP_NODE> g_broker_queue;
  pthread_mutex_t g_broker_queue_mutex = PTHREAD_MUTEX_INITIALIZER;
  pthread_cond_t g_broker_queue_cond = PTHREAD_COND_INITIALIZER;
  bool g_broker = false;

  // a read-write broker: the server refuses its type in STANDBY and takes it in ACTIVE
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
    g_broker = brd_init ("r705brk", g_broker_shm, 0, "", g_broker_queue.data (), BROKER_JOB_QUEUE_SIZE,
			 &g_broker_queue_mutex, &g_broker_queue_cond) == 0;
    return g_broker;
  }

  // Handoff (B1a): the sites of its steps alone park, and they never park for the other specs
  bool g_b1a = false;

  bool b1a_site (const char *site)
  {
    static const char *const sites[] =
    {
      "brd.req.sent", "brd.reader.recv", "brd.reader.erased", "brd.reader.dropped", "brd.disp.start", "brd.disp.channel",
      "brd.disp.admitted", "brd.cancel.looked", "adopt.chan.recv", "adopt.chan.handled", "adopt.handoff.checked",
      "adopt.handoff.registered", "adopt.handoff.acked", "adopt.cleanup.closing", "adopt.cleanup.cleared",
      "adopt.finish.picked", "adopt.stop.exit", "adopt.stop.joined", "drv.sess.login", "adopt.accept.wait",
      // sites only a planted defect has: a step the code does in one hold of a lock, split in two
      "adopt.cancel.looked", "adopt.resync.snapped", "adopt.handoff.spawned"
    };
    for (const char *s : sites)
      {
	if (strcmp (site, s) == 0)
	  {
	    return true;
	  }
      }
    return false;
  }

  // the sites of the other specs that are steps of Handoff too
  bool b1a_shared_site (const char *site)
  {
    static const char *const sites[] =
    {
      "brd.dial.published", "brd.reader.closed", "adopt.chan.start", "adopt.chan.closed", "adopt.finish.erased",
      "adopt.finish.done", "adopt.stop.begun", "adopt.stop.channels_shut", "adopt.stop.registry_shut",
      "adopt.stop.drained", "adopt.stop.finished", "drv.sess.start", "drv.sess.closed"
    };
    for (const char *s : sites)
      {
	if (strcmp (site, s) == 0)
	  {
	    return true;
	  }
      }
    return false;
  }

  // AutoSession (B1b): its own sites never park for the other specs
  bool g_b1b = false;

  bool b1b_site (const char *site)
  {
    static const char *const sites[] =
    {
      "adopt.auto.idle", "adopt.auto.reset_yielded", "adopt.auto.no_reset", "adopt.auto.seat_yielded",
      "adopt.auto.seat_unwanted", "adopt.auto.begin", "adopt.auto.exit", "adopt.auto.finished", "adopt.auto.yield_ended",
      "adopt.yield.cas", "drv.sess.claimed", "drv.sess.claim_gone", "drv.sess.claim_refused", "drv.sess.swapped",
      "drv.sess.authed", "drv.sess.ended", "drv.sess.kept", "drv.sess.conn_freed", "drv.sess.deact", "adopt.ctl.recv",
      "drv.sess.top", "drv.sess.keep_sess", "adopt.auto.reclaim_yielded"
    };
    for (const char *s : sites)
      {
	if (strcmp (site, s) == 0)
	  {
	    return true;
	  }
      }
    return false;
  }

  // ReadAhead (#726): only its sites park; the other specs' sessions never stop at the read's sites
  bool g_readahead = false;

  bool readahead_site (const char *site)
  {
    static const char *const sites[] =
    {
      "drv.sess.start", "drv.sess.top", "adopt.auto.idle", "adopt.auto.begin", "adopt.auto.exit", "cas.read.ahead",
      "cas.read.poll", "cas.read.read", "drv.thread.reset"
    };
    for (const char *s : sites)
      {
	if (strcmp (site, s) == 0)
	  {
	    return true;
	  }
      }
    return false;
  }

  // HaNotice (I12): its own sites never park for the other specs
  bool g_i12 = false;

  bool i12_site (const char *site)
  {
    return strcmp (site, "adopt.ack.recv") == 0 || strcmp (site, "adopt.haclose.set") == 0
	   || strcmp (site, "adopt.auto.ha_yielded") == 0 || strcmp (site, "brd.reader.stored") == 0;
  }

  bool mapped (const char *site)
  {
    if (g_readahead)
      {
	return readahead_site (site);
      }
    if (!g_i12 && i12_site (site))
      {
	return false;
      }
    if (g_i12)
      {
	// and the sites of the other specs that are steps of HaNotice too
	static const char *const shared[] =
	{
	  "brd.reader.admission", "adopt.auto.idle", "adopt.auto.begin", "adopt.auto.exit", "drv.sess.top", "drv.sess.start"
	};
	for (const char *x : shared)
	  {
	    if (strcmp (site, x) == 0)
	      {
		return true;
	      }
	  }
	return i12_site (site);
      }
    if (g_b1b)
      {
	// and the sites of the other specs that are steps of AutoSession too
	static const char *const shared[] =
	{
	  "drv.sess.start", "drv.sess.login", "adopt.finish.erased", "adopt.finish.picked", "adopt.finish.done",
	  "drv.sess.closed", "session.expire.locked", "session.expire.erased", "brd.disp.start", "expiry.scanned"
	};
	for (const char *s : shared)
	  {
	    if (strcmp (site, s) == 0)
	      {
		return true;
	      }
	  }
	return b1b_site (site);
      }
    if (b1b_site (site))
      {
	return false;
      }
    if (g_b1a || b1a_site (site))
      {
	return g_b1a && (b1a_site (site) || b1a_shared_site (site));
      }
    if (g_b3 || b3_site (site))
      {
	return g_b3 && b3_site (site);
      }
    // sites of the B2 and B5 specs (#706), and the stop's later rounds of LogwrStop (#716), steps of no spec of this
    // test (its stop shuts the registry once and waits)
    if (strcmp (site, "adopt.cleanup.found") == 0 || strcmp (site, "adopt.finish.direct") == 0
	|| strcmp (site, "adopt.handoff.received") == 0 || strcmp (site, "adopt.stop.round") == 0
	|| strcmp (site, "adopt.logwr.round") == 0)
      {
	return false;
      }
    return strncmp (site, "adopt.", 6) == 0 || strncmp (site, "drv.sess.", 9) == 0 || strncmp (site, "brd.", 4) == 0;
  }

  std::map<std::string, long> g_tids;	// the kernel thread of each named actor, under g_names_mutex

  void on_step (const char *site)
  {
    model_path::scheduler &s = model_path::scheduler::instance ();
    if (!mapped (site))
      {
	return;
      }
    // a session thread comes from the pool (#672): at the start of its next session it takes the name of that one
    const bool session_start = strcmp (site, "drv.sess.start") == 0 || strcmp (site, "drv.sess.admitted") == 0;
    if (model_path::scheduler::current ().empty () || session_start)
      {
	// a refused handoff's scan (adopt.yield.cas) can be the channel thread's first step
	std::deque<std::string> *names = strcmp (site, "adopt.chan.start") == 0 || strcmp (site, "adopt.ctl.recv") == 0
					 || strcmp (site, "adopt.yield.cas") == 0
					 ? &g_channel_names
					 : strcmp (site, "drv.sess.start") == 0 ? &g_session_names
					 : strcmp (site, "adopt.hello.acked") == 0 || strcmp (site, "adopt.ack.recv") == 0
					 ? &g_hello_names
					 : strcmp (site, "adopt.accept.wait") == 0 ? &g_accept_names
					 : strncmp (site, "brd.reader.", 11) == 0 ? &g_reader_names
					 : strcmp (site, "drv.sess.admitted") == 0 ? &g_b3_names : nullptr;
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
	    std::lock_guard<std::mutex> lock (g_names_mutex);
	    g_tids[name] = (long) syscall (SYS_gettid);
	  }
      }
    s.park (site);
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

  // the port a tool connects to on this host (cub_master's), over the loopback; -1 when it cannot listen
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
    if (bind (fd, (struct sockaddr *) &addr, sizeof (addr)) != 0 || listen (fd, 8) != 0
	|| getsockname (fd, (struct sockaddr *) &addr, &len) != 0)
      {
	close (fd);
	return -1;
      }
    port = ntohs (addr.sin_port);
    return fd;
  }

  // a tool connects; tool is its end, master cub_master's accepted descriptor
  bool connect_tool (int listen_fd, int port, int &tool, int &master)
  {
    struct sockaddr_in addr;
    memset (&addr, 0, sizeof (addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl (INADDR_LOOPBACK);
    addr.sin_port = htons ((unsigned short) port);
    tool = socket (AF_INET, SOCK_STREAM, 0);
    return connect (tool, (struct sockaddr *) &addr, sizeof (addr)) == 0 && (master = accept (listen_fd, NULL, NULL)) >= 0;
  }

  bool send_frame (int fd, cubconn::adoption::msg_op op, const void *body, std::size_t length)
  {
    cubconn::adoption::msg_header header;
    header.magic = cubconn::adoption::PROTO_MAGIC;
    header.op = (unsigned int) op;
    header.length = (unsigned int) length;
    return send (fd, &header, sizeof (header), MSG_NOSIGNAL) == (ssize_t) sizeof (header)
	   && (length == 0 || send (fd, body, length, MSG_NOSIGNAL) == (ssize_t) length);
  }

  // the first frame of a tool: a DIRECT_CONNECT of a csql for the test's database
  bool send_direct_connect (int fd)
  {
    cubconn::adoption::direct_connect_body body;
    memset (&body, 0, sizeof (body));
    body.client_type = (unsigned char) DB_CLIENT_TYPE_CSQL;
    memcpy (body.driver_header, "CUBRK", 5);
    body.driver_header[5] = 1;	// CAS_CLIENT_CCI
    body.driver_header[6] = 0x40 | 13;	// CAS_PROTO_INDICATOR | a protocol version
    strncpy (body.db_info, database (), 31);
    strncpy (body.db_info + 32, "public", 31);
    return send_frame (fd, cubconn::adoption::msg_op::DIRECT_CONNECT, &body, sizeof (body));
  }

  // as request_new_client: the request word and the descriptor cub_master passed, then the adoption. The kernel
  // numbers the descriptor; at >= 0 it is moved to that number. Returns the descriptor, -1 when none came.
  int receive_and_adopt (int link, int at, bool refuse)
  {
    unsigned int request;
    unsigned short rid;
    if (recv (link, &request, sizeof (request), MSG_WAITALL) != (ssize_t) sizeof (request))
      {
	return -1;
      }
    int fd = css_open_new_socket_from_master (link, &rid);
    if (fd < 0)
      {
	return -1;
      }
    if (at >= 0)
      {
	(void) dup2 (fd, at);
	close (fd);
	fd = at;
      }
    cubconn::adoption::adopt_remote (fd, refuse ? cubconn::adoption::reject_reason::INACCESSIBLE_IP
				     : (cubconn::adoption::reject_reason) 0);
    return fd;
  }

  class master_adopt_driver
  {
    public:
      static constexpr const char *IDLE = model_path::scheduler::IDLE;

      explicit master_adopt_driver (const model_path::path &p)
	: m_path (p)
	, m_nc (std::stoi (p.constant ("NC")))
	, m_nf (std::stoi (p.constant ("NF")))
	, m_k (new model_path::actor ("k"))
      {
	m_tool.assign (m_nc + 1, -1);
	m_master.assign (m_nc + 1, -1);
	m_flight.assign (m_nc + 1, -1);
	m_site.assign (m_nc + 1, "");
	m_sess_site.assign (m_nc + 1, "");
	m_fd_of.assign (m_nc + 1, 0);
	// the connector's thread is a thread of the server
	m_k->post ([this] { m_k_entry = claim_server_entry (); });
	m_seat_base = seats ();
	m_ok = cubconn::adoption::start (database ()) == NO_ERROR;
	m_listen = loopback_listener (m_port);
	m_ok = m_ok && m_listen >= 0 && link_up ();
	for (int f = 1; f <= m_nf; f++)
	  {
	    m_ok = m_ok && fcntl (number (f), F_GETFD) == -1;	// the numbers kept for the model's descriptors are free
	  }
      }

      ~master_adopt_driver ()
      {
	// nothing parks any more: the stop, if the path began it, goes on; the tools leave, so every channel and
	// session ends; then the manager is stopped, if the path did not
	model_path::scheduler::instance ().uninstall ();
	for (int c = 1; c <= m_nc; c++)
	  {
	    shut (m_tool[c]);
	    shut (m_master[c]);
	    shut (m_flight[c]);
	  }
	shut (m_link_master);
	shut (m_link_server);
	shut (m_listen);
	m_k.reset ();
	cubconn::adoption::stop ();
	if (m_k_entry != nullptr)
	  {
	    m_k_entry->tran_index = NULL_TRAN_INDEX;
	    m_k_entry->m_status = cubthread::entry::status::TS_DEAD;
	  }
      }

      // follows the path; returns the index of the first step the code did not follow, or steps.size ()
      std::size_t follow (std::string &why)
      {
	std::size_t i;
	const bool states = m_path.expect.compare (0, 6, "reject") != 0;
	if (!m_ok)
	  {
	    why = " the adoption manager, the tool's port or the descriptor numbers could not be set up";
	    return 0;
	  }
	const bool trace = getenv ("MODEL_PATH_TRACE") != NULL;
	for (i = 1; i < m_path.steps.size (); i++)
	  {
	    if (trace)
	      {
		std::cerr << "step " << m_path.steps[i].n << " " << m_path.steps[i].action << std::endl;
	      }
	    if (!take (i, why) || (states && !compare (m_path.steps[i].state, why)))
	      {
		return i;
	      }
	  }
	return i;
      }

      // C1 and C2 on the process's own descriptors: a channel and a session never hold one descriptor, and what
      // one of them holds is open
      bool invariants_hold (std::string &why)
      {
	for (int f = 1; f <= m_nf; f++)
	  {
	    bool channel, session, direct;
	    int registered, finishers;
	    if (!cubconn::adoption::bridge_adoption_peek (number (f), &channel, &session, &direct, &registered, &finishers))
	      {
		return true;	// the manager is freed
	      }
	    if (channel && session)
	      {
		why = "a channel and a session both hold descriptor " + std::to_string (f);
		return false;
	      }
	    if ((channel || session) && fcntl (number (f), F_GETFD) == -1)
	      {
		why = "descriptor " + std::to_string (f) + " is closed and a " + (channel ? "channel" : "session") + " holds it";
		return false;
	      }
	  }
	return true;
      }

    private:
      // the number of the process's descriptor table that stands for the model's descriptor f
      static int number (int f)
      {
	return 900 + f;
      }

      static void shut (int &fd)
      {
	if (fd >= 0)
	  {
	    close (fd);
	    fd = -1;
	  }
      }

      static int seats ()
      {
	int total = 0;
	for (int i = 0; i < css_Conn_rules_size; i++)
	  {
	    total += css_Conn_rules[i].num_curr_conn;
	  }
	return total;
      }

      bool link_up ()
      {
	int pair[2];
	if (socketpair (AF_UNIX, SOCK_STREAM, 0, pair) != 0)
	  {
	    return false;
	  }
	shut (m_link_master);
	shut (m_link_server);
	m_link_master = pair[0];
	m_link_server = pair[1];
	return true;
      }

      static std::string ch (int c)
      {
	return "ch" + std::to_string (c);
      }

      static std::string se (int c)
      {
	return "s" + std::to_string (c);
      }

      // element c (from 1) of a model function written a:b
      static std::string el (const std::map<std::string, std::string> &state, const char *name, int c)
      {
	const std::vector<std::string> parts = model_path::split (state.at (name), ':');
	return (int) parts.size () >= c ? parts[c - 1] : std::string ();
      }

      // the connection a step is about: the one whose element of the function named differs from the state before
      int changed (std::size_t i, const char *name) const
      {
	for (int c = 1; c <= m_nc; c++)
	  {
	    if (el (m_path.steps[i].state, name, c) != el (m_path.steps[i - 1].state, name, c))
	      {
		return c;
	      }
	  }
	return 0;
      }

      // lets a thread of the engine that has passed its last site run to its end
      static void release (const std::string &name)
      {
	(void) model_path::scheduler::instance ().advance (name, std::chrono::milliseconds (0));
      }

      bool channel_to (int c, const char *until, const char *what, std::string &why)
      {
	m_site[c] = model_path::scheduler::instance ().advance (ch (c));
	if (m_site[c] != until)
	  {
	    why = " the channel of connection " + std::to_string (c) + " went to " + (m_site[c].empty () ? "no site" : m_site[c])
		  + " to " + what + ", not to " + until;
	    return false;
	  }
	return true;
      }

      bool session_to (int c, const char *until, const char *what, std::string &why)
      {
	m_sess_site[c] = model_path::scheduler::instance ().advance (se (c), std::chrono::seconds (10));
	if (m_sess_site[c] != until)
	  {
	    why = " the session of connection " + std::to_string (c) + " went to "
		  + (m_sess_site[c].empty () ? "no site" : m_sess_site[c]) + " to " + what + ", not to " + until;
	    return false;
	  }
	return true;
      }

      bool stop_to (const char *until, std::string &why)
      {
	m_k_site = model_path::scheduler::instance ().advance ("k");
	if (m_k_site != until)
	  {
	    why = " the stop went to " + (m_k_site.empty () ? std::string ("no site") : m_k_site) + ", not to " + until;
	    return false;
	  }
	return true;
      }

      bool take (std::size_t i, std::string &why)
      {
	const std::string &action = m_path.steps[i].action;
	const std::map<std::string, std::string> &to = m_path.steps[i].state;

	if (action == "MasterReject" || action == "MasterRestart" || action == "LoopExit")
	  {
	    if (action == "MasterReject")
	      {
		shut (m_master[changed (i, "ms")]);
	      }
	    return true;
	  }
	if (action == "ToolConnect")
	  {
	    const int c = changed (i, "ms");
	    if (!connect_tool (m_listen, m_port, m_tool[c], m_master[c]))
	      {
		why = " the tool could not connect";
		return false;
	      }
	    return true;
	  }
	if (action == "MasterTransfer")
	  {
	    const int c = changed (i, "ms");
	    // the model receives the descriptors in flight in any order and the socket hands them over in the order
	    // they were sent: the reference in flight is kept here and sent when the path receives it
	    m_flight[c] = dup (m_master[c]);
	    return m_flight[c] >= 0;
	  }
	if (action == "MasterFree")
	  {
	    // master_keeps_copy is a defect of cub_master's own code: the test, which stands for it, closes
	    shut (m_master[changed (i, "ms")]);
	    return true;
	  }
	if (action == "MasterCrash")
	  {
	    for (int c = 1; c <= m_nc; c++)
	      {
		shut (m_master[c]);
	      }
	    return true;
	  }
	if (action == "LinkDown" || action == "ProcClose")
	  {
	    // the kernel closes what is still in flight in a socket that is closed
	    for (int c = 1; c <= m_nc; c++)
	      {
		shut (m_flight[c]);
	      }
	    shut (m_link_server);
	    return true;
	  }
	if (action == "LinkUp")
	  {
	    return link_up ();
	  }
	if (action == "RecvInsert" || action == "RecvRefuse")
	  {
	    const int c = changed (i, "qRef");
	    const int f = action == "RecvInsert" ? std::stoi (el (to, "chFd", c)) : 0;
	    const bool refuse = action == "RecvRefuse";
	    int got = -1;
	    if (m_k_site != IDLE && m_k_site != "")
	      {
		// the thread that enters channels is the one that stops the manager: it is inside the stop
		why = " the connector's thread is inside the stop at " + m_k_site;
		return false;
	      }
	    const bool sent = css_transfer_fd (m_link_master, m_flight[c], (unsigned short) c, SERVER_START_FOLD_CLIENT,
					       DB_CLIENT_TYPE_CSQL);
	    shut (m_flight[c]);
	    if (!sent)
	      {
		why = " css_transfer_fd failed";
		return false;
	      }
	    if (!refuse)
	      {
		expect_thread (g_channel_names, ch (c));
	      }
	    // the kernel numbers the descriptor; the model chose f
	    const std::string site = m_k->post ([this, f, refuse, &got]
	    {
	      got = receive_and_adopt (m_link_server, refuse ? -1 : number (f), refuse);
	    });
	    if (site != IDLE || got < 0)
	      {
		why = " the connector received no descriptor";
		return false;
	      }
	    if (refuse)
	      {
		return true;
	      }
	    m_fd_of[c] = f;
	    m_site[c] = model_path::scheduler::instance ().site_of (ch (c));
	    if (m_site[c] != "adopt.chan.start")
	      {
		// a manager that is stopping makes no channel of the descriptor
		std::lock_guard<std::mutex> lock (g_names_mutex);
		g_channel_names.clear ();
		why = " no channel thread started for connection " + std::to_string (c);
		return false;
	      }
	    return true;
	  }
	if (action == "ChanEnd")
	  {
	    // the tool leaves without a frame, or the stop has shut the descriptor down
	    const int c = changed (i, "ss");
	    (void) shutdown (m_tool[c], SHUT_WR);
	    if (!channel_to (c, "adopt.chan.closed", "end", why))
	      {
		return false;
	      }
	    release (ch (c));
	    return true;
	  }
	if (action == "Prep")
	  {
	    const int c = changed (i, "ss");
	    if (!send_direct_connect (m_tool[c]))
	      {
		why = " the tool could not send its first frame";
		return false;
	      }
	    return channel_to (c, "adopt.direct.prepped", "prepare the session", why);
	  }
	if (action == "AbortPrep")
	  {
	    const int c = changed (i, "ss");
	    if (!channel_to (c, "adopt.chan.closed", "undo the session start", why))
	      {
		return false;
	      }
	    release (ch (c));
	    return true;
	  }
	if (action == "Commit" || action == "CommitP")	// CommitP: Commit before the stop (MasterAdoptPaths)
	  {
	    const int c = changed (i, "ss");
	    expect_thread (g_session_names, se (c));
	    if (!channel_to (c, "adopt.direct.committed", "hand the descriptor to the session", why))
	      {
		std::lock_guard<std::mutex> lock (g_names_mutex);
		g_session_names.clear ();
		return false;
	      }
	    m_sess_site[c] = model_path::scheduler::instance ().site_of (se (c));
	    if (m_sess_site[c] != "drv.sess.start")
	      {
		why = " the session thread of connection " + std::to_string (c) + " did not start";
		return false;
	      }
	    return true;
	  }
	if (action == "ChanExit")
	  {
	    const int c = changed (i, "chSt");
	    if (!channel_to (c, "adopt.chan.closed", "end after the handover", why))
	      {
		return false;
	      }
	    release (ch (c));
	    return true;
	  }
	if (action == "SessUnregister")
	  {
	    // the tool leaves: the session's login or its wait for a request ends
	    const int c = changed (i, "ss");
	    bool channel, session, direct;
	    int registered, finishers;
	    (void) cubconn::adoption::bridge_adoption_peek (number (m_fd_of[c]), &channel, &session, &direct, &registered,
		&finishers);
	    (void) shutdown (m_tool[c], SHUT_RDWR);
	    m_session_end = m_session_end || (session && !direct);
	    return session_to (c, "adopt.finish.erased", "leave the registry", why);
	  }
	if (action == "SessSignOff")
	  {
	    return session_to (changed (i, "ss"), "adopt.finish.done", "sign off", why);
	  }
	if (action == "SessClose")
	  {
	    const int c = changed (i, "ss");
	    if (!session_to (c, "drv.sess.closed", "close its descriptor", why))
	      {
		return false;
	      }
	    release (se (c));
	    return true;
	  }
	if (action == "StopBegin")
	  {
	    m_k_site = m_k->post ([] { cubconn::adoption::stop (); });
	    if (m_k_site != "adopt.stop.begun")
	      {
		why = " the stop did not begin";
		return false;
	      }
	    return true;
	  }
	if (action == "StopShutChannels")
	  {
	    return stop_to ("adopt.stop.channels_shut", why);
	  }
	if (action == "StopShutRegistry")
	  {
	    return stop_to ("adopt.stop.registry_shut", why);
	  }
	if (action == "StopWaitReg")
	  {
	    return stop_to ("adopt.stop.drained", why);
	  }
	if (action == "StopWaitFinishers")
	  {
	    return stop_to ("adopt.stop.finished", why);
	  }
	if (action == "StopJoinFree")
	  {
	    if (!stop_to (IDLE, why))
	      {
		return false;
	      }
	    m_freed = true;
	    return true;
	  }
	why = " no driver step for action " + action;
	return false;
      }

      bool differ (const char *name, const std::string &code, const std::string &model, std::string &why)
      {
	if (code != model)
	  {
	    why = std::string (" ") + name + " is " + code + " in the code, " + model + " in the model";
	    return true;
	  }
	return false;
      }

      bool compare (const std::map<std::string, std::string> &model, std::string &why)
      {
	static const std::map<std::string, std::string> phase_of =
	{
	  { "adopt.stop.begun", "ch_shut" }, { "adopt.stop.channels_shut", "reg_shut" },
	  { "adopt.stop.registry_shut", "wait_reg" }, { "adopt.stop.drained", "wait_fin" },
	  { "adopt.stop.finished", "join_ch" }
	};
	int registered = 0, finishers = 0, in_reg = 0, seated = 0;

	auto phase = phase_of.find (m_k_site);
	if (differ ("stopPhase", m_freed ? "freed" : phase != phase_of.end () ? phase->second : "run", model.at ("stopPhase"),
		    why))
	  {
	    return false;
	  }
	for (int f = 1; f <= m_nf; f++)
	  {
	    bool channel = false, session = false, direct = false, model_channel = false, model_session = false;
	    const bool open = fcntl (number (f), F_GETFD) != -1;
	    const std::string fs = std::to_string (f);
	    if (differ (("fdOpen[" + fs + "]").c_str (), open ? "TRUE" : "FALSE", el (model, "fdOpen", f), why))
	      {
		return false;
	      }
	    for (int c = 1; c <= m_nc; c++)
	      {
		model_channel = model_channel || el (model, "chFd", c) == fs;
		model_session = model_session || (el (model, "sessFd", c) == fs && el (model, "inReg", c) == "TRUE");
	      }
	    if (!m_freed)
	      {
		(void) cubconn::adoption::bridge_adoption_peek (number (f), &channel, &session, &direct, &registered,
		    &finishers);
		if (differ (("a channel holds descriptor " + fs).c_str (), channel ? "TRUE" : "FALSE",
			    model_channel ? "TRUE" : "FALSE", why)
		    || differ (("a registered session holds descriptor " + fs).c_str (), session ? "TRUE" : "FALSE",
			       model_session ? "TRUE" : "FALSE", why))
		  {
		    return false;
		  }
	      }
	  }
	for (int c = 1; c <= m_nc; c++)
	  {
	    in_reg += el (model, "inReg", c) == "TRUE";
	    seated += el (model, "seat", c) == "TRUE";
	    // where the connection's threads are
	    const std::string ss = el (model, "ss", c);
	    const std::string at = ss == "chan" ? "adopt.chan.start" : ss == "pre_reg" ? "adopt.direct.prepped" : "";
	    const std::string sess_at = ss == "running" ? "drv.sess.start" : ss == "unreg" ? "adopt.finish.erased"
					: ss == "off" ? "adopt.finish.done" : "";
	    if ((!at.empty () && m_site[c] != at) || (!sess_at.empty () && m_sess_site[c] != sess_at))
	      {
		why = " connection " + std::to_string (c) + " is at " + m_site[c] + " / " + m_sess_site[c]
		      + " in the code, the model at ss=" + ss;
		return false;
	      }
	  }
	if (!m_freed && (differ ("the registry's size", std::to_string (registered), std::to_string (in_reg), why)
			 || differ ("finishers", std::to_string (finishers), model.at ("finishers"), why)))
	  {
	    return false;
	  }
	if (differ ("the seats held", std::to_string (seats () - m_seat_base), std::to_string (seated), why)
	    || differ ("sessEnd", m_session_end ? "TRUE" : "FALSE", model.at ("sessEnd"), why))
	  {
	    return false;
	  }
	return true;
      }

      const model_path::path &m_path;
      const int m_nc, m_nf;
      std::unique_ptr<model_path::actor> m_k;
      THREAD_ENTRY *m_k_entry = nullptr;
      bool m_ok = false;
      int m_listen = -1, m_port = 0;
      int m_link_master = -1, m_link_server = -1;
      int m_seat_base = 0;
      std::vector<int> m_tool, m_master;	// the tool's end of each connection, cub_master's descriptor of it
      std::vector<int> m_flight;	// the reference in flight from cub_master to the server
      std::vector<int> m_fd_of;	// the model's descriptor number each connection got
      std::vector<std::string> m_site, m_sess_site;	// where each connection's channel and session threads are parked
      std::string m_k_site = IDLE;
      bool m_freed = false;	// the stop has returned: the manager is gone
      bool m_session_end = false;	// a session's end was the kind that is reported to a broker
  };

  /*
   * RemoteChannel: the first frame of a channel cub_master handed over. Before the path the test takes every seat of a
   * csql but Seats, makes the tool's session (a DIRECT_CONNECT that commits; its thread s0 parks at drv.sess.start)
   * on one of them, gives it a transaction and has it begin a request (registry_session_begin and
   * registry_request_begin run in its own thread). The second connection is adopted at the path's first step:
   * EarlySeat is that adoption, Frame is the adoption and the frame the tool sends; Connect, Cancel, TokenCancel,
   * Broker and Timeout are the channel's thread, parked at its sites; RequestEnd is registry_request_end in s0's
   * thread. Compared: the free seats (free), whether the second connection holds one (chSeat), the session's request
   * (exec), its transaction's interrupt (interrupted), and the answer the tool reads (outcome).
   */
  class remote_channel_driver
  {
    public:
      static constexpr const char *IDLE = model_path::scheduler::IDLE;

      explicit remote_channel_driver (const model_path::path &p)
	: m_path (p)
	, m_seats (std::stoi (p.constant ("Seats")))
	, m_k (new model_path::actor ("k"))
      {
	int pair[2];
	TRAN_STATE state;

	m_k->post ([this] { m_k_entry = claim_server_entry (); });
	// a peer that sends nothing is closed after a second
	(void) prm_set_integer_value (PRM_ID_TCP_CONNECTION_TIMEOUT, 1);
	m_ok = cubconn::adoption::start (database ()) == NO_ERROR;
	m_listen = loopback_listener (m_port);
	m_ok = m_ok && m_listen >= 0 && socketpair (AF_UNIX, SOCK_STREAM, 0, pair) == 0;
	if (!m_ok)
	  {
	    return;
	  }
	m_link_master = pair[0];
	m_link_server = pair[1];
	// the seats of a csql the test holds: all but Seats
	while (css_increment_num_conn (DB_CLIENT_TYPE_CSQL) == NO_ERROR)
	  {
	    m_held++;
	  }
	for (int k = 0; k < m_seats && m_held > 0; k++, m_held--)
	  {
	    css_decrement_num_conn (DB_CLIENT_TYPE_CSQL);
	  }
	// the tool's session on one of them
	expect_thread (g_channel_names, "ch0");
	expect_thread (g_session_names, "s0");
	m_ok = connect_tool (m_listen, m_port, m_tool0, m_master0)
	       && css_transfer_fd (m_link_master, m_master0, 1, SERVER_START_FOLD_CLIENT, DB_CLIENT_TYPE_CSQL)
	       && m_k->post ([this] { m_fd0 = receive_and_adopt (m_link_server, -1, false); }) == IDLE &&m_fd0 >= 0
	       &&model_path::scheduler::instance ().site_of ("ch0") == "adopt.chan.start" &&send_direct_connect (m_tool0)
	       &&model_path::scheduler::instance ().advance ("ch0") == "adopt.direct.prepped"
	       &&model_path::scheduler::instance ().advance ("ch0") == "adopt.direct.committed"
	       &&model_path::scheduler::instance ().advance ("ch0") == "adopt.chan.closed"
	       &&model_path::scheduler::instance ().site_of ("s0") == "drv.sess.start";
	release ("ch0");
	bool executing = false;
	m_ok = m_ok && cubconn::adoption::bridge_adoption_session (m_fd0, &m_token, &executing);
	if (!m_ok)
	  {
	    return;
	  }
	m_k->post ([this, &state]
	{
	  m_tran = logtb_assign_tran_index (m_k_entry, NULL_TRANID, TRAN_ACTIVE, NULL, &state, TRAN_LOCK_INFINITE_WAIT,
					    TRAN_READ_COMMITTED);
	  m_k_entry->tran_index = NULL_TRAN_INDEX;
	});
	cubconn::adoption::registry_set_tran_index (m_token, m_tran, SESSION_ID, false);
	const std::uint32_t token = m_token;
	m_ok = m_tran != NULL_TRAN_INDEX
	       && model_path::scheduler::instance ().inject ("s0", [token]
	{
	  (void) cubconn::adoption::registry_session_begin (token, NULL);	// before the session's thread has an entry
	  cubconn::adoption::registry_request_begin ();
	}) == "drv.sess.start";
      }

      ~remote_channel_driver ()
      {
	model_path::scheduler::instance ().uninstall ();
	for (int *fd :
	     {
		     &m_tool0, &m_master0, &m_tool1, &m_master1, &m_link_master, &m_link_server, &m_listen
	     })
	  {
	    if (*fd >= 0)
	      {
		close (*fd);
		*fd = -1;
	      }
	  }
	m_k.reset ();
	cubconn::adoption::stop ();
	for (; m_held > 0; m_held--)
	  {
	    css_decrement_num_conn (DB_CLIENT_TYPE_CSQL);
	  }
	if (m_tran != NULL_TRAN_INDEX)
	  {
	    const int boot_tran = g_boot_thread->tran_index;
	    g_boot_thread->tran_index = m_tran;
	    (void) log_abort (g_boot_thread, m_tran);
	    logtb_release_tran_index (g_boot_thread, m_tran);
	    g_boot_thread->tran_index = boot_tran;
	  }
	if (m_k_entry != nullptr)
	  {
	    m_k_entry->tran_index = NULL_TRAN_INDEX;
	    m_k_entry->m_status = cubthread::entry::status::TS_DEAD;
	  }
      }

      std::size_t follow (std::string &why)
      {
	std::size_t i;
	if (!m_ok)
	  {
	    why = " the tool's session could not be set up";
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
		return i;
	      }
	  }
	return i;
      }

      bool invariants_hold (std::string &)
      {
	return true;
      }

    private:
      static constexpr std::uint32_t SESSION_ID = 7;

      static void release (const std::string &name)
      {
	(void) model_path::scheduler::instance ().advance (name, std::chrono::milliseconds (0));
      }

      // the second connection reaches the server: cub_master passes it and the connector adopts it
      bool adopt_second (std::string &why)
      {
	if (m_fd1 >= 0)
	  {
	    return true;
	  }
	expect_thread (g_channel_names, "ch1");
	if (!connect_tool (m_listen, m_port, m_tool1, m_master1)
	    || !css_transfer_fd (m_link_master, m_master1, 2, SERVER_START_FOLD_CLIENT, DB_CLIENT_TYPE_CSQL)
	    || m_k->post ([this] { m_fd1 = receive_and_adopt (m_link_server, -1, false); }) != IDLE || m_fd1 < 0)
	  {
	    why = " the second connection was not adopted";
	    return false;
	  }
	close (m_master1);
	m_master1 = -1;
	m_ch1 = model_path::scheduler::instance ().site_of ("ch1");
	if (m_ch1 != "adopt.chan.start")
	  {
	    why = " no channel thread started for the second connection";
	    return false;
	  }
	return true;
      }

      bool channel_to (const char *until, std::string &why)
      {
	m_ch1 = model_path::scheduler::instance ().advance ("ch1", std::chrono::seconds (10));
	if (m_ch1 != until)
	  {
	    why = " the channel went to " + (m_ch1.empty () ? std::string ("no site") : m_ch1) + ", not to " + until;
	    return false;
	  }
	return true;
      }

      // the channel's answer as the tool reads it
      std::string answer ()
      {
	cubconn::adoption::msg_header header;
	struct pollfd p = { m_tool1, POLLIN, 0 };
	if (poll (&p, 1, 3000) <= 0)
	  {
	    return "none";
	  }
	if (recv (m_tool1, &header, sizeof (header), MSG_WAITALL) != (ssize_t) sizeof (header))
	  {
	    return "closed";
	  }
	std::vector<char> body (header.length);
	if (header.length > 0 && recv (m_tool1, body.data (), header.length, MSG_WAITALL) != (ssize_t) header.length)
	  {
	    return "closed";
	  }
	switch ((cubconn::adoption::msg_op) header.op)
	  {
	  case cubconn::adoption::msg_op::CANCEL_REPLY:
	    return reinterpret_cast<const cubconn::adoption::cancel_reply_body *> (body.data ())->cancelled ? "cancelled"
		   : "closed";
	  case cubconn::adoption::msg_op::HANDOFF_REJECT:
	    return reinterpret_cast<const cubconn::adoption::reject_body *> (body.data ())->reason
		   == (std::int32_t) cubconn::adoption::reject_reason::CLIENTS_EXCEEDED ? "exceeded" : "closed";
	  case cubconn::adoption::msg_op::DIRECT_ACCEPT:
	    return "session";
	  case cubconn::adoption::msg_op::HELLO_ACK:
	    return "broker_op";
	  default:
	    return "closed";
	  }
      }

      bool take (std::size_t i, std::string &why)
      {
	const std::string &action = m_path.steps[i].action;
	const std::map<std::string, std::string> &to = m_path.steps[i].state;

	if (action == "EarlySeat")
	  {
	    return adopt_second (why);
	  }
	if (action == "Frame")
	  {
	    const std::string frame = to.at ("frame");
	    if (!adopt_second (why))
	      {
		return false;
	      }
	    bool sent = true;
	    if (frame == "connect")
	      {
		sent = send_direct_connect (m_tool1);
	      }
	    else if (frame == "cancel" || frame == "tokencancel")
	      {
		cubconn::adoption::session_ref_body ref;
		memset (&ref, 0, sizeof (ref));
		ref.token = m_token;
		ref.has_session_id = frame == "cancel";
		ref.session_id = frame == "cancel" ? SESSION_ID : 0;
		sent = send_frame (m_tool1, cubconn::adoption::msg_op::CANCEL, &ref, sizeof (ref));
	      }
	    else if (frame == "broker")
	      {
		cubconn::adoption::hello_body hello;
		memset (&hello, 0, sizeof (hello));
		hello.proto_version = cubconn::adoption::PROTO_VERSION;
		strncpy (hello.broker_name, "query_editor", sizeof (hello.broker_name) - 1);
		sent = send_frame (m_tool1, cubconn::adoption::msg_op::HELLO, &hello, sizeof (hello));
	      }
	    if (!sent)
	      {
		why = " the tool could not send its frame";
		return false;
	      }
	    return true;
	  }
	if (action == "Connect")
	  {
	    expect_thread (g_session_names, "s1");
	    if (to.at ("outcome") == "session")
	      {
		return channel_to ("adopt.direct.prepped", why) && channel_to ("adopt.direct.committed", why);
	      }
	    return channel_to ("adopt.chan.closed", why);
	  }
	if (action == "Broker" && to.at ("outcome") == "broker_op")
	  {
	    return channel_to ("adopt.hello.acked", why);	// the remote channel took the broker's op
	  }
	if (action == "Cancel" || action == "TokenCancel" || action == "Broker" || action == "Timeout")
	  {
	    return channel_to ("adopt.chan.closed", why);
	  }
	if (action == "RequestEnd")
	  {
	    const int tran = m_tran;
	    if (model_path::scheduler::instance ().inject ("s0", [tran]
	    {
	      cubconn::adoption::registry_request_end (tran, false);
	      }) != "drv.sess.start")
	    {
	      why = " the session did not end its request";
	      return false;
	    }
	    return true;
	  }
	why = " no driver step for action " + action;
	return false;
      }

      bool compare (const std::map<std::string, std::string> &model, std::string &why)
      {
	std::uint32_t token;
	bool executing = false;
	int free_seats = 0;
	(void) cubconn::adoption::bridge_adoption_session (m_fd0, &token, &executing);
	while (css_increment_num_conn (DB_CLIENT_TYPE_CSQL) == NO_ERROR)
	  {
	    free_seats++;
	  }
	for (int k = 0; k < free_seats; k++)
	  {
	    css_decrement_num_conn (DB_CLIENT_TYPE_CSQL);
	  }
	// the seats taken: the test's, the session's and the second connection's
	const bool ch_seat = m_seats - 1 - free_seats > 0;
	const bool interrupted = LOG_FIND_TDES (m_tran)->interrupt != 0;
	if (model.at ("outcome") != "pending" && m_outcome.empty ())
	  {
	    m_outcome = answer ();
	  }
	const std::map<std::string, std::string> code =
	{
	  { "free", std::to_string (free_seats) }, { "chSeat", ch_seat ? "TRUE" : "FALSE" },
	  { "exec", executing ? "TRUE" : "FALSE" }, { "interrupted", interrupted ? "TRUE" : "FALSE" },
	  { "outcome", m_outcome.empty () ? "pending" : m_outcome }
	};
	for (const auto &kv : code)
	  {
	    if (model.at (kv.first) != kv.second)
	      {
		why = " " + kv.first + " is " + kv.second + " in the code, " + model.at (kv.first) + " in the model";
		return false;
	      }
	  }
	return true;
      }

      const model_path::path &m_path;
      const int m_seats;
      std::unique_ptr<model_path::actor> m_k;
      THREAD_ENTRY *m_k_entry = nullptr;
      bool m_ok = false;
      int m_held = 0;		// the seats of a csql the test holds
      int m_listen = -1, m_port = 0, m_link_master = -1, m_link_server = -1;
      int m_tool0 = -1, m_master0 = -1, m_fd0 = -1;	// the tool's session
      int m_tool1 = -1, m_master1 = -1, m_fd1 = -1;	// the second connection
      std::uint32_t m_token = 0;
      int m_tran = NULL_TRAN_INDEX;
      std::string m_ch1;
      std::string m_outcome;
  };

  /*
   * RemoteAdmit: which connection cub_master hands over becomes a session, and which utility request it may run. The
   * path's first state holds the inputs: the client type (csql, an admin tool, the log receiver), where the connection
   * comes from (this host or an HA node: near; another host), whether the password is the declared user's, the mark
   * "DBA on the word of my OS user", whether the user is of the DBA group, whether the type writes on a standby, and
   * the request (on files its tool names: unloaddb; any other is DBA-only, its tool logging in as DBA: tranlist).
   * The address class is the answer to the choice adopt.peer_near; the users are the fixture's. Decide is the
   * connection: its DIRECT_CONNECT, the session's login, the reply the tool reads. Request is one utility request and
   * its reply; the test answers the file operations a session of another host asks its tool for (#693) and counts
   * them.
   */
  class remote_admit_driver
  {
    public:
      explicit remote_admit_driver (const model_path::path &p)
	: m_path (p)
	, m_k (new model_path::actor ("k"))
      {
	int pair[2];
	const char *databases = getenv ("CUBRID_DATABASES");

	m_k->post ([this] { m_k_entry = claim_server_entry (); });
	m_ok = cubconn::adoption::start (database ()) == NO_ERROR;
	m_listen = loopback_listener (m_port);
	m_ok = m_ok && m_listen >= 0 && socketpair (AF_UNIX, SOCK_STREAM, 0, pair) == 0;
	m_link_master = pair[0];
	m_link_server = pair[1];
	m_out_dir = std::string (databases != nullptr ? databases : ".") + "/" + database () + "_unload";
	(void) mkdir (m_out_dir.c_str (), 0700);
	remove_outputs ();
      }

      ~remote_admit_driver ()
      {
	model_path::scheduler::instance ().uninstall ();
	for (int *fd :
	     {
		     &m_tool, &m_master, &m_link_master, &m_link_server, &m_listen
	     })
	  {
	    if (*fd >= 0)
	      {
		close (*fd);
		*fd = -1;
	      }
	  }
	m_k.reset ();
	cubconn::adoption::stop ();
	remove_outputs ();
	(void) rmdir (m_out_dir.c_str ());
	if (m_k_entry != nullptr)
	  {
	    m_k_entry->tran_index = NULL_TRAN_INDEX;
	    m_k_entry->m_status = cubthread::entry::status::TS_DEAD;
	  }
      }

      std::size_t follow (std::string &why)
      {
	std::size_t i;
	if (!m_ok)
	  {
	    why = " the adoption manager could not be set up";
	    return 0;
	  }
	const std::map<std::string, std::string> &in = m_path.steps[0].state;
	for (i = 1; i < m_path.steps.size (); i++)
	  {
	    if (getenv ("MODEL_PATH_TRACE") != NULL)
	      {
		std::cerr << "step " << m_path.steps[i].n << " " << m_path.steps[i].action << std::endl;
	      }
	    const std::string &action = m_path.steps[i].action;
	    const std::map<std::string, std::string> &to = m_path.steps[i].state;
	    if (action == "Decide")
	      {
		const std::string outcome = decide (in, why);
		if (outcome != to.at ("outcome"))
		  {
		    why += " the connection ended as " + outcome + " in the code, " + to.at ("outcome") + " in the model";
		    return i;
		  }
	      }
	    else if (action == "Request")
	      {
		std::string opens;
		const std::string req = request (in, opens, why);
		if (req != to.at ("req") || opens != to.at ("opens"))
		  {
		    why += " the request ended as " + req + " with the files opened by " + opens + " in the code, "
			   + to.at ("req") + " by " + to.at ("opens") + " in the model";
		    return i;
		  }
	      }
	    else
	      {
		why = " no driver step for action " + action;
		return i;
	      }
	  }
	return i;
      }

      bool invariants_hold (std::string &)
      {
	return true;
      }

    private:
      static bool yes (const std::map<std::string, std::string> &in, const char *name)
      {
	return in.at (name) == "TRUE";
      }

      static void put_be32 (std::string &out, int v)
      {
	const uint32_t n = htonl ((uint32_t) v);
	out.append ((const char *) &n, 4);
      }

      static int get_be32 (const std::string &in, std::size_t at)
      {
	uint32_t n;
	memcpy (&n, in.data () + at, 4);
	return (int) ntohl (n);
      }

      static std::string field (const std::string &text, std::size_t size)
      {
	std::string out (size, '\0');
	memcpy (&out[0], text.data (), std::min (text.size (), size));
	return out;
      }

      bool say (const std::string &bytes)
      {
	return send (m_tool, bytes.data (), bytes.size (), MSG_NOSIGNAL) == (ssize_t) bytes.size ();
      }

      std::string take (std::size_t size)
      {
	std::string bytes (size, '\0');
	return recv (m_tool, &bytes[0], size, MSG_WAITALL) == (ssize_t) size ? bytes : std::string ();
      }

      void remove_outputs ()
      {
	for (const char *suffix :
	     { "_schema", "_objects", "_indexes", "_trigger", "_info", "_serial"
	     })
	  {
	    (void) unlink ((m_out_dir + "/r705" + suffix).c_str ());
	  }
      }

      bool outputs_exist () const
      {
	return access ((m_out_dir + "/r705_schema").c_str (), F_OK) == 0;
      }

      static std::string code_name (int code)
      {
	// a wrong password: the server's admission (-171) or the client half's login (au_login, -1385)
	return code == ER_AU_INVALID_PASSWORD
	       || code == ER_AU_REJECT_LOGIN ? "ER_AU_INVALID_PASSWORD" : code == ER_INACCESSIBLE_IP ? "ER_INACCESSIBLE_IP"
	       : code == ER_AU_DBA_ONLY ? "ER_AU_DBA_ONLY" : "error " + std::to_string (code);
      }

      // the connection and its login: "session" or the error the tool reads
      std::string decide (const std::map<std::string, std::string> &in, std::string &why)
      {
	const std::string ctype = in.at ("ctype");
	const bool near = in.at ("addr") != "other";
	const bool trust = yes (in, "trust");
	const int client_type = ctype == "csql" ? DB_CLIENT_TYPE_CSQL : ctype == "copier" ? DB_CLIENT_TYPE_LOG_COPIER
				: yes (in, "wos") ? DB_CLIENT_TYPE_ADMIN_COMPACTDB_WOS : DB_CLIENT_TYPE_ADMIN_UTILITY;
	// the user: DBA with a password (net_server_request's CHECK_AUTHORIZATION takes DBA alone), a DBA group member
	// without one (the mark on a right empty password), or one outside the group
	m_user = !yes (in, "dba") ? "r705pub" : (trust && yes (in, "pw")) ? "r705dban" : "dba";
	const std::string password = trust ? "" : yes (in, "pw") ? "r705pw" : "r705no";
	// one on files its tool names, or one whose tool logs in as DBA on develop (tranlist: the request table gives
	// LOG_GETPACK_TRANTB to any user, so the fold boundary's DBA check alone refuses it)
	m_utility = yes (in, "reqFiles") ? "unloaddb" : "tranlist";

	model_path::scheduler::instance ().set_choice ([near] (const std::string &choice, const void *, bool computed)
	{
	  return choice == "adopt.peer_near" ? near : computed;
	});
	if (!connect_tool (m_listen, m_port, m_tool, m_master)
	    || !css_transfer_fd (m_link_master, m_master, 1, SERVER_START_FOLD_CLIENT, client_type)
	    || m_k->post ([this] { m_fd = receive_and_adopt (m_link_server, -1, false); }) != model_path::scheduler::IDLE
	    || m_fd < 0)
	  {
	    why = " the connection was not adopted";
	    return "none";
	  }
	struct timeval limit = { 20, 0 };
	(void) setsockopt (m_tool, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof (limit));

	std::string header (10, '\0');
	memcpy (&header[0], "CUBRK", 5);
	header[5] = 1;	// CAS_CLIENT_CCI
	header[6] = (char) (0x40 | 13);	// CAS_PROTO_INDICATOR | the protocol
	header[7] = (char) (0x80 | 0x40);	// BROKER_RENEWED_ERROR_CODE | BROKER_SUPPORT_HOLDABLE_RESULT
	header[8] = trust ? 2 : 0;	// UTIL_CONNECT_TRUST_OS_USER
	const std::string url = client_type == DB_CLIENT_TYPE_CSQL
				|| ctype == "copier" ? "thin_csql" : "thin_util:" + m_utility;
	const std::string body = std::string (1, (char) client_type) + std::string (3, '\0') + header + field (database (), 32)
				 + field (m_user, 32) + field (password, 32) + field (url, 512) + std::string (20, '\0');
	if (!send_frame (m_tool, cubconn::adoption::msg_op::DIRECT_CONNECT, body.data (), body.size ()))
	  {
	    why = " the tool could not send its first frame";
	    return "none";
	  }

	cubconn::adoption::msg_header frame;
	const std::string head = take (sizeof (frame));
	if (head.empty ())
	  {
	    return "closed";
	  }
	memcpy (&frame, head.data (), sizeof (frame));
	if ((cubconn::adoption::msg_op) frame.op == cubconn::adoption::msg_op::HANDOFF_REJECT)
	  {
	    const std::string value = take (frame.length);
	    const int reason = value.size () >= 4 ? * (const int32_t *) value.data () : 0;
	    return reason == (int) cubconn::adoption::reject_reason::INACCESSIBLE_IP ? "ER_INACCESSIBLE_IP"
		   : "refused " + std::to_string (reason);
	  }
	// DIRECT_ACCEPT, then the session's connect reply: a length, the CAS info, then an error frame or the session
	const std::string length = take (4);
	const std::string reply = length.empty () ? std::string () : take (4 + get_be32 (length, 0));
	if (reply.size () < 8)
	  {
	    return "closed";
	  }
	if (get_be32 (reply, 4) < 0)
	  {
	    return code_name (reply.size () >= 12 ? get_be32 (reply, 8) : 0);
	  }
	m_session = true;
	return "session";
      }

      // one utility request: "run", "ER_AU_DBA_ONLY", "not_supported"; opens: who opened the files its tool names
      std::string request (const std::map<std::string, std::string> &in, std::string &opens, std::string &why)
      {
	auto arg_int = [] (std::string &out, int v)
	{
	  put_be32 (out, 4);
	  put_be32 (out, v);
	};
	auto arg_str = [] (std::string &out, const std::string &text)
	{
	  put_be32 (out, (int) text.size () + 1);
	  out += text;
	  out.push_back ('\0');
	};
	std::string body (1, (char) CAS_FC_CSQL_REQUEST);
	arg_int (body, CAS_CSQL_SUB_UTILITY);
	arg_str (body, m_utility);
	if (m_utility == "unloaddb")
	  {
	    // the schema into the test's directory, of the whole database for a member of the DBA group (unloaddb_thin:
	    // UNLD_REQ_SCHEMA_ONLY | UNLD_REQ_HAS_OUTPUT_PATH, and UNLD_REQ_AS_DBA, which develop refuses to another user)
	    const int as_dba = yes (in, "dba") ? 0x0200 : 0;
	    const int ints[CAS_CSQL_UTILITY_INT_ARGS] = { 0x0008 | as_dba | 0x1000, 0, 100, 1024, 100, -1, 0 | (1 << 8), 0 };
	    for (int v : ints)
	      {
		arg_int (body, v);
	      }
	    arg_str (body, database ());
	    arg_str (body, "\n" + m_out_dir + "\nr705\n" + m_user + "\nunloaddb\n\n");
	    arg_str (body, "18\n" + m_out_dir);
	  }
	else
	  {
	    for (int k = 0; k < CAS_CSQL_UTILITY_INT_ARGS; k++)
	      {
		arg_int (body, 0);
	      }
	    for (int k = 0; k < CAS_CSQL_UTILITY_STR_ARGS; k++)
	      {
		arg_str (body, k == 0 && m_utility != "checkdb" ? database () : "");	// checkdb: no table names
	      }
	  }
	std::string frame;
	put_be32 (frame, (int) body.size ());
	frame += std::string (4, '\0');
	if (!say (frame + body))
	  {
	    why = " the request could not be sent";
	    return "none";
	  }

	int file_ops = 0, status = 0;
	std::string text;
	for (bool more = true; more;)
	  {
	    const std::string length = take (4);
	    const std::string reply = length.empty () ? std::string () : take (4 + get_be32 (length, 0));
	    if (reply.size () < 4 + 9)
	      {
		why = " the reply ended early";
		return "closed";
	      }
	    if (get_be32 (reply, 4) < 0)
	      {
		return code_name (reply.size () >= 12 ? get_be32 (reply, 8) : 0);
	      }
	    status = get_be32 (reply, 8);
	    more = false;
	    for (std::size_t pos = 4 + 9; pos < reply.size ();)
	      {
		const int tag = (unsigned char) reply[pos++];
		if (tag == CAS_CSQL_CHUNK_END)
		  {
		    break;
		  }
		if (tag == CAS_CSQL_CHUNK_MORE)
		  {
		    more = true;
		    break;
		  }
		const int clen = get_be32 (reply, pos);
		pos += 4;
		if (tag == CAS_CSQL_CHUNK_FILE)
		  {
		    const int op = get_be32 (reply, pos);
		    const int arg1 = get_be32 (reply, pos + 8);
		    int result = 0;
		    std::string answer;
		    file_ops++;
		    if (op == CAS_CSQL_FILE_OPEN)
		      {
			result = file_ops;
			answer = std::string (8, '\0');
		      }
		    else if (op == CAS_CSQL_FILE_WRITE)
		      {
			result = clen - CAS_CSQL_FILE_HEAD_SIZE;
		      }
		    else if (op == CAS_CSQL_FILE_ACCESS)
		      {
			result = -ENOENT;
		      }
		    (void) arg1;
		    std::string out;
		    put_be32 (out, 4 + (int) answer.size ());
		    out += std::string (4, '\xff');
		    put_be32 (out, result);
		    if (!say (out + answer))
		      {
			why = " a file operation could not be answered";
			return "closed";
		      }
		  }
		else if (tag == CAS_CSQL_CHUNK_LOG && clen >= 4)
		  {
		    m_last_error = get_be32 (reply, pos);	// the packed error record: its code first
		    for (int k = 0; k < clen; k++)
		      {
			const char c = reply[pos + k];
			m_last_record.push_back (c >= ' ' && c < 127 ? c : '.');
		      }
		  }
		else if (tag == CAS_CSQL_CHUNK_OUT || tag == CAS_CSQL_CHUNK_ERR || tag == CAS_CSQL_CHUNK_STDOUT)
		  {
		    text.append (reply, pos, clen);
		  }
		pos += clen;
	      }
	  }
	opens = file_ops > 0 ? "tool" : (m_utility == "unloaddb" && outputs_exist ()) ? "server" : "none";
	if (getenv ("MODEL_PATH_TRACE") != NULL)
	  {
	    std::cerr << m_utility << " as " << m_user << ": status " << status << ", error " << m_last_error << ", text: "
		      << text << ", record: " << m_last_record << std::endl;
	  }
	if (text.find ("another host") != std::string::npos || text.find ("not supported") != std::string::npos)
	  {
	    return "not_supported";
	  }
	if (status != 0 && (m_last_error == ER_AU_DBA_ONLY || text.find ("DBA") != std::string::npos))
	  {
	    return "ER_AU_DBA_ONLY";
	  }
	if (status != 0)
	  {
	    why = " the utility ended with status " + std::to_string (status) + ": " + text.substr (0, 200);
	    return "failed";
	  }
	return "run";
      }

      const model_path::path &m_path;
      std::unique_ptr<model_path::actor> m_k;
      THREAD_ENTRY *m_k_entry = nullptr;
      bool m_ok = false;
      int m_listen = -1, m_port = 0, m_link_master = -1, m_link_server = -1;
      int m_tool = -1, m_master = -1, m_fd = -1;
      bool m_session = false;
      std::string m_user, m_utility, m_out_dir;
      int m_last_error = 0;
      std::string m_last_record;
  };

  /*
   * AdmissionPush: a broker turns a driver away where the driver waits for the ack of its header, on the admission
   * verdicts its servers pushed to it. The broker is broker_direct.cpp of this binary (start_broker), a read-write
   * broker, so a server refuses its type in STANDBY and takes it in ACTIVE (st[s]). One model server is the server of
   * this process (the test's database): s1, or s2 when s1 is never up. Another one that is up is a stub of the test on
   * its own database's adoption socket: it answers HELLO, RESYNC and sends ADMISSION as the driver's steps say (the
   * server's code of those steps is the real server's, which the paths of s1 drive); one never up is a database with no
   * server. The threads: per server the server's channel thread of the broker's channel ("sch.<s>", bound at
   * adopt.hello.acked), the broker's channel reader ("rd.<s>", bound at its first brd.reader site) and the dialer
   * ("dl.<s>", channel_get_or_dial as a dispatch calls it); the changers t1 and t2; the dispatcher ("dp",
   * brd_dispatch_job); k, which stops and starts the adoption manager. A driver is a loopback connection of the test.
   */
  class admission_driver
  {
    public:
      explicit admission_driver (const model_path::path &p)
	: m_path (p)
      {
	const std::map<std::string, std::string> &in = p.steps[0].state;
	for (const char *s :
	     { "s1", "s2"
	     })
	  {
	    if (in.count (std::string ("up.") + s) != 0)
	      {
		m_servers.push_back (s);
	      }
	  }
	// the real server: s1, unless s1 is never up and s2 is
	m_real = "s1";
	if (m_servers.size () == 2 && !ever_up ("s1") && ever_up ("s2"))
	  {
	    m_real = "s2";
	  }
	for (const std::string &s : m_servers)
	  {
	    server &v = m_srv[s];
	    v.role = s == m_real ? REAL : ever_up (s) ? STUB : NONE;
	    v.db = v.role == REAL ? std::string (database ()) : v.role == STUB ? "r705stub" : "r705noserver";
	    v.up = in.at ("up." + s) == "TRUE";
	    v.refuses = in.at ("st." + s) == "TRUE";
	  }

	for (const char *name :
	     { "k", "t1", "t2", "dp"
	     })
	  {
	    m_actor[name].reset (new model_path::actor (name));
	  }
	for (const std::string &s : m_servers)
	  {
	    m_actor["dl." + s].reset (new model_path::actor ("dl." + s));
	  }
	m_actor["k"]->post ([this] { m_k_entry = claim_server_entry (); });
	// the broker's threads too: in the server's library a parameter is read through the thread's entry
	for (auto &a : m_actor)
	  {
	    if (a.first != "k")
	      {
		THREAD_ENTRY **slot = &m_entries[a.first];
		a.second->post ([slot] { *slot = claim_server_entry (); });
	      }
	  }
	m_listen = loopback_listener (m_port);

	server &real = m_srv[m_real];
	set_state (real.refuses);
	m_ok = m_listen >= 0 && g_broker && (!real.up || cubconn::adoption::start (database ()) == NO_ERROR);
	for (auto &e : m_srv)
	  {
	    if (e.second.role == STUB && e.second.up)
	      {
		m_ok = m_ok && stub_listen (e.second);
	      }
	  }
      }

      ~admission_driver ()
      {
	model_path::scheduler::instance ().uninstall ();
	shut (m_client);
	shut (m_listen);
	for (auto &e : m_srv)
	  {
	    shut (e.second.stub_fd);
	    shut (e.second.stub_listen);
	    if (!e.second.stub_path.empty ())
	      {
		(void) unlink (e.second.stub_path.c_str ());
	      }
	  }
	for (auto &a : m_actor)
	  {
	    a.second.reset ();
	  }
	if (g_broker)
	  {
	    brd_final ();
	    g_broker = false;
	  }
	cubconn::adoption::stop ();
	set_state (false);
	free (g_broker_shm);
	if (m_k_entry != nullptr)
	  {
	    m_entries["k"] = m_k_entry;
	  }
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
	    why = " the adoption manager, the broker, a stub server or the drivers' port could not be set up";
	    return 0;
	  }
	// a reject path with an event dropped is left by an action; one with an outcome changed, by the compare of its
	// last state
	const bool states = m_path.expect.compare (0, 6, "reject") != 0 || m_path.expect.find (" dropped") == std::string::npos;
	for (i = 1; i < m_path.steps.size (); i++)
	  {
	    if (getenv ("MODEL_PATH_TRACE") != NULL)
	      {
		std::cerr << "step " << m_path.steps[i].n << " " << m_path.steps[i].action << " " << server_of (i)
			  << std::endl;
	      }
	    if (!take (i, why) || (states && !compare (m_path.steps[i].state, why)))
	      {
		return i;
	      }
	  }
	return i;
      }

      bool invariants_hold (std::string &)
      {
	return true;
      }

    private:
      enum kind { REAL, STUB, NONE };
      struct server
      {
	kind role = NONE;
	std::string db;
	bool up = false, refuses = false;
	bool hv = false;			// a stub's HELLO read
	std::map<std::string, bool> val;	// a stub's changers' reads
	int stub_listen = -1, stub_fd = -1;
	std::string stub_path;
      };
      static constexpr std::chrono::milliseconds BLOCKS { 300 };

      model_path::scheduler &sched ()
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

      static void set_state (bool refuses)
      {
	bridge_ha_server_state_set (refuses ? HA_SERVER_STATE_STANDBY : HA_SERVER_STATE_ACTIVE);
      }

      static std::uint32_t bit (bool refuses)
      {
	return refuses ? cubconn::adoption::admission_type_bit (READ_WRITE_ACCESS_MODE, 0) : 0;
      }

      bool ever_up (const std::string &s) const
      {
	if (m_path.steps[0].state.at ("up." + s) == "TRUE")
	  {
	    return true;
	  }
	for (const model_path::step &st : m_path.steps)
	  {
	    if (st.action == "Start" && st.who () == s)
	      {
		return true;
	      }
	  }
	return false;
      }

      // the stub listens where the broker dials its database (broker_direct.cpp adoption_socket_path)
      bool stub_listen (server &v)
      {
	const char *tmp = envvar_get ("TMP");
	v.stub_path = std::string (tmp != nullptr && tmp[0] != '\0' ? tmp : "/tmp") + "/" + envvar_prefix () + "_adopt_" + v.db;
	struct sockaddr_un addr;
	memset (&addr, 0, sizeof (addr));
	addr.sun_family = AF_UNIX;
	if (v.stub_path.size () >= sizeof (addr.sun_path))
	  {
	    return false;
	  }
	strcpy (addr.sun_path, v.stub_path.c_str ());
	(void) unlink (v.stub_path.c_str ());
	v.stub_listen = socket (AF_UNIX, SOCK_STREAM, 0);
	return v.stub_listen >= 0 && bind (v.stub_listen, (struct sockaddr *) &addr, sizeof (addr)) == 0
	       && listen (v.stub_listen, 4) == 0;
      }

      // a stub reads the broker's next request: its op
      bool stub_read (server &v, cubconn::adoption::msg_op op, std::string &why)
      {
	cubconn::adoption::msg_header h;
	struct timeval limit = { 5, 0 };
	(void) setsockopt (v.stub_fd, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof (limit));
	std::string body;
	do
	  {
	    if (recv (v.stub_fd, &h, sizeof (h), MSG_WAITALL) != (ssize_t) sizeof (h))
	      {
		why = " the stub of " + v.db + " got no request";
		return false;
	      }
	    body.assign (h.length, '\0');
	    if (h.length > 0 && recv (v.stub_fd, &body[0], h.length, MSG_WAITALL) != (ssize_t) h.length)
	      {
		why = " the stub of " + v.db + " got a short request";
		return false;
	      }
	  }
	while ((cubconn::adoption::msg_op) h.op == cubconn::adoption::msg_op::ADMISSION_ACK);	// HaNotice's, not this spec's
	if ((cubconn::adoption::msg_op) h.op != op)
	  {
	    why = " the stub of " + v.db + " got op " + std::to_string (h.op);
	    return false;
	  }
	return true;
      }

      bool stub_admission (server &v, bool refuses)
      {
	cubconn::adoption::admission_body body;
	body.refused_types = bit (refuses);
	return send_frame (v.stub_fd, cubconn::adoption::msg_op::ADMISSION, &body, sizeof (body));
      }

      // the changer of a Write on server s: one whose push is ahead after the step, the one that was idle first
      std::string changer (std::size_t i, const std::string &s)
      {
	const std::map<std::string, std::string> &from = m_path.steps[i - 1].state, &to = m_path.steps[i].state;
	std::string pushing;
	for (const char *t :
	     { "t1", "t2"
	     })
	  {
	    const std::string key = "pc." + s + "." + t;
	    if (from.at (key) == "idle" && to.at (key) != "idle")
	      {
		return t;
	      }
	    if (pushing.empty () && to.at (key) == "push")
	      {
		pushing = t;
	      }
	  }
	return pushing.empty () ? "t1" : pushing;
      }

      // the changer of server s that leaves `phase` with this step
      std::string leaving (std::size_t i, const std::string &s, const char *phase)
      {
	const std::map<std::string, std::string> &from = m_path.steps[i - 1].state, &to = m_path.steps[i].state;
	for (const char *t :
	     { "t1", "t2"
	     })
	  {
	    const std::string key = "pc." + s + "." + t;
	    if (from.at (key) == phase && to.at (key) != phase)
	      {
		return t;
	      }
	  }
	return "";
      }

      bool at (const std::string &name, const char *site, const std::string &got, std::string &why)
      {
	if (got != site)
	  {
	    why = " " + name + " is at '" + got + "', not at " + site;
	    return false;
	  }
	return true;
      }

      // the server a step is about: its actor or a key when that is a server (a trace step's actor is the run's label),
      // else the server whose variables the step changed (a second Write of a changer whose push is ahead changes
      // no pc), else the only server
      std::string server_of (std::size_t i) const
      {
	const model_path::step &step = m_path.steps[i];
	for (const std::string &s : m_servers)
	  {
	    if (step.actor == s || std::find (step.keys.begin (), step.keys.end (), s) != step.keys.end ())
	      {
		return s;
	      }
	  }
	const std::map<std::string, std::string> &from = m_path.steps[i - 1].state;
	for (const auto &kv : step.state)
	  {
	    const auto old = from.find (kv.first);
	    const std::size_t dot = kv.first.rfind ('.');
	    if (old != from.end () && old->second != kv.second && dot != std::string::npos)
	      {
		const std::string s = kv.first.substr (dot + 1);
		if (std::find (m_servers.begin (), m_servers.end (), s) != m_servers.end ())
		  {
		    return s;
		  }
	      }
	  }
	return m_servers[0];
      }

      // a driver connects and a receiver thread takes it (brd_park_client); the answer where it waits for the ack
      bool park (std::string &why)
      {
	int server_end = -1;
	shut (m_client);
	if (!connect_tool (m_listen, m_port, m_client, server_end))
	  {
	    why = " the driver could not connect";
	    return false;
	  }
	struct timeval limit = { 10, 0 };
	(void) setsockopt (m_client, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof (limit));
	T_MAX_HEAP_NODE job;
	memset (&job, 0, sizeof (job));
	job.id = ++m_job_id;
	job.clt_sock_fd = server_end;
	job.ip_addr[0] = 127;
	job.ip_addr[3] = 1;
	memcpy (job.driver_info, "CUBRK", 5);
	job.driver_info[5] = 1;	// CAS_CLIENT_CCI
	job.driver_info[6] = (char) (0x40 | 13);	// CAS_PROTO_INDICATOR | the protocol
	job.driver_info[7] = (char) (0x80 | 0x40);	// BROKER_RENEWED_ERROR_CODE | BROKER_SUPPORT_HOLDABLE_RESULT
	// ParkNoChan dials the listening servers inside the call (Dial .. Publish in one model step): the receiver runs on a
	// thread the scheduler does not park, and the threads that dial wakes are not named
	std::thread receiver ([server_end, job] () mutable
	{
	  THREAD_ENTRY *entry = claim_server_entry ();
	  brd_park_client (server_end, &job);
	  entry->m_status = cubthread::entry::status::TS_DEAD;
	});
	int first = -1;
	const bool answered = recv (m_client, &first, sizeof (first), MSG_WAITALL) == (ssize_t) sizeof (first);
	receiver.join ();
	m_answer = !answered ? "closed" : first == 0 ? "acked" : "refused";
	return true;
      }

      // after the ack the driver sends its db_info; the dispatcher takes the job and the session answers
      bool admit (const std::string &db, std::string &why)
      {
	std::string info (cubconn::adoption::DRIVER_DB_INFO_SIZE, '\0');
	memcpy (&info[0], db.data (), std::min<std::size_t> (db.size (), 31));
	memcpy (&info[32], "dba", 3);
	memcpy (&info[64], "r705pw", 6);
	if (send (m_client, info.data (), info.size (), MSG_NOSIGNAL) != (ssize_t) info.size ())
	  {
	    why = " the driver could not send its db_info";
	    return false;
	  }
	T_MAX_HEAP_NODE job;
	bool queued = false;
	for (int tries = 0; tries < 200 && !queued; tries++)
	  {
	    pthread_mutex_lock (&g_broker_queue_mutex);
	    queued = max_heap_delete (g_broker_queue.data (), &job) >= 0;
	    pthread_mutex_unlock (&g_broker_queue_mutex);
	    if (!queued)
	      {
		usleep (10 * 1000);
	      }
	  }
	if (!queued)
	  {
	    why = " the broker queued no job for the driver";
	    return false;
	  }
	m_actor["dp"]->post ([job] () mutable { brd_dispatch_job (&job); });
	// the session's reply: a length, the CAS info, then the connect reply or an error (indicator, code, message)
	int32_t length = 0;
	if (recv (m_client, &length, 4, MSG_WAITALL) != 4)
	  {
	    m_answer = "closed";
	    return true;
	  }
	std::string reply (4 + ntohl (length), '\0');
	if (recv (m_client, &reply[0], reply.size (), MSG_WAITALL) != (ssize_t) reply.size ())
	  {
	    m_answer = "closed";
	    return true;
	  }
	int32_t indicator = 0;
	memcpy (&indicator, reply.data () + 4, 4);
	if ((int) ntohl (indicator) >= 0)
	  {
	    m_answer = "in";
	  }
	else
	  {
	    // the server's own verdict after the ack carries its reason (admission_check); the broker's is "no server"
	    // (-677) or "cannot hand off"
	    m_answer = reply.find ("standby") != std::string::npos || reply.find ("maintenance") != std::string::npos
		       || reply.find ("active server") != std::string::npos || reply.find ("delayed") != std::string::npos
		       ? "postref" : "nosrv";
	  }
	shut (m_client);
	return true;
      }

      bool take (std::size_t i, std::string &why)
      {
	const model_path::step &step = m_path.steps[i];
	// AdmissionPushPaths names its one-dial-at-a-time Dial DialP
	const std::string action = step.action == "DialP" ? std::string ("Dial") : step.action;
	const std::map<std::string, std::string> &to = step.state;
	if (action == "Park" || action == "ParkNoChan")
	  {
	    return park (why);
	  }
	if (action == "Admit")
	  {
	    const server &d = m_srv[to.at ("cd.c1")];
	    if (d.role == STUB)
	      {
		why = " a session on the stub server is not driven";
		return false;
	      }
	    return admit (d.db, why);
	  }
	if (action == "Retry")
	  {
	    shut (m_client);
	    return true;
	  }

	const std::string s = server_of (i);
	server &v = m_srv[s];
	const std::string sch = "sch." + s, rd = "rd." + s, dl = "dl." + s;
	if (action == "Write")
	  {
	    v.refuses = to.at ("st." + s) == "TRUE";
	    if (v.role == REAL)
	      {
		const bool refuses = v.refuses;
		m_actor[changer (i, s)]->post ([refuses] { set_state (refuses); });
	      }
	    return true;
	  }
	if (action == "LockRead")
	  {
	    const std::string t = leaving (i, s, "push");
	    if (v.role != REAL)
	      {
		v.val[t] = v.refuses;
		return true;
	      }
	    return at (t, "adopt.admission.read", m_actor[t]->post ([] { cubconn::adoption::admission_changed (); }), why);
	  }
	if (action == "Send")
	  {
	    const std::string t = leaving (i, s, "send");
	    if (t.empty ())
	      {
		why = " no changer has read the state to send";
		return false;
	      }
	    if (v.role != REAL)
	      {
		const std::string &ch = m_path.steps[i - 1].state.at ("ch." + s);
		return ch == "none" || ch == "dialed" || stub_admission (v, v.val[t])
		       || (why = " the stub could not send", false);
	      }
	    return at (t, "adopt.admission.sent", sched ().advance (t), why) && (sched ().advance (t, BLOCKS), true);
	  }
	if (action == "Dial")
	  {
	    if (v.role == REAL)
	      {
		expect_thread (g_hello_names, sch);
	      }
	    expect_thread (g_reader_names, rd);
	    const std::string db = v.db;
	    if (!at (dl, "brd.dial.connected", m_actor[dl]->post ([db] { (void) bridge_brd_dial (db.c_str ()); }), why))
	      {
		return false;
	      }
	    if (v.role == STUB && (v.stub_fd = accept (v.stub_listen, NULL, NULL)) < 0)
	      {
		why = " the stub did not take the dial";
		return false;
	      }
	    return true;
	  }
	if (action == "HelloAck")
	  {
	    (void) sched ().advance (dl, BLOCKS);	// the HELLO goes out; the dialer waits for its answer
	    if (v.role == STUB)
	      {
		cubconn::adoption::hello_ack_body ack;
		ack.proto_version = cubconn::adoption::PROTO_VERSION;
		return stub_read (v, cubconn::adoption::msg_op::HELLO, why)
		       && send_frame (v.stub_fd, cubconn::adoption::msg_op::HELLO_ACK, &ack, sizeof (ack));
	      }
	    return at (sch, "adopt.hello.acked", sched ().site_of (sch), why);
	  }
	if (action == "HLockRead")
	  {
	    if (v.role == STUB)
	      {
		v.hv = v.refuses;
		return true;
	      }
	    return at (sch, "adopt.hello.read", sched ().advance (sch), why);
	  }
	if (action == "HSend")
	  {
	    if (v.role == STUB)
	      {
		return stub_admission (v, v.hv) || (why = " the stub could not send", false);
	      }
	    return at (sch, "adopt.hello.sent", sched ().advance (sch), why);
	  }
	if (action == "Deliver")
	  {
	    if (!at (rd, "brd.reader.admission", sched ().site_of (rd), why))
	      {
		return false;
	      }
	    (void) sched ().advance (rd, BLOCKS);	// it stores the copy and reads on
	    return true;
	  }
	if (action == "Publish")
	  {
	    if (v.role == STUB)
	      {
		cubconn::adoption::resync_reply_body reply;
		reply.live_count = 0;
		if (!stub_read (v, cubconn::adoption::msg_op::RESYNC, why)
		    || !send_frame (v.stub_fd, cubconn::adoption::msg_op::RESYNC_REPLY, &reply, sizeof (reply)))
		  {
		    return why.empty () ? (why = " the stub could not answer the RESYNC", false) : false;
		  }
	      }
	    else
	      {
		// the channel thread leaves its HELLO and answers the RESYNC
		std::string site = sched ().site_of (sch, BLOCKS);
		for (int n = 0; n < 4 && site.compare (0, 12, "adopt.hello.") == 0; n++)
		  {
		    site = sched ().advance (sch, BLOCKS);
		  }
	      }
	    if (!at (dl, "brd.dial.published", sched ().site_of (dl), why))
	      {
		return false;
	      }
	    (void) sched ().advance (dl, BLOCKS);
	    return true;
	  }
	if (v.role != REAL)
	  {
	    why = " no stub step for action " + action;
	    return false;
	  }
	if (action == "ChanDie")
	  {
	    bridge_brd_kill (v.db.c_str ());
	    if (sched ().site_of (rd, BLOCKS) == "brd.reader.closed")
	      {
		(void) sched ().advance (rd, BLOCKS);
	      }
	    if (!sched ().site_of (sch, BLOCKS).empty ())
	      {
		(void) sched ().advance (sch, BLOCKS);
	      }
	    return true;
	  }
	if (action == "Stop")
	  {
	    // the server's threads go: its channel thread is let on to its end, the stop runs through its sites
	    v.up = false;
	    std::string site = m_actor["k"]->post ([] { cubconn::adoption::stop (); });
	    for (int n = 0; n < 32 && site != model_path::scheduler::IDLE && !site.empty (); n++)
	      {
		if (!sched ().site_of (sch, std::chrono::milliseconds (50)).empty ())
		  {
		    (void) sched ().advance (sch, std::chrono::milliseconds (50));
		  }
		site = sched ().advance ("k", BLOCKS);
	      }
	    return true;
	  }
	if (action == "Notice")
	  {
	    if (!at (rd, "brd.reader.closed", sched ().site_of (rd), why))
	      {
		return false;
	      }
	    (void) sched ().advance (rd, BLOCKS);
	    return true;
	  }
	if (action == "Start")
	  {
	    v.refuses = to.at ("st." + s) == "TRUE";
	    set_state (v.refuses);
	    v.up = true;
	    return cubconn::adoption::start (database ()) == NO_ERROR || (why = " the adoption manager did not start", false);
	  }
	why = " no driver step for action " + action;
	return false;
      }

      bool compare (const std::map<std::string, std::string> &model, std::string &why)
      {
	for (const std::string &s : m_servers)
	  {
	    std::uint32_t refused = 0;
	    const bool in_table = bridge_brd_channel (m_srv[s].db.c_str (), &refused);
	    const bool mine = (refused & bit (true)) != 0;
	    if (in_table != (model.at ("ch." + s) == "pub"))
	      {
		why = std::string (" the broker's table ") + (in_table ? "holds" : "lacks") + " the channel of " + s
		      + ", ch is " + model.at ("ch." + s) + " in the model";
		return false;
	      }
	    if (in_table && mine != (model.at ("cache." + s) == "TRUE"))
	      {
		why = std::string (" the broker's copy of ") + s + (mine ? " refuses" : " takes") + " its type, cache is "
		      + model.at ("cache." + s) + " in the model";
		return false;
	      }
	  }
	const std::string cl = model.at ("cl.c1");
	const std::string answer = cl == "ackref" || cl == "ackref0" ? "refused" : cl;
	if (cl != "new" && answer != m_answer)
	  {
	    why = " the driver got " + m_answer + ", " + cl + " in the model";
	    return false;
	  }
	return true;
      }

      const model_path::path &m_path;
      std::vector<std::string> m_servers;
      std::string m_real;
      std::map<std::string, server> m_srv;
      std::map<std::string, std::unique_ptr<model_path::actor>> m_actor;
      std::map<std::string, THREAD_ENTRY *> m_entries;
      THREAD_ENTRY *m_k_entry = nullptr;
      bool m_ok = false;
      int m_listen = -1, m_port = 0, m_client = -1, m_job_id = 0;
      std::string m_answer = "new";
  };

  /*
   * HaGate (B3): a session is the client type of its broker, on a server of any HA state. A model session is a
   * driver of the test that the broker of this binary hands over (the shared memory's access mode and replica flag
   * give its client type), served by the adoption manager's session thread ("1", "2": bound at drv.sess.admitted).
   * Its writes are batch requests, its boundary an end-transaction request. The HA state changer is the actor "hb",
   * which runs css_change_ha_server_state as the heartbeat does, parked after its first transit
   * (ha.change.transited) and before the gate's update (ha.change.gating); the unregistering session's transit to
   * standby parks it at ha.unreg.transited. A session whose loop has ended parks at drv.sess.loop_done until Leave.
   */
  class ha_gate_driver
  {
    public:
      explicit ha_gate_driver (const model_path::path &p)
	: m_path (p)
	, m_ns (std::stoi (p.constant ("NS")))
	, m_mutant (unquote (p.constant ("Mutant")))
      {
	load_trace_classes ();
	// KEEP_CONNECTION=AUTO for a path whose session yields and is taken up again
	for (const model_path::step &st : p.steps)
	  {
	    if ((st.action == "Leave" || st.action == "LeaveP") && st.state.at ("kept").find ("TRUE") != std::string::npos)
	      {
		m_auto = true;
	      }
	  }
	for (const char *name :
	     { "hb", "dp"
	     })
	  {
	    m_actor[name].reset (new model_path::actor (name));
	    THREAD_ENTRY **slot = &m_entries[name];
	    m_actor[name]->post ([slot] { *slot = claim_server_entry (); });
	  }
	m_sess.resize (m_ns + 1);
	for (int k = 1; k <= m_ns; k++)
	  {
	    m_sess[k].name = std::to_string (k);
	  }
	m_listen = loopback_listener (m_port);
	const std::map<std::string, std::string> &in = p.steps[0].state;
	// a replica server and a read_only one: what reads them reads the parameter (admission_check's is_replica, the
	// client half's raise at its boot, logtb_enable_update); set after the boot, which would start the HA machinery
	m_replica = p.constant ("IsReplica") == "TRUE";
	m_read_only = p.constant ("ROMode") == "TRUE";
	if (m_replica)
	  {
	    prm_set_integer_value (PRM_ID_HA_MODE, HA_MODE_REPLICA);
	  }
	if (m_read_only)
	  {
	    prm_set_bool_value (PRM_ID_READ_ONLY_MODE, true);
	  }
	// the server's HA state and its gate as the path begins
	bridge_ha_server_state_set (ha_of (in.at ("ha")));
	const bool gate = in.at ("gG") != "0";
	m_actor["hb"]->post ([gate] { gate ? logtb_disable_update (thread_get_thread_entry_info ())
				      : logtb_enable_update (thread_get_thread_entry_info ());
				    });
	m_ok = m_listen >= 0 && cubconn::adoption::start (database ()) == NO_ERROR && dial ();
      }

      ~ha_gate_driver ()
      {
	model_path::scheduler::instance ().uninstall ();
	for (session &v : m_sess)
	  {
	    shut (v.client);
	  }
	shut (m_listen);
	shut (m_channel);
	for (auto &a : m_actor)
	  {
	    a.second.reset ();
	  }
	cubconn::adoption::stop ();
	css_unset_ha_repl_delayed ();
	bridge_ha_server_state_set (HA_SERVER_STATE_ACTIVE);
	prm_set_integer_value (PRM_ID_HA_MODE, HA_MODE_OFF);
	prm_set_bool_value (PRM_ID_READ_ONLY_MODE, false);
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
	const bool states = m_path.expect.compare (0, 6, "reject") != 0 || m_path.expect.find (" dropped") == std::string::npos;
	for (i = 1; i < m_path.steps.size (); i++)
	  {
	    if (getenv ("MODEL_PATH_TRACE") != NULL)
	      {
		std::cerr << "step " << m_path.steps[i].n << " " << m_path.steps[i].action << " " << session_of (i)
			  << std::endl;
	      }
	    if (!take (i, why) || (states && !compare (m_path.steps[i].state, why)))
	      {
		return i;
	      }
	  }
	return i;
      }

      bool invariants_hold (std::string &)
      {
	return true;
      }

    private:
      // a HaGateTrace path: the class of each Write event of its run (HaGateTraceData.tla beside the path files), by
      // the event's number, which is the step's i
      void load_trace_classes ()
      {
	if (m_path.cfg.compare (0, 11, "HaGateTrace") != 0)
	  {
	    return;
	  }
	std::string run;
	const std::size_t rj = m_path.expect.find ("reject ");
	if (rj != std::string::npos)
	  {
	    run = m_path.expect.substr (rj + 7, m_path.expect.find (' ', rj + 7) - (rj + 7));
	  }
	else
	  {
	    run = m_path.cfg.substr (m_path.cfg.find ("witness-trace-") + 14);
	    run[0] = (char) toupper (run[0]);
	  }
	const std::string dir = g_path_file.substr (0, g_path_file.rfind ('/') + 1);
	std::ifstream data (dir + "HaGateTraceData.tla");
	std::string line;
	bool in_run = false;
	int n = 0;
	while (std::getline (data, line))
	  {
	    if (line.compare (0, run.size () + 4, run + " == ") == 0)
	      {
		in_run = true;
		continue;
	      }
	    if (!in_run)
	      {
		continue;
	      }
	    if (line.find (">>") == 0)
	      {
		break;
	      }
	    if (line.find ("[a |->") != std::string::npos)
	      {
		n++;
		const std::size_t c = line.find ("c |-> \"");
		if (c != std::string::npos)
		  {
		    m_trace_class[n] = line.substr (c + 7, line.find ('"', c + 7) - (c + 7));
		  }
	      }
	  }
      }

      static std::string unquote (const std::string &text)
      {
	return text.size () >= 2 && text.front () == '"' && text.back () == '"' ? text.substr (1, text.size () - 2) : text;
      }

      struct session
      {
	std::string name;
	int client = -1, port = 0;
	std::string answer;		// the last connection's: "session", "retry", "dbms", "closed"
	std::string blob;		// the session the connect reply gave the driver: server key | session id | secret
      };
      static constexpr std::chrono::milliseconds BLOCKS { 300 };

      model_path::scheduler &sched ()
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

      static HA_SERVER_STATE ha_of (const std::string &h)
      {
	return h == "idle" ? HA_SERVER_STATE_IDLE : h == "active" ? HA_SERVER_STATE_ACTIVE
	       : h == "tbs" ? HA_SERVER_STATE_TO_BE_STANDBY : h == "standby" ? HA_SERVER_STATE_STANDBY
	       : h == "tba" ? HA_SERVER_STATE_TO_BE_ACTIVE : HA_SERVER_STATE_MAINTENANCE;
      }

      // the k-th value of a session vector (ph=tran:off)
      static std::string at (const std::map<std::string, std::string> &state, const std::string &name, int k)
      {
	const std::vector<std::string> v = model_path::split (state.at (name), ':');
	return k >= 1 && k <= (int) v.size () ? v[k - 1] : std::string ();
      }

      // the session a step is of: its key, else the one whose variables it changed
      int session_of (std::size_t i) const
      {
	const model_path::step &step = m_path.steps[i];
	// a session number (a trace's step carries its run's label 0 as its actor)
	auto session_number = [this] (const std::string &k)
	{
	  return !k.empty () && std::isdigit ((unsigned char) k[0]) && std::stoi (k) >= 1
		 && std::stoi (k) <= m_ns ? std::stoi (k) : 0;
	};
	for (const std::string &k : step.keys)
	  {
	    if (session_number (k) != 0)
	      {
		return session_number (k);
	      }
	  }
	if (session_number (step.actor) != 0)
	  {
	    return session_number (step.actor);
	  }
	const std::map<std::string, std::string> &from = m_path.steps[i - 1].state;
	for (const char *name :
	     { "ph", "upd", "roc", "base", "cnt", "rst", "inM", "kept"
	     })
	  {
	    for (int k = 1; k <= m_ns; k++)
	      {
		if (at (from, name, k) != at (step.state, name, k))
		  {
		    return k;
		  }
	      }
	  }
	// a write the entry point refused changes nothing: the session in a transaction (Write needs one), when only one is
	const std::string act = step.action.back () == 'P' ? step.action.substr (0, step.action.size () - 1) : step.action;
	if (act == "Write" || act == "MBegin" || act == "MEnd")
	  {
	    // ... and of two, the one whose entry point refuses (its counter is up)
	    int found = 0, gated = 0;
	    for (int k = 1; k <= m_ns; k++)
	      {
		if (at (from, "ph", k) == "tran")
		  {
		    found = found == 0 ? k : -1;
		    if (at (from, "cnt", k) != "0" && gated == 0)
		      {
			gated = k;
		      }
		  }
	      }
	    return found > 0 ? found : gated;
	  }
	return 0;
      }

      bool at_site (const std::string &name, const char *site, const std::string &got, std::string &why)
      {
	if (got != site)
	  {
	    why = " " + name + " is at '" + got + "', not at " + site;
	    return false;
	  }
	return true;
      }

      // reads one reply frame of the driver's connection: the CAS info and the body
      bool reply (session &v, std::string &body)
      {
	int32_t length = 0;
	if (recv (v.client, &length, 4, MSG_WAITALL) != 4)
	  {
	    return false;
	  }
	body.assign (4 + ntohl (length), '\0');
	return recv (v.client, &body[0], body.size (), MSG_WAITALL) == (ssize_t) body.size ();
      }

      static int be (const std::string &body, std::size_t at)
      {
	uint32_t n = 0;
	memcpy (&n, body.data () + at, 4);
	return (int) ntohl (n);
      }

      // the test is the broker of B3: a channel to the server's adoption socket, with its HELLO and RESYNC
      bool dial ()
      {
	const char *tmp = envvar_get ("TMP");
	const std::string path = std::string (tmp != nullptr
					      && tmp[0] != '\0' ? tmp : "/tmp") + "/" + envvar_prefix () + "_adopt_"
				 + database ();
	struct sockaddr_un addr;
	memset (&addr, 0, sizeof (addr));
	addr.sun_family = AF_UNIX;
	strncpy (addr.sun_path, path.c_str (), sizeof (addr.sun_path) - 1);
	m_channel = socket (AF_UNIX, SOCK_STREAM, 0);
	if (m_channel < 0 || ::connect (m_channel, (struct sockaddr *) &addr, sizeof (addr)) != 0)
	  {
	    return false;
	  }
	struct timeval limit = { 10, 0 };
	(void) setsockopt (m_channel, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof (limit));
	cubconn::adoption::hello_body hello;
	memset (&hello, 0, sizeof (hello));
	hello.proto_version = cubconn::adoption::PROTO_VERSION;
	strncpy (hello.broker_name, "r705b3", sizeof (hello.broker_name) - 1);
	std::string body;
	return send_frame (m_channel, cubconn::adoption::msg_op::HELLO, &hello, sizeof (hello))
	       && channel_reply (cubconn::adoption::msg_op::HELLO_ACK, body)
	       && send_frame (m_channel, cubconn::adoption::msg_op::RESYNC, nullptr, 0)
	       && channel_reply (cubconn::adoption::msg_op::RESYNC_REPLY, body);
      }

      // the channel's next reply of op (or a HANDOFF_REJECT); what the server pushes in between is read and left
      bool channel_reply (cubconn::adoption::msg_op op, std::string &body, cubconn::adoption::msg_op *got = nullptr)
      {
	for (int n = 0; n < 64; n++)
	  {
	    cubconn::adoption::msg_header h;
	    if (recv (m_channel, &h, sizeof (h), MSG_WAITALL) != (ssize_t) sizeof (h))
	      {
		return false;
	      }
	    body.assign (h.length, '\0');
	    if (h.length > 0 && recv (m_channel, &body[0], h.length, MSG_WAITALL) != (ssize_t) h.length)
	      {
		return false;
	      }
	    const cubconn::adoption::msg_op o = (cubconn::adoption::msg_op) h.op;
	    if (o == op || o == cubconn::adoption::msg_op::HANDOFF_REJECT)
	      {
		if (got != nullptr)
		  {
		    *got = o;
		  }
		return true;
	      }
	  }
	return false;
      }

      // a driver of the client type the model gives the session connects; the broker (the test) hands it over with
      // its ACCESS_MODE and REPLICA_ONLY, as brd_dispatch_job does
      bool connect (int k, const std::string &type, bool resume, std::string &why)
      {
	session &v = m_sess[k];
	int server_end = -1;
	shut (v.client);
	if (!connect_tool (m_listen, m_port, v.client, server_end))
	  {
	    why = " the driver could not connect";
	    return false;
	  }
	struct sockaddr_in local;
	socklen_t len = sizeof (local);
	(void) getsockname (v.client, (struct sockaddr *) &local, &len);
	v.port = ntohs (local.sin_port);
	struct timeval limit = { 10, 0 };
	(void) setsockopt (v.client, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof (limit));

	cubconn::adoption::handoff_body body;
	memset (&body, 0, sizeof (body));
	body.client_ip = htonl (INADDR_LOOPBACK);
	body.client_port = (std::uint16_t) v.port;
	body.access_mode = (std::uint8_t) (type == "RO" ? READ_ONLY_ACCESS_MODE : type == "SO" ? SLAVE_ONLY_ACCESS_MODE
					   : READ_WRITE_ACCESS_MODE);
	body.replica_only = type == "RWR" ? 1 : 0;
	body.broker_info[BROKER_INFO_DBMS_TYPE] = CAS_DBMS_CUBRID;
	body.broker_info[BROKER_INFO_KEEP_CONNECTION] = CAS_KEEP_CONNECTION_ON;
	body.broker_info[BROKER_INFO_STATEMENT_POOLING] = CAS_STATEMENT_POOLING_ON;
	memcpy (body.driver_header, "CUBRK", 5);
	body.driver_header[5] = 1;	// CAS_CLIENT_CCI
	body.driver_header[6] = (char) (0x40 | 13);	// CAS_PROTO_INDICATOR | the protocol
	body.driver_header[7] = (char) (0x80 | 0x40);	// BROKER_RENEWED_ERROR_CODE | BROKER_SUPPORT_HOLDABLE_RESULT
	memcpy (body.db_info, database (), strlen (database ()));
	memcpy (body.db_info + 32, "dba", 3);
	memcpy (body.db_info + 64, "r705pw", 6);
	body.keep_con_auto = m_auto ? 1 : 0;
	if (resume && v.blob.size () == DRIVER_SESSION_SIZE)
	  {
	    // the driver presents the session it was given (SRV_CON_DBSESS_ID after the URL)
	    memcpy (body.db_info + 32 * 3 + SRV_CON_URL_SIZE, v.blob.data (), DRIVER_SESSION_SIZE);
	  }
	// the defaults of a broker's conf (config_snapshot)
	body.config.seq = (std::uint64_t) ++m_job_id;
	body.token = (std::uint32_t) m_job_id;	// the token a broker draws: none of this test broker's sessions has it
	body.config.session_timeout = 300;
	body.config.max_string_length = -1;
	body.config.max_prepared_stmt_count = 2000;
	body.config.trigger_action_flag = 1;
	body.config.statement_pooling = 1;

	expect_thread (g_b3_names, v.name);
	cubconn::adoption::msg_header header;
	header.magic = cubconn::adoption::PROTO_MAGIC;
	header.op = (std::uint32_t) cubconn::adoption::msg_op::HANDOFF;
	header.length = sizeof (body);
	struct iovec iov[2] = { { &header, sizeof (header) }, { &body, sizeof (body) } };
	char control[CMSG_SPACE (sizeof (int))];
	memset (control, 0, sizeof (control));
	struct msghdr msg;
	memset (&msg, 0, sizeof (msg));
	msg.msg_iov = iov;
	msg.msg_iovlen = 2;
	msg.msg_control = control;
	msg.msg_controllen = sizeof (control);
	struct cmsghdr *cmsg = CMSG_FIRSTHDR (&msg);
	cmsg->cmsg_level = SOL_SOCKET;
	cmsg->cmsg_type = SCM_RIGHTS;
	cmsg->cmsg_len = CMSG_LEN (sizeof (int));
	memcpy (CMSG_DATA (cmsg), &server_end, sizeof (int));
	const bool sent = sendmsg (m_channel, &msg, MSG_NOSIGNAL) == (ssize_t) (sizeof (header) + sizeof (body));
	close (server_end);
	std::string reply;
	cubconn::adoption::msg_op got;
	if (!sent || !channel_reply (cubconn::adoption::msg_op::HANDOFF_ACK, reply, &got)
	    || got != cubconn::adoption::msg_op::HANDOFF_ACK)
	  {
	    why = " the server did not take the handoff";
	    return false;
	  }
	return true;
      }

      // the answer a connection's driver read: a refusal, or nothing yet (the session is up or on its way)
      std::string refusal (session &v)
      {
	struct pollfd pfd = { v.client, POLLIN, 0 };
	if (poll (&pfd, 1, 500) <= 0)
	  {
	    return "";
	  }
	std::string body;
	if (!reply (v, body))
	  {
	    return "closed";
	  }
	if (body.size () >= 12 && be (body, 4) < 0)
	  {
	    return be (body, 4) == CAS_ERROR_INDICATOR && be (body, 8) == CAS_ER_FREE_SERVER ? "retry" : "dbms";
	  }
	return "session";
      }

      // one request of a session: a batch of one statement, or the end of its transaction; true when it was refused
      bool request (session &v, const std::string &req, bool &refused, std::string &why)
      {
	std::string frame (8, '\0');
	const uint32_t n = htonl ((uint32_t) req.size ());
	memcpy (&frame[0], &n, 4);
	frame += req;
	if (send (v.client, frame.data (), frame.size (), MSG_NOSIGNAL) != (ssize_t) frame.size ())
	  {
	    why = " the request could not be sent";
	    return false;
	  }
	std::string body;
	if (!reply (v, body))
	  {
	    why = " no reply to the request";
	    return false;
	  }
	const std::string no_mod = std::string ("\xff\xff\xfd\xbb", 4);	// ER_DB_NO_MODIFICATIONS, -581
	refused = body.find (no_mod) != std::string::npos || (body.size () >= 8 && be (body, 4) < 0);
	if (getenv ("MODEL_PATH_TRACE") != NULL)
	  {
	    std::string shown;
	    for (unsigned char c : body)
	      {
		char hex[4];
		snprintf (hex, sizeof (hex), "%02x", c);
		shown += hex;
	      }
	    std::cerr << "  reply " << (refused ? "refused " : "") << shown.substr (0, 120) << std::endl;
	  }
	return true;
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

      static std::string arg_int (int v)
      {
	std::string out;
	const uint32_t four = htonl (4), n = htonl ((uint32_t) v);
	out.append ((const char *) &four, 4);
	out.append ((const char *) &n, 4);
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

      std::string batch (const std::string &sql)
      {
	return std::string (1, (char) CAS_FC_EXECUTE_BATCH) + arg_char (0) + arg_int (0) + arg_str (sql);
      }

      // the write of kind k: dml (an INSERT), ddl (a CREATE), wire (a savepoint), srv (a serial's next value)
      std::string write_sql (const std::string &kind)
      {
	if (kind == "dml")
	  {
	    return "INSERT INTO b3t VALUES (1)";
	  }
	if (kind == "ddl")
	  {
	    return "CREATE TABLE b3d" + std::to_string (++m_ddl) + " (a INT)";
	  }
	if (kind == "wire")
	  {
	    return "SAVEPOINT b3sp";
	  }
	return "SELECT b3s.NEXT_VALUE";
      }

      // a write's outcome in the model (WOut): refused at the entry point, refused by the server, applied
      std::string outcome_of (const std::string &kind, const std::string &mutant,
			      const std::map<std::string, std::string> &from,
			      int k) const
      {
	const bool client_gate = mutant == "shared_global" ? from.at ("gG") != "0"
				 : mutant == "d8_tdes" ? (at (from, "base", k) != "0" || at (from, "inM", k) != "0")
				 : at (from, "cnt", k) != "0";
	const bool cl_checked = kind == "dml" || kind == "ddl";
	const bool srv_checked = kind == "dml" || kind == "srv" || mutant != "no_boundary_gate";
	if (cl_checked && client_gate)
	  {
	    return "cl";
	  }
	return srv_checked && at (from, "base", k) != "0" ? "sv" : "ok";
      }

      // the kind of the step's write: one whose outcome in the path's model gives the step's change (the path does not
      // record it); of several, one whose outcome in the model without the mutant differs, so the code tells them apart
      std::string kind_of (std::size_t i, int k) const
      {
	const std::map<std::string, std::string> &from = m_path.steps[i - 1].state, &to = m_path.steps[i].state;
	const bool upd_from = at (from, "upd", k) == "TRUE", upd_to = at (to, "upd", k) == "TRUE";
	const bool roc_from = at (from, "roc", k) == "TRUE", roc_to = at (to, "roc", k) == "TRUE";
	auto fits = [&] (const std::string &out)
	{
	  if (out == "ok")
	    {
	      return upd_to && roc_to == roc_from;
	    }
	  if (out == "sv")
	    {
	      return !upd_to && roc_to == (m_mutant == "no_roc" ? roc_from : true);
	    }
	  return upd_to == upd_from && roc_to == roc_from;
	};
	// a trace's write: the kinds of its recorded class (KindsOf)
	std::vector<std::string> kinds = { "dml", "wire", "srv", "ddl" };
	const auto cls = m_trace_class.find (std::atoi (to.count ("i") != 0 ? to.at ("i").c_str () : "0"));
	if (cls != m_trace_class.end ())
	  {
	    kinds = cls->second == "cl" ? std::vector<std::string> { "dml", "ddl" }
		    :
		    cls->second == "bnd" ? std::vector<std::string> { "ddl", "wire" }
		    :
		    cls->second == "exe" ? std::vector<std::string> { "dml" } :
		    std::vector<std::string> { "srv" };
	  }
	std::string first;
	for (const std::string &kind : kinds)
	  {
	    const std::string out = outcome_of (kind, m_mutant, from, k);
	    if (!fits (out))
	      {
		continue;
	      }
	    // the same outcome with another effect counts as different: a server refusal sets roc but under no_roc
	    if (m_mutant != "none" && (outcome_of (kind, "none", from, k) != out || (out == "sv" && m_mutant == "no_roc")))
	      {
		return kind;
	      }
	    if (first.empty ())
	      {
		first = kind;
	      }
	  }
	return first.empty () ? "dml" : first;
      }

      bool take (std::size_t i, std::string &why)
      {
	const model_path::step &step = m_path.steps[i];
	// HaGatePaths names its steps that keep the out-of-transaction flag RegisterP, End2P, LeaveP
	const std::string action = step.action.back () == 'P' && step.action != "MBegin"
				   ? step.action.substr (0, step.action.size () - 1) : step.action;
	const std::map<std::string, std::string> &from = m_path.steps[i - 1].state, &to = step.state;

	if (action == "Demote1")
	  {
	    return at_site ("hb", "ha.change.transited",
			    m_actor["hb"]->post ([] { (void) css_change_ha_server_state (thread_get_thread_entry_info (), HA_SERVER_STATE_STANDBY, false, 0, true); }),
			    why);
	  }
	if (action == "Promote1")
	  {
	    return at_site ("hb", "ha.change.transited",
			    m_actor["hb"]->post ([] { (void) css_change_ha_server_state (thread_get_thread_entry_info (), HA_SERVER_STATE_ACTIVE, false, 0, true); }),
			    why);
	  }
	if (action == "Maint")
	  {
	    return at_site ("hb", "ha.change.gating",
			    m_actor["hb"]->post ([] { (void) css_change_ha_server_state (thread_get_thread_entry_info (), HA_SERVER_STATE_MAINTENANCE, false, 0, true); }),
			    why);
	  }
	if (action == "Demote2")
	  {
	    // standby when no normal client is registered: parked before the gate's update; else the call ends
	    const std::string site = sched ().advance ("hb", BLOCKS);
	    return to.at ("ha") == "standby" ? at_site ("hb", "ha.change.gating", site, why) : true;
	  }
	if (action == "Promote2")
	  {
	    return at_site ("hb", "ha.change.gating", sched ().advance ("hb"), why);
	  }
	if (action == "GateDis" || action == "GateEn")
	  {
	    if (sched ().site_of ("hb", std::chrono::milliseconds (50)) == "ha.change.gating")
	      {
		(void) sched ().advance ("hb", BLOCKS);
		return true;
	      }
	    for (int k = 1; k <= m_ns; k++)
	      {
		if (sched ().site_of (m_sess[k].name, std::chrono::milliseconds (50)) == "ha.unreg.transited")
		  {
		    (void) sched ().advance (m_sess[k].name, BLOCKS);
		    return true;
		  }
	      }
	    why = " no thread is before the gate's update";
	    return false;
	  }

	const int k = session_of (i);
	if (k < 1 || k > m_ns)
	  {
	    why = " the step is of no session";
	    return false;
	  }
	session &v = m_sess[k];
	if (action == "Connect")
	  {
	    // one thread per name: the session's last thread, still parked (at ha.unreg.transited until the gate's
	    // update lets it go), keeps the name, which the new connection's thread would bind as well
	    const std::string last = sched ().site_of (v.name, std::chrono::milliseconds (50));
	    if (!last.empty ())
	      {
		why = " the session's last thread is still at '" + last + "': its next connection would share its name";
		return false;
	      }
	    // the replication delay the session's admission reads (at the handoff, before the model's Admit): a refusal
	    // on a standby that no other row explains
	    const std::string ty = at (to, "ty", k);
	    bool d = false;
	    if (i + 1 < m_path.steps.size () && m_path.steps[i + 1].action == "Admit")
	      {
		const std::map<std::string, std::string> &next = m_path.steps[i + 1].state;
		const std::string h = next.at ("ha");
		const bool other = (ty == "RWR" && !m_replica) || h == "maint" || (h == "tbs" && ty != "SO")
				   || (h == "standby" && ty == "RW") || (h == "active" && ty == "SO");
		d = h == "standby" && at (next, "ph", k) == "off" && !other;
	      }
	    d ? css_set_ha_repl_delayed () : css_unset_ha_repl_delayed ();
	    return connect (k, ty, at (from, "kept", k) == "TRUE", why);
	  }
	if (action == "Admit")
	  {
	    if (at (to, "ph", k) == "off")
	      {
		// a refused session's thread never reaches the site that names it: its name leaves the queue
		{
		  std::lock_guard<std::mutex> lock (g_names_mutex);
		  auto it = std::find (g_b3_names.begin (), g_b3_names.end (), v.name);
		  if (it != g_b3_names.end ())
		    {
		      g_b3_names.erase (it);
		    }
		}
		v.answer = refusal (v);
		return v.answer == "retry" || (why = " the admission's refusal reached the driver as " + v.answer, false);
	      }
	    return at_site (v.name, "drv.sess.admitted", sched ().site_of (v.name), why);
	  }
	if (action == "Register")
	  {
	    (void) sched ().advance (v.name, BLOCKS);
	    std::string body;
	    if (!reply (v, body))
	      {
		v.answer = "closed";
	      }
	    else
	      {
		v.answer = body.size () >= 12 && be (body, 4) < 0
			   ? (be (body, 4) == CAS_ERROR_INDICATOR && be (body, 8) == CAS_ER_FREE_SERVER ? "retry" : "dbms")
			   : "session";
		// the connect reply: CAS info, token, broker info, slot, then the session for the driver
		const std::size_t at_blob = CAS_INFO_SIZE + CAS_PID_SIZE + cubconn::adoption::DRIVER_BROKER_INFO_SIZE + CAS_PID_SIZE;
		if (v.answer == "session" && body.size () >= at_blob + DRIVER_SESSION_SIZE)
		  {
		    v.blob = body.substr (at_blob, DRIVER_SESSION_SIZE);
		  }
	      }
	    const std::string want = at (to, "ph", k) == "idle" ? "session" : at (to, "ref", k);
	    return v.answer == want || (why = " the registration ended as " + v.answer + ", " + want + " in the model", false);
	  }
	if (action == "Begin")
	  {
	    // a mark, the session's next request does it: on a connection that is still open
	    if (sched ().site_of (v.name, std::chrono::milliseconds (50)) == "drv.sess.loop_done")
	      {
		why = " the connection is closed: no transaction begins on it";
		return false;
	      }
	    return true;
	  }
	if (action == "MBegin" || action == "End1")
	  {
	    return true;	// a mark: the session's next request does it
	  }
	if (action == "MEnd")
	  {
	    bool refused = false;
	    return request (v, batch ("CALL find_user ('dba') ON CLASS db_user"), refused, why);
	  }
	if (action == "Write")
	  {
	    bool refused = false;
	    const std::string sql = write_sql (kind_of (i, k));
	    if (getenv ("MODEL_PATH_TRACE") != NULL)
	      {
		std::cerr << "  write: " << sql << std::endl;
	      }
	    return request (v, batch (sql), refused, why);
	  }
	if (action == "End2")
	  {
	    // the replication delay the reset table reads: what only the delay explains on a standby
	    // the replication delay the reset table read: on a standby the row of a type other than RW, without its
	    // reset_on_commit, is the delay; a reset, or a reset the mutant missed (missed turns TRUE), says it was set
	    const bool r = at (to, "rst", k) == "TRUE";
	    const std::string ty = at (from, "ty", k);
	    // missed stands for the delay only where the model reads no table at all (no_reset): under no_roc a reset
	    // it missed is the one reset_on_commit would have given
	    const bool missed = m_mutant == "no_reset" && from.at ("missed") == "FALSE" && to.at ("missed") == "TRUE";
	    const bool d = from.at ("ha") == "standby" && ty != "RW" && ! (ty != "SO" && at (from, "roc", k) == "TRUE")
			   && (r || missed);
	    d ? css_set_ha_repl_delayed () : css_unset_ha_repl_delayed ();
	    bool refused = false;
	    if (!request (v, std::string (1, (char) CAS_FC_END_TRAN) + arg_char (CCI_TRAN_COMMIT), refused, why))
	      {
		return false;
	      }
	    // under reset_no_close the model's RESET leaves the request loop running
	    const bool closes = r && m_mutant != "reset_no_close";
	    const std::string site = sched ().site_of (v.name, closes ? std::chrono::milliseconds (5000) : BLOCKS);
	    if (closes)
	      {
		// the reset ends the session's request loop: it waits there for Leave
		return at_site (v.name, "drv.sess.loop_done", site, why);
	      }
	    if (site == "drv.sess.loop_done")
	      {
		why = " the boundary closed the connection, the model's does not";
		return false;
	      }
	    return true;
	  }
	if (action == "Leave")
	  {
	    if (at (to, "kept", k) == "TRUE")
	      {
		// a handoff to the full server is refused: an idle AUTO session yields and keeps its context for its
		// driver's next connection, its loop ends, and the driver's connection goes (a session just logged in
		// is idle once it waits for its first request)
		bool yielded = false;
		for (int tries = 0; tries < 50 && ! (yielded = cubconn::adoption::bridge_adoption_yield_idle (0)); tries++)
		  {
		    usleep (20 * 1000);
		  }
		if (!yielded)
		  {
		    why = " no idle session yielded";
		    return false;
		  }
		if (!at_site (v.name, "drv.sess.loop_done", sched ().site_of (v.name), why))
		  {
		    return false;
		  }
		(void) sched ().advance (v.name, BLOCKS);
		shut (v.client);
		return true;
	      }
	    if (at (from, "ph", k) != "end")
	      {
		shut (v.client);	// the driver closes its connection: the loop ends
		if (!at_site (v.name, "drv.sess.loop_done", sched ().site_of (v.name), why))
		  {
		    return false;
		  }
	      }
	    // the last normal client of a to-be-standby server takes it to standby, before the gate's update: the session's
	    // end runs to that site (a wait for a site it reaches, not a blocked one: under -j 8 and the memory check its
	    // rollback and unregistration take longer than BLOCKS)
	    const bool to_standby = to.at ("ha") == "standby" && from.at ("ha") == "tbs";
	    const std::string site = sched ().advance (v.name, to_standby ? std::chrono::milliseconds (10000) : BLOCKS);
	    if (to_standby)
	      {
		return at_site (v.name, "ha.unreg.transited", site, why);
	      }
	    shut (v.client);
	    return true;
	  }
	why = " no driver step for action " + action;
	return false;
      }

      bool compare (const std::map<std::string, std::string> &model, std::string &why)
      {
	const char *ha = css_ha_server_state () == HA_SERVER_STATE_IDLE ? "idle"
			 : css_ha_server_state () == HA_SERVER_STATE_ACTIVE ? "active"
			 : css_ha_server_state () == HA_SERVER_STATE_TO_BE_STANDBY ? "tbs"
			 : css_ha_server_state () == HA_SERVER_STATE_STANDBY ? "standby"
			 : css_ha_server_state () == HA_SERVER_STATE_TO_BE_ACTIVE ? "tba" : "maint";
	if (model.at ("ha") != ha)
	  {
	    why = std::string (" the HA state is ") + ha + ", " + model.at ("ha") + " in the model";
	    return false;
	  }
	if ((db_Disable_modifications != 0) != (model.at ("gG") != "0"))
	  {
	    why = " the server's gate is " + std::to_string (db_Disable_modifications) + ", " + model.at ("gG") + " in the model";
	    return false;
	  }
	for (int k = 1; k <= m_ns; k++)
	  {
	    const std::string ph = at (model, "ph", k);
	    int tran = NULL_TRAN_INDEX;
	    // c2: the model ends the transaction at End1, the code at the end-transaction request of End2
	    if (ph != "idle" && ph != "tran")
	      {
		continue;
	      }
	    if (!cubconn::adoption::bridge_adoption_session_tran (m_sess[k].port, &tran) || tran == NULL_TRAN_INDEX)
	      {
		why = " session " + m_sess[k].name + " has no transaction, ph is " + ph + " in the model";
		return false;
	      }
	    LOG_TDES *tdes = LOG_FIND_TDES (tran);
	    // the session thread's own connection entry (a folded session's is in no active list)
	    CSS_CONN_ENTRY *conn = NULL;
	    cubthread::get_manager ()->map_entries ([tran, &conn] (cubthread::entry &e, bool &stop)
	    {
	      if (e.tran_index == tran && e.conn_entry != NULL)
		{
		  conn = e.conn_entry;
		  stop = true;
		}
	    });
	    const bool upd = tdes != NULL && !LSA_ISNULL (&tdes->tail_lsa);
	    const bool base = tdes != NULL && tdes->disable_modifications > 0;
	    const bool roc = conn != NULL && conn->reset_on_commit;
	    if (getenv ("MODEL_PATH_TRACE") != NULL)
	      {
		std::cerr << "  session " << k << " tran " << tran << " conn " << (conn != NULL) << " upd " << upd << " base " << base
			  << " roc " << roc << std::endl;
	      }
	    if (upd != (at (model, "upd", k) == "TRUE") || base != (at (model, "base", k) != "0")
		|| roc != (at (model, "roc", k) == "TRUE"))
	      {
		why = " session " + m_sess[k].name + ": upd " + (upd ? "TRUE" : "FALSE") + " base " + (base ? "1" : "0") + " roc "
		      + (roc ? "TRUE" : "FALSE") + ", the model's " + at (model, "upd", k) + " " + at (model, "base", k) + " "
		      + at (model, "roc", k);
		return false;
	      }
	  }
	return true;
      }

      const model_path::path &m_path;
      const int m_ns;
      const std::string m_mutant;
      std::vector<session> m_sess;
      std::map<std::string, std::unique_ptr<model_path::actor>> m_actor;
      std::map<std::string, THREAD_ENTRY *> m_entries;
      bool m_ok = false;
      int m_listen = -1, m_port = 0, m_job_id = 0, m_ddl = 0, m_channel = -1;
      bool m_replica = false, m_read_only = false, m_auto = false;
      std::map<int, std::string> m_trace_class;
  };
}

/*
 * Handoff (docs/tla/CBRD-27430-B1a): the broker hands a driver connection to the server that runs its session. The
 * broker is broker_direct.cpp of this binary (start_broker, before the boot), the server this process's adoption
 * manager. Actors: the broker's dispatch ("dp", brd_dispatch_job of a job whose db_info the test queued as the peek
 * thread does), its canceller ("cn", brd_cancel), the stop ("k", adoption::stop); threads the code starts are named
 * at their first site: a channel's reader "r<c>", its server channel thread "c<c>", a job's session thread "s<j>".
 * Compared after every step: the broker's slots, its token table (a model token by its session, a channel by its
 * generation), its published channel, the server's registry, and the number of acked handoffs.
 */
class handoff_driver
{
  public:
    explicit handoff_driver (const model_path::path &p)
      : m_path (p)
      , m_jobs (std::atoi (p.constant ("J").c_str ()))
    {
      for (const char *name :
	   { "dp", "cn", "k"
	   })
	{
	  m_actor[name].reset (new model_path::actor (name));
	  THREAD_ENTRY **slot = &m_entries[name];
	  m_actor[name]->post ([slot] { *slot = claim_server_entry (); });
	}
      m_listen = loopback_listener (m_port);
      m_job.resize (m_jobs + 1);
      // a reply the server does not send ends the wait at once; a stop with a session left exits at once
      prm_set_integer_value (PRM_ID_TCP_CONNECTION_TIMEOUT, 1);
      prm_set_integer_value (PRM_ID_SHUTDOWN_WAIT_TIME_IN_SECS, 1);
      sched ().set_choice ([this] (const std::string &choice, const void *, bool computed)
      {
	return choice == "brd.seat.gave_up" ? m_slot_full : choice == "adopt.clients_exceeded" ? m_exceeded : computed;
      });
      expect_thread (g_accept_names, "acc");
      m_ok = m_listen >= 0 && g_broker && cubconn::adoption::start (database ()) == NO_ERROR
	     && next_site ("acc") == "adopt.accept.wait";
    }

    ~handoff_driver ()
    {
      // a stop that reached its exit ends the process as the code does, with the test's verdict as its status
      if (sched ().site_of ("k", std::chrono::milliseconds (10)) == "adopt.stop.exit")
	{
	  std::cout << std::flush;
	  std::cerr << std::flush;
	  std::_Exit (::testing::Test::HasFailure () ? 1 : 0);
	}
      sched ().set_choice (nullptr);
      sched ().uninstall ();
      for (job &j : m_job)
	{
	  shut (j.client);
	}
      shut (m_listen);
      for (auto &a : m_actor)
	{
	  a.second.reset ();
	}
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
	      std::cerr << "step " << m_path.steps[i].n << " " << m_path.steps[i].action << " " << param (i) << std::endl;
	    }
	  if (!take (i, why) || !compare (m_path.steps[i].state, why))
	    {
	      break;
	    }
	}
      return i;
    }

    bool invariants_hold (std::string &which)
    {
      (void) which;
      return true;		// the model's invariants are ghosts (uaf, badFd, wrongCancel, overCap) the code does not hold
    }

  private:
    struct job
    {
      int client = -1;		// the driver's end
      int port = 0;
      std::uint32_t token = 0;	// the session's token once registered
      std::string finisher;		// the thread that ends its session: "s<j>", or "c<c>" for a handoff undone
    };

    static model_path::scheduler &sched ()
    {
      return model_path::scheduler::instance ();
    }

    static constexpr std::chrono::milliseconds BLOCKS { 300 };

    static void shut (int &fd)
    {
      if (fd >= 0)
	{
	  close (fd);
	  fd = -1;
	}
    }

    // the elements of a function's value (v1:v2:...), split where ':' is outside a record
    static std::vector<std::string> elements (const std::string &value)
    {
      std::vector<std::string> out (1);
      int depth = 0;
      bool quoted = false;
      for (char ch : value)
	{
	  if (ch == '\'' )
	    {
	      quoted = !quoted;
	    }
	  else if (!quoted && (ch == '{' || ch == '['))
	    {
	      depth++;
	    }
	  else if (!quoted && (ch == '}' || ch == ']'))
	    {
	      depth--;
	    }
	  else if (!quoted && depth == 0 && ch == ':')
	    {
	      out.emplace_back ();
	      continue;
	    }
	  out.back () += ch;
	}
      return out;
    }

    // a field of a record printed as {'name': value, ...}
    static std::string field (const std::string &record, const std::string &name)
    {
      const std::string key = "'" + name + "': ";
      std::size_t at = record.find (key);
      if (at == std::string::npos)
	{
	  return "";
	}
      at += key.size ();
      std::size_t end = at;
      int depth = 0;
      while (end < record.size () && ! (depth == 0 && (record[end] == ',' || record[end] == '}')))
	{
	  depth += record[end] == '{' || record[end] == '[' ? 1 : record[end] == '}' || record[end] == ']' ? -1 : 0;
	  end++;
	}
      std::string v = record.substr (at, end - at);
      if (v.size () >= 2 && v.front () == '\'' && v.back () == '\'')
	{
	  v = v.substr (1, v.size () - 2);
	}
      return v;
    }

    static std::string elem (const std::map<std::string, std::string> &state, const std::string &var, int k)
    {
      const std::vector<std::string> e = elements (state.at (var));
      return k >= 1 && k <= (int) e.size () ? e[k - 1] : "";
    }

    // the indexes (1..) whose element of var differs between two states
    static std::vector<int> changed (const std::map<std::string, std::string> &from,
				     const std::map<std::string, std::string> &to, const std::string &var)
    {
      std::vector<int> out;
      const std::vector<std::string> a = elements (from.at (var)), b = elements (to.at (var));
      for (std::size_t k = 0; k < std::max (a.size (), b.size ()); k++)
	{
	  if (k >= a.size () || k >= b.size () || a[k] != b[k])
	    {
	      out.push_back ((int) k + 1);
	    }
	}
      return out;
    }

    // the channel or session the step i is of (0 for a step of the dispatch, the canceller, the stop)
    int param (std::size_t i) const
    {
      const std::string &a = m_path.steps[i].action;
      const std::map<std::string, std::string> &from = m_path.steps[i - 1].state, &to = m_path.steps[i].state;
      auto first = [] (const std::vector<int> &v)
      {
	return v.empty () ? 0 : v.front ();
      };
      if (a == "RRecv")
	{
	  return first (changed (from, to, "s2b"));
	}
      if (a == "RDie" || a == "RDrop")
	{
	  return first (changed (from, to, "bCh"));
	}
      if (a == "SRecv")
	{
	  return first (changed (from, to, "b2s"));
	}
      if (a == "SAccept")
	{
	  for (int c : changed (from, to, "sCh"))
	    {
	      if (field (elem (from, "sCh", c), "st") == "pend")
		{
		  return c;
		}
	    }
	  return 0;
	}
      if (a.compare (0, 1, "S") == 0 && (a == "SEof" || a == "SResync" || a.compare (0, 2, "SH") == 0
					 || a.compare (0, 7, "SCancel") == 0))
	{
	  return first (changed (from, to, "sCh"));
	}
      if (a == "SLogin" || a == "SEnd" || a == "SClean" || a == "SErase" || a == "SPick" || a == "SSendEnd" || a == "SClose")
	{
	  return first (changed (from, to, "sess"));
	}
      return 0;
    }

    // the code's state against the model's
    bool compare (const std::map<std::string, std::string> &to, std::string &why)
    {
      int slots = 0;
      std::uint64_t published = 0;
      std::vector<std::pair<unsigned int, std::uint64_t>> tokens;
      std::vector<std::uint32_t> registry;
      if (!bridge_brd_state (database (), &slots, &published, &tokens))
	{
	  why = " the broker is gone";
	  return false;
	}
      (void) cubconn::adoption::bridge_adoption_registry (&registry);
      std::ostringstream got, want;

      // the broker's tokens: (the session's token, the channel's generation)
      std::multiset<std::pair<unsigned int, std::uint64_t>> code_tokens (tokens.begin (), tokens.end ()), model_tokens;
      const std::string &tv = to.at ("tokens");
      for (std::size_t at = tv.find ('{'); at != std::string::npos; at = tv.find ('{', at + 1))
	{
	  const std::string rec = tv.substr (at, tv.find ('}', at) - at + 1);
	  const int s = std::atoi (field (rec, "s").c_str ()), c = std::atoi (field (rec, "gen").c_str ());
	  model_tokens.emplace (s >= 1 && s <= m_jobs ? m_job[s].token : 0, m_gen.count (c) != 0 ? m_gen.at (c) : 0);
	}
      const int model_published = std::atoi (to.at ("published").c_str ());
      const std::uint64_t want_published = model_published == 0 ? 0 : m_gen.count (model_published) != 0
					   ? m_gen.at (model_published) : (std::uint64_t) -1;

      // the server's registry: the sessions the model has registered in this incarnation
      std::multiset<std::uint32_t> code_reg (registry.begin (), registry.end ()), model_reg;
      const std::string sinc = to.at ("sInc");
      for (int s = 1; s <= m_jobs; s++)
	{
	  const std::string rec = elem (to, "sess", s), st = field (rec, "st");
	  if ((st == "reg" || st == "run" || st == "clean" || st == "torn") && field (rec, "inc") == sinc)
	    {
	      model_reg.insert (m_job[s].token);
	    }
	}

      // the handoffs acked
      int acked = 0;
      for (const std::string &j : elements (to.at ("jobs")))
	{
	  acked += j == "acked" ? 1 : 0;
	}

      // the driver connections the server closed (a session's fdClosed)
      // (until stop shuts the registered sessions' connections down, which the driver sees as a close too)
      std::string fd_diff;
      const std::string stop_pc = to.at ("stopPc");
      for (int s = 1; s <= m_jobs && (stop_pc == "no" || stop_pc == "shut_ch"); s++)
	{
	  const std::string rec = elem (to, "sess", s), job_state = elements (to.at ("jobs"))[s - 1];
	  // (the dispatch holds its copy of the connection until its handoff ends)
	  if (field (rec, "st") == "none" || m_job[s].client < 0 || job_state == "queued" || job_state == "inflight")
	    {
	      continue;
	    }
	  const bool model_closed = field (rec, "fdClosed") == "True";
	  if (server_closed (m_job[s].client) != model_closed)
	    {
	      fd_diff += " session " + std::to_string (s) + (model_closed ? " open" : " closed") + " (the model's "
			 + (model_closed ? "closed)" : "open)");
	    }
	}

      const int model_slots = std::atoi (to.at ("slots").c_str ());
      if (!fd_diff.empty ())
	{
	  why = " the driver connection of" + fd_diff;
	  return false;
	}
      if (slots != model_slots || code_tokens != model_tokens || published != want_published || code_reg != model_reg
	  || (int) g_broker_shm->brd_num_handoffs + m_acked_before != acked)
	{
	  for (const auto &t : code_tokens)
	    {
	      got << " (" << t.first << "," << t.second << ")";
	    }
	  for (const auto &t : model_tokens)
	    {
	      want << " (" << t.first << "," << t.second << ")";
	    }
	  got << " slots " << slots << " tokens " << code_tokens.size () << " published gen " << published << " registry "
	      << code_reg.size () << " acked " << g_broker_shm->brd_num_handoffs + m_acked_before;
	  want << " slots " << model_slots << " tokens " << model_tokens.size () << " published gen "
	       << (long long) want_published << " registry " << model_reg.size () << " acked " << acked;
	  why = got.str () + "; the model's" + want.str ();
	  return false;
	}
      return true;
    }

    // the server closed its end of a driver connection: what it sent is read away, then the end of the stream
    static bool server_closed (int client)
    {
      char buf[512];
      for (;;)
	{
	  const ssize_t n = recv (client, buf, sizeof (buf), MSG_DONTWAIT);
	  if (n > 0)
	    {
	      continue;
	    }
	  return n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR);
	}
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

    // the actor's next site: the one it is parked at, else the next it parks at
    std::string next_site (const std::string &name, std::chrono::milliseconds wait = std::chrono::seconds (5))
    {
      return sched ().site_of (name, wait);
    }

    // a driver of job j connects to the broker; its db_info waits for the dispatch as the peek thread leaves it
    bool queue_job (int j, std::string &why)
    {
      job &v = m_job[j];
      int server_end = -1;
      if (!connect_tool (m_listen, m_port, v.client, server_end))
	{
	  why = " the driver could not connect";
	  return false;
	}
      struct sockaddr_in local;
      socklen_t len = sizeof (local);
      (void) getsockname (v.client, (struct sockaddr *) &local, &len);
      v.port = ntohs (local.sin_port);
      char info[cubconn::adoption::DRIVER_DB_INFO_SIZE];
      memset (info, 0, sizeof (info));
      memcpy (info, database (), std::min<std::size_t> (strlen (database ()), 31));
      memcpy (info + 32, "dba", 3);
      memcpy (info + 64, "r705pw", 6);
      T_MAX_HEAP_NODE &n = m_node[j];
      memset (&n, 0, sizeof (n));
      n.id = 1000 + j;
      n.clt_sock_fd = server_end;
      n.ip_addr[0] = 127;
      n.ip_addr[3] = 1;
      n.port = (unsigned short) v.port;
      memcpy (n.driver_info, "CUBRK", 5);
      n.driver_info[5] = 1;	// CAS_CLIENT_CCI
      n.driver_info[6] = (char) (0x40 | 13);	// CAS_PROTO_INDICATOR | the protocol
      n.driver_info[7] = (char) (0x80 | 0x40);	// BROKER_RENEWED_ERROR_CODE | BROKER_SUPPORT_HOLDABLE_RESULT
      return bridge_brd_queue_job (n.id, info);
    }

    bool take (std::size_t i, std::string &why)
    {
      const model_path::step &step = m_path.steps[i];
      const std::string &a = step.action;
      const std::map<std::string, std::string> &from = m_path.steps[i - 1].state, &to = step.state;
      const int k = param (i);
      const std::string dpc = to.at ("dpc");

      // the dispatch thread
      if (a == "DStart")
	{
	  const int j = std::atoi (to.at ("dj").c_str ());
	  if (j < 1 || j > m_jobs || !queue_job (j, why))
	    {
	      why += " (no job to start)";
	      return false;
	    }
	  T_MAX_HEAP_NODE *n = &m_node[j];
	  return at_site ("dp", "brd.disp.start", m_actor["dp"]->post ([n] { brd_dispatch_job (n); }), why);
	}
      if (a == "DGetCh")
	{
	  if (dpc == "hello")
	    {
	      // a dial: its reader and the server's channel thread are named for the channel
	      const int c = std::atoi (to.at ("dch").c_str ());
	      m_gen[c] = ++m_dials;
	      expect_thread (g_reader_names, "r" + std::to_string (c));
	      expect_thread (g_channel_names, "c" + std::to_string (c));
	      return at_site ("dp", "brd.req.sent", sched ().advance ("dp"), why);
	    }
	  if (dpc == "idle")
	    {
	      return at_site ("dp", model_path::scheduler::IDLE, sched ().advance ("dp"), why);
	    }
	  return at_site ("dp", "brd.disp.channel", sched ().advance ("dp"), why);
	}
      if (a == "DHello")
	{
	  return at_site ("dp", "brd.req.sent", sched ().advance ("dp"), why);
	}
      if (a == "DResync")
	{
	  return at_site ("dp", "brd.dial.published", sched ().advance ("dp"), why);
	}
      if (a == "DDialFail")
	{

	  return at_site ("dp", model_path::scheduler::IDLE, sched ().advance ("dp", std::chrono::seconds (10)), why);
	}
      if (a == "DAdmit")
	{
	  m_slot_full = dpc == "idle";
	  std::string site = sched ().advance ("dp");
	  if (site == "brd.disp.channel")
	    {
	      site = sched ().advance ("dp");
	    }
	  return at_site ("dp", m_slot_full ? model_path::scheduler::IDLE : "brd.disp.admitted", site, why);
	}
      if (a == "DSend")
	{
	  // (a dispatch that admitted before its dial passes the channel's site on its way)
	  std::string site = sched ().advance ("dp");
	  if (site == "brd.disp.channel")
	    {
	      site = sched ().advance ("dp");
	    }
	  return at_site ("dp", dpc == "wait" ? "brd.req.sent" : model_path::scheduler::IDLE, site, why);
	}
      if (a == "DWait")
	{
	  return at_site ("dp", model_path::scheduler::IDLE, sched ().advance ("dp", std::chrono::seconds (10)), why);
	}

      // a channel's reader
      if (a == "RRecv")
	{
	  const std::string r = "r" + std::to_string (k);
	  if (!at_site (r, "brd.reader.recv", next_site (r), why))
	    {
	      return false;
	    }
	  (void) sched ().advance (r, BLOCKS);	// it applies the message and reads on
	  return true;
	}
      if (a == "RDie")
	{
	  const std::string r = "r" + std::to_string (k);
	  if (!at_site (r, "brd.reader.closed", next_site (r), why))
	    {
	      return false;
	    }
	  return at_site (r, "brd.reader.erased", sched ().advance (r), why);
	}
      if (a == "RDrop")
	{
	  const std::string r = "r" + std::to_string (k);
	  return at_site (r, "brd.reader.dropped", sched ().advance (r), why);
	}

      // the canceller
      if (a == "CnLook")
	{
	  const int s = std::atoi (to.at ("cx.s").c_str ());
	  const job &v = m_job[s];
	  const std::uint32_t token = v.token;
	  const unsigned short port = (unsigned short) v.port;
	  return at_site ("cn", "brd.cancel.looked", m_actor["cn"]->post ([token, port]
	  {
	    const unsigned char ip[4] = { 127, 0, 0, 1 };
	    (void) brd_cancel (token, ip, port, false, 0);
	  }), why);
	}
      if (a == "CnSend")
	{
	  const std::string site = sched ().advance ("cn");
	  return site == "brd.req.sent" || site == model_path::scheduler::IDLE
		 || at_site ("cn", "brd.req.sent", site, why);
	}

      // a server channel thread
      if (a == "SAccept")
	{
	  // the accept thread takes the connection, starts its channel thread and waits for the next
	  const std::string c = "c" + std::to_string (k);
	  m_srv[k] = ++m_accepts;	// the server numbers the channels it accepts
	  return at_site ("acc", "adopt.accept.wait", sched ().advance ("acc"), why)
		 && at_site (c, "adopt.chan.start", next_site (c), why);
	}
      if (a == "SRecv")
	{
	  const std::string c = "c" + std::to_string (k);
	  if (!at_site (c, "adopt.chan.recv", sched ().advance (c), why))
	    {
	      return false;
	    }
	  // a HELLO is answered in the same step
	  if (field (elem (to, "sCh", k), "hpc") == "idle")
	    {
	      return at_site (c, "adopt.chan.handled", sched ().advance (c), why);
	    }
	  return true;
	}
      if (a == "SEof")
	{
	  const std::string c = "c" + std::to_string (k);
	  if (!at_site (c, "adopt.chan.closed", sched ().advance (c), why))
	    {
	      return false;
	    }
	  (void) sched ().advance (c, BLOCKS);	// the thread ends
	  return true;
	}
      if (a == "SResync")
	{
	  // a model that snapshots in one step and replies in the next has a site between them (the code does both
	  // holding send_mutex)
	  const std::string c = "c" + std::to_string (k);
	  if (field (elem (to, "sCh", k), "hpc") == "r_send")
	    {
	      return at_site (c, "adopt.resync.snapped", sched ().advance (c), why);
	    }
	  std::string site = sched ().advance (c);
	  if (site == "adopt.resync.snapped")
	    {
	      site = sched ().advance (c);	// a planted defect's split, done in one step of the model
	    }
	  return at_site (c, "adopt.chan.handled", site, why);
	}
      if (a == "SHCheck")
	{
	  const std::string c = "c" + std::to_string (k);
	  const bool refused = field (elem (to, "sCh", k), "hpc") == "idle";
	  // a refusal while not stopping is the server's client capacity (css_increment_num_conn)
	  m_exceeded = refused && to.at ("stopping") == "FALSE";
	  const std::string site = sched ().advance (c);
	  m_exceeded = false;
	  return at_site (c, refused ? "adopt.chan.handled" : "adopt.handoff.checked", site, why);
	}
      if (a == "SHReg")
	{
	  const std::string c = "c" + std::to_string (k);
	  const int s = std::atoi (field (elem (from, "sCh", k), "hs").c_str ());
	  std::vector<std::uint32_t> before, after;
	  (void) cubconn::adoption::bridge_adoption_registry (&before);
	  std::string site = sched ().advance (c);
	  if (field (elem (to, "sCh", k), "hpc") == "idle")
	    {
	      return at_site (c, "adopt.handoff.registered", site, why)
		     && at_site (c, "adopt.chan.handled", sched ().advance (c), why);
	    }
	  if (!at_site (c, "adopt.handoff.registered", site, why))
	    {
	      return false;
	    }
	  (void) cubconn::adoption::bridge_adoption_registry (&after);
	  for (std::uint32_t t : after)
	    {
	      if (std::find (before.begin (), before.end (), t) == before.end ())
		{
		  m_job[s].token = t;
		}
	    }
	  return true;
	}
      if (a == "SHAck")
	{
	  const std::string c = "c" + std::to_string (k);
	  const int s = std::atoi (field (elem (from, "sCh", k), "hs").c_str ());
	  const std::string st = field (elem (to, "sess", s), "st");
	  if (st == "clean")
	    {
	      // the ACK did not go out: the channel thread undoes the adoption as a session end
	      m_job[s].finisher = c;
	      return at_site (c, "adopt.cleanup.closing", sched ().advance (c), why);
	    }
	  if (!at_site (c, "adopt.handoff.acked", sched ().advance (c), why))
	    {
	      return false;
	    }
	  // an ACK after the session started ends the handoff
	  return field (elem (to, "sCh", k), "hpc") != "idle" || at_site (c, "adopt.chan.handled", sched ().advance (c), why);
	}
      if (a == "SHSpawn")
	{
	  const std::string c = "c" + std::to_string (k);
	  const int s = std::atoi (field (elem (from, "sCh", k), "hs").c_str ());
	  m_job[s].finisher = "s" + std::to_string (s);
	  expect_thread (g_session_names, m_job[s].finisher);
	  // a session started before its ACK leaves the channel thread before the ACK (a site the code has not)
	  const bool ack_next = field (elem (to, "sCh", k), "hpc") == "h_ack";
	  if (!at_site (c, ack_next ? "adopt.handoff.spawned" : "adopt.chan.handled", sched ().advance (c), why))
	    {
	      return false;
	    }
	  return at_site (m_job[s].finisher, "drv.sess.start", next_site (m_job[s].finisher), why);
	}
      if (a == "SCancel")
	{
	  // the code checks the binding and interrupts under the binding mutex: one advance does both halves
	  const std::string c = "c" + std::to_string (k);
	  if (field (elem (from, "sCh", k), "cs") != "0")
	    {
	      // the interrupt: done with the lookup when they were one step of the path, else from between them
	      const std::string here = next_site (c, std::chrono::milliseconds (50));
	      if (here != "adopt.chan.handled" && !at_site (c, "adopt.chan.handled", sched ().advance (c), why))
		{
		  return false;
		}
	      release_canceller ();
	      return true;
	    }
	  // a lookup the path's next step does not follow with the interrupt stops between them (a site the code has
	  // not: the lookup and the interrupt are one hold of the binding mutex)
	  const bool apart = field (elem (to, "sCh", k), "cs") != "0"
			     && ! (i + 1 < m_path.steps.size () && m_path.steps[i + 1].action == "SCancel" && param (i + 1) == k);
	  if (!at_site (c, apart ? "adopt.cancel.looked" : "adopt.chan.handled", sched ().advance (c), why))
	    {
	      return false;
	    }
	  if (!apart)
	    {
	      release_canceller ();
	    }
	  return true;
	}

      // a session (or the channel thread that undoes it)
      if (a == "SLogin")
	{
	  const std::string s = "s" + std::to_string (k);
	  return at_site (s, "drv.sess.login", sched ().advance (s, std::chrono::seconds (20)), why);
	}
      if (a == "SEnd")
	{
	  // the driver closes (or stop shut its connection): the session leaves its request loop
	  job &v = m_job[k];
	  (void) shutdown (v.client, SHUT_WR);	// the driver's side; its reading side shows when the server closes
	  return at_site (v.finisher, "adopt.cleanup.closing", sched ().advance (v.finisher, std::chrono::seconds (20)),
			  why);
	}
      if (a == "SClean")
	{
	  return at_site (m_job[k].finisher, "adopt.cleanup.cleared", sched ().advance (m_job[k].finisher), why);
	}
      if (a == "SErase")
	{
	  return at_site (m_job[k].finisher, "adopt.finish.erased", sched ().advance (m_job[k].finisher), why);
	}
      if (a == "SPick")
	{
	  // the channel its SESSION_END goes to: the model's fch, by accept order (the server's channel id)
	  if (!at_site (m_job[k].finisher, "adopt.finish.picked", sched ().advance (m_job[k].finisher), why))
	    {
	      return false;
	    }
	  const int fch = std::atoi (field (elem (to, "sess", k), "fch").c_str ());
	  const std::uint64_t picked = cubconn::adoption::bridge_adoption_last_end ();
	  const std::uint64_t want = fch != 0 && m_srv.count (fch) != 0 ? m_srv.at (fch) : 0;
	  if (picked != want)
	    {
	      why = " the sign-off picked server channel " + std::to_string (picked) + ", the model's " + std::to_string (want)
		    + " (its channel " + std::to_string (fch) + ")";
	      return false;
	    }
	  return true;
	}
      if (a == "SSendEnd")
	{
	  return at_site (m_job[k].finisher, "adopt.finish.done", sched ().advance (m_job[k].finisher), why);
	}
      if (a == "SClose")
	{
	  const std::string &f = m_job[k].finisher;
	  return at_site (f, f[0] == 'c' ? "adopt.chan.handled" : "drv.sess.closed", sched ().advance (f), why);
	}

      // the stop
      if (a == "StopBegin")
	{
	  // stop closes the listen socket and joins the accept thread: it leaves its wait, its accept fails, it ends
	  std::string site;
	  model_path::actor *k = m_actor["k"].get ();
	  std::thread poster ([k, &site] { site = k->post ([] { cubconn::adoption::stop (); }); });
	  for (int n = 0; n < 500 && !cubconn::adoption::bridge_adoption_stopping (); n++)
	    {
	      usleep (10 * 1000);
	    }
	  (void) sched ().site_of ("acc", std::chrono::milliseconds (50));
	  (void) sched ().advance ("acc", BLOCKS);
	  poster.join ();
	  return at_site ("k", "adopt.stop.begun", site, why);
	}
      if (a == "StopShutCh")
	{
	  return at_site ("k", "adopt.stop.channels_shut", sched ().advance ("k"), why);
	}
      if (a == "StopShutSess")
	{
	  return at_site ("k", "adopt.stop.registry_shut", sched ().advance ("k"), why);
	}
      if (a == "StopDrain")
	{
	  return at_site ("k", "adopt.stop.drained", sched ().advance ("k"), why);
	}
      if (a == "StopExit")
	{
	  if (to.at ("stopPc") != "exit")
	    {
	      // the stop goes on with a session left
	      const std::string site = sched ().advance ("k", std::chrono::seconds (5));
	      if (site == "adopt.stop.exit" || site.empty ())
		{
		  why = " the stop goes on in the model, the code's " + std::string (site.empty () ? "waits" : "exits");
		  return false;
		}
	      return true;
	    }
	  return at_site ("k", "adopt.stop.exit", sched ().advance ("k", std::chrono::seconds (5)), why);
	}
      if (a == "StopFinWait")
	{
	  return at_site ("k", "adopt.stop.finished", sched ().advance ("k"), why);
	}
      if (a == "StopJoin")
	{
	  return at_site ("k", "adopt.stop.joined", sched ().advance ("k"), why);
	}
      if (a == "StopFree")
	{
	  return at_site ("k", model_path::scheduler::IDLE, sched ().advance ("k"), why);
	}

      if (a == "BRestart")
	{
	  // the broker restarts in this process (bridge_brd_restart): its channels are shut and a new manager starts
	  // empty; the old manager's threads run out on it (a real restart ends them with the process)
	  m_acked_before = 0;	// the model counts every handoff acked so far; the new broker's shm counts from 0
	  for (const std::string &j : elements (from.at ("jobs")))
	    {
	      m_acked_before += j == "acked" ? 1 : 0;
	    }
	  g_broker_shm->brd_num_handoffs = 0;
	  m_dials = 0;	// the new manager numbers its channels from the first again
	  if (!bridge_brd_restart ())
	    {
	      why = " the broker did not start again";
	      return false;
	    }
	  for (const char *name :
	       { "dp", "cn"
	       })
	    {
	      std::string site = sched ().site_of (name, std::chrono::milliseconds (50));
	      for (int n = 0; n < 20 && !site.empty () && site != model_path::scheduler::IDLE; n++)
		{
		  site = sched ().advance (name, BLOCKS);
		}
	    }
	  const std::vector<std::string> channels = elements (from.at ("bCh"));
	  for (std::size_t c = 1; c <= channels.size (); c++)
	    {
	      const std::string st = field (channels[c - 1], "st");
	      if (st != "dial" && st != "pub" && st != "dead")
		{
		  continue;
		}
	      // the reader of a shut channel reads its end and leaves
	      const std::string r = "r" + std::to_string (c);
	      std::string site = sched ().site_of (r, std::chrono::milliseconds (50));
	      for (int n = 0; n < 20 && !site.empty (); n++)
		{
		  site = sched ().advance (r, BLOCKS);
		}
	    }
	  return true;
	}
      why = " " + a + " is not driven: a process boundary (a server crash or restart)";
      return false;
    }

    const model_path::path &m_path;
    const int m_jobs;
    std::vector<job> m_job;
    std::map<int, T_MAX_HEAP_NODE> m_node;
    std::map<int, std::uint64_t> m_gen;	// a model channel's broker generation
    std::map<int, std::uint64_t> m_srv;	// a model channel's server channel id
    int m_dials = 0, m_accepts = 0;
    // the CANCEL_REPLY went out with the interrupt (the model's cancel has no reply): the broker's canceller, parked
    // after its send with the channel's request_mutex, takes it and ends
    void release_canceller ()
    {
      if (sched ().site_of ("cn", std::chrono::milliseconds (50)) == "brd.req.sent")
	{
	  (void) sched ().advance ("cn", BLOCKS);
	}
    }

    bool m_slot_full = false, m_exceeded = false;
    int m_acked_before = 0;	// handoffs acked before a broker restart (the new one counts from 0)
    std::map<std::string, std::unique_ptr<model_path::actor>> m_actor;
    std::map<std::string, THREAD_ENTRY *> m_entries;
    int m_listen = -1, m_port = 0;
    bool m_ok = false;
};

/*
 * AutoSession (docs/tla/CBRD-27430-B1b): KEEP_CONNECTION=AUTO and ON, a session's yield and its resume on a new
 * thread. The broker of broker_direct.cpp is AUTO, or ON for the handoff of a connection of the path's OnT, the server has the path's MaxSeats normal seats and no DBA reserve; a job is
 * a driver's loopback connection whose db_info the test queues (bridge_brd_queue_job), and a job the broker puts back
 * into its queue (a wait for a seat) the test takes out and dispatches again. Actors: the dispatch ("dp",
 * brd_dispatch_job), the session control daemon ("x", its rounds through bridge_session_remove_expired_sessions); the
 * session thread of driver t is named "t<t>" at drv.sess.start, the server's channel thread "c1" at its first control
 * message or refusal scan. Compared after every step: the server's seats and each attached session's AUTO state.
 */
class auto_session_driver
{
  public:
    explicit auto_session_driver (const model_path::path &p)
      : m_path (p)
      , m_nt (std::atoi (p.constant ("NT").c_str ()))
    {
      // OnT <- OnOne | OnTwo | OnBoth in the cfg's CONSTANTS: the connections of a KEEP_CONNECTION=ON broker
      const std::size_t on = p.consts.find ("OnT <- On");
      const std::string set = on == std::string::npos ? "" : p.consts.substr (on + 9, p.consts.find (' ', on + 9) - on - 9);
      m_on[1] = set == "One" || set == "Both";
      m_on[2] = set == "Two" || set == "Both";
      for (const char *name :
	   { "dp", "x"
	   })
	{
	  m_actor[name].reset (new model_path::actor (name));
	  THREAD_ENTRY **slot = &m_entries[name];
	  m_actor[name]->post ([slot] { *slot = claim_server_entry (); });
	}
      m_listen = loopback_listener (m_port);
      m_t.resize (m_nt + 1);
      expect_thread (g_channel_names, "c1");	// the server's channel thread, at its first control message
      g_broker_shm->keep_connection = KEEP_CON_AUTO;
      prm_set_integer_value (PRM_ID_TCP_CONNECTION_TIMEOUT, 1);
      sched ().set_choice ([this] (const std::string &choice, const void *, bool computed)
      {
	return choice == "brd.seat.expired" ? m_deadline.load ()
	       : choice == "cas.reset_flag" ? (m_reset_flag.load () || computed) : computed;
      });
      // one database: the paths have one server
      m_ok = m_listen >= 0 && g_broker && std::atoi (p.constant ("ND").c_str ()) == 1
	     && cubconn::adoption::start (database ()) == NO_ERROR;
      bridge_css_seats_reset (std::atoi (p.constant ("MaxSeats").c_str ()), 0);
    }

    ~auto_session_driver ()
    {
      sched ().set_choice (nullptr);
      sched ().uninstall ();
      for (thread_of_model &v : m_t)
	{
	  shut (v.client);
	}
      shut (m_listen);
      for (auto &a : m_actor)
	{
	  a.second.reset ();
	}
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
	      std::cerr << "step " << m_path.steps[i].n << " " << m_path.steps[i].action << " " << m_path.steps[i].actor
			<< std::endl;
	    }
	  if (!take (i, why) || !compare (m_path.steps[i].state, why))
	    {
	      break;
	    }
	}
      return i;
    }

    bool invariants_hold (std::string &which)
    {
      (void) which;
      return true;		// the model's invariants are over ghosts the code does not hold
    }

    // the path ends with the session control daemon at the teardown of a session a thread holds
    bool expiry_in_use () const
    {
      const std::map<std::string, std::string> &last = m_path.steps.back ().state;
      const int c = std::atoi (last.at ("xcand").c_str ());
      return last.at ("xpc") == "tear" && c >= 1 && at (last, "ref", c) != "0";
    }

  private:
    struct thread_of_model
    {
      int client = -1;
      int port = 0;
      std::string blob;	// the session the connect reply gave the driver
    };

    static model_path::scheduler &sched ()
    {
      return model_path::scheduler::instance ();
    }

    static constexpr std::chrono::milliseconds BLOCKS { 300 };

    static void shut (int &fd)
    {
      if (fd >= 0)
	{
	  close (fd);
	  fd = -1;
	}
    }

    static std::vector<std::string> split (const std::string &value)
    {
      std::vector<std::string> out (1);
      for (char ch : value)
	{
	  if (ch == ':')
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
      const std::vector<std::string> e = split (state.at (var));
      return k >= 1 && k <= (int) e.size () ? e[k - 1] : "";
    }

    // the thread of the step: the one whose pc changed, else the step's first key
    int thread_of (std::size_t i) const
    {
      const std::map<std::string, std::string> &from = m_path.steps[i - 1].state, &to = m_path.steps[i].state;
      for (int t = 1; t <= m_nt; t++)
	{
	  if (at (from, "pc", t) != at (to, "pc", t))
	    {
	      return t;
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

    static std::string arg_str (const std::string &text)
    {
      std::string out;
      const uint32_t n = htonl ((uint32_t) text.size () + 1);
      out.append ((const char *) &n, 4);
      out += text;
      out.push_back ('\0');
      return out;
    }

    static std::string arg_int (int v)
    {
      std::string out;
      const uint32_t four = htonl (4), n = htonl ((uint32_t) v);
      out.append ((const char *) &four, 4);
      out.append ((const char *) &n, 4);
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

    // one reply of the session: a length, the CAS info, the body; "" after the timeout or the end of the stream
    static bool read_reply (int fd, std::string &body, int timeout_ms = 3000)
    {
      struct timeval limit = { timeout_ms / 1000, (timeout_ms % 1000) * 1000 };
      (void) setsockopt (fd, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof (limit));
      uint32_t n = 0;
      if (recv (fd, &n, 4, MSG_WAITALL) != 4)
	{
	  return false;
	}
      body.assign (4 + ntohl (n), '\0');
      return recv (fd, &body[0], body.size (), MSG_WAITALL) == (ssize_t) body.size ();
    }

    bool send_request (int fd, const std::string &req)
    {
      std::string frame (8, '\0');
      const uint32_t n = htonl ((uint32_t) req.size ());
      memcpy (&frame[0], &n, 4);
      frame += req;
      return send (fd, frame.data (), frame.size (), MSG_NOSIGNAL) == (ssize_t) frame.size ();
    }

    // the driver of thread t connects: a new session (s = 0), or session s with what the driver knows of it
    bool queue_job (int t, int d, int s, const std::string &cred, std::string &why)
    {
      (void) d;
      const char *db = database ();
      thread_of_model &v = m_t[t];
      int server_end = -1;
      if (!connect_tool (m_listen, m_port, v.client, server_end))
	{
	  why = " the driver could not connect";
	  return false;
	}
      struct sockaddr_in local;
      socklen_t len = sizeof (local);
      (void) getsockname (v.client, (struct sockaddr *) &local, &len);
      v.port = ntohs (local.sin_port);
      char info[cubconn::adoption::DRIVER_DB_INFO_SIZE];
      memset (info, 0, sizeof (info));
      memcpy (info, db, std::min<std::size_t> (strlen (db), 31));
      memcpy (info + 32, "dba", 3);
      const char *password = cred == "badauth" ? "r705wrong" : "r705pw";
      memcpy (info + 64, password, strlen (password));
      if (s != 0)
	{
	  std::string blob = m_blob[s];
	  if (cred == "badsecret" && blob.size () == DRIVER_SESSION_SIZE)
	    {
	      blob[DRIVER_SESSION_SIZE - 1] ^= 0x5a;	// the secret's last byte
	    }
	  memcpy (info + 32 * 3 + SRV_CON_URL_SIZE, blob.data (), std::min<std::size_t> (blob.size (), DRIVER_SESSION_SIZE));
	}
      T_MAX_HEAP_NODE &n = m_node[t];
      memset (&n, 0, sizeof (n));
      n.id = 2000 + t;
      n.clt_sock_fd = server_end;
      n.ip_addr[0] = 127;
      n.ip_addr[3] = 1;
      n.port = (unsigned short) v.port;
      memcpy (n.driver_info, "CUBRK", 5);
      n.driver_info[5] = 1;	// CAS_CLIENT_CCI
      n.driver_info[6] = (char) (0x40 | 13);	// CAS_PROTO_INDICATOR | the protocol
      n.driver_info[7] = (char) (0x80 | 0x40);	// BROKER_RENEWED_ERROR_CODE | BROKER_SUPPORT_HOLDABLE_RESULT
      return bridge_brd_queue_job (n.id, info);
    }

    // the connect reply of thread t's connection: the session it gives the driver
    void take_connect_reply (int t, int s)
    {
      std::string body;
      if (read_reply (m_t[t].client, body))
	{
	  const std::size_t at_blob = CAS_INFO_SIZE + CAS_PID_SIZE + cubconn::adoption::DRIVER_BROKER_INFO_SIZE
				      + CAS_PID_SIZE;
	  if (body.size () >= at_blob + DRIVER_SESSION_SIZE && s != 0)
	    {
	      m_blob[s] = body.substr (at_blob, DRIVER_SESSION_SIZE);
	    }
	}
    }

    // the login done: the connect reply goes out on the way to the request loop, whose top the thread parks at
    bool to_loop (int t, int s, std::string &why)
    {
      const std::string name = "t" + std::to_string (t);
      if (!at_site (name, "drv.sess.top", sched ().advance (name, std::chrono::seconds (10)), why))
	{
	  return false;
	}
      take_connect_reply (t, s);
      if (m_ctx.count (s) == 0)
	{
	  // the context the new session's client half lives in
	  void *ctx = nullptr;
	  (void) sched ().inject (name, [&ctx] { ctx = csc_current (); });
	  m_ctx[s] = ctx;
	}
      return true;
    }

    // where thread t comes to after the model's wait (a request, a wake, the end of the stream): it parks at a site
    // before the wait until it is let go, or it is in the poll already and parks at the next one
    std::string after_wait (const std::string &name)
    {
      const std::string site = sched ().site_of (name, std::chrono::milliseconds (50));
      if (site == "adopt.auto.reset_yielded" || site == "adopt.auto.seat_yielded" || site == "adopt.auto.seat_unwanted"
	  || site == "adopt.auto.idle" || site == "drv.sess.top" || site == "adopt.auto.no_reset")
	{
	  return sched ().advance (name);
	}
      return site.empty () ? sched ().site_of (name) : site;
    }

    // the refusal's pass is over: the channel thread wakes the session it yielded, if any, sends HANDOFF_REJECT and
    // reads its next message; the dispatcher puts the job into the database's wait list and its dispatch ends
    bool end_refusal (std::string &why)
    {
      release_channel ();
      return at_site ("dp", model_path::scheduler::IDLE, sched ().site_of ("dp", std::chrono::seconds (10)), why);
    }

    // the job the broker put back into its queue (a seat given back, or the deadline's last try): the test takes it
    // out and dispatches it again, parked at the start
    bool redispatch (int j, std::string &why)
    {
      T_MAX_HEAP_NODE &n = m_node[j];
      int got = -1;
      for (int tries = 0; tries < 250 && got < 0; tries++)
	{
	  pthread_mutex_lock (&g_broker_queue_mutex);
	  got = max_heap_delete (g_broker_queue.data (), &n);
	  pthread_mutex_unlock (&g_broker_queue_mutex);
	  if (got < 0)
	    {
	      usleep (20 * 1000);
	    }
	}
      if (got < 0)
	{
	  why = " the broker put job " + std::to_string (j) + " back into no queue";
	  return false;
	}
      T_MAX_HEAP_NODE *np = &n;
      g_broker_shm->keep_connection = m_on[j] ? KEEP_CON_ON : KEEP_CON_AUTO;
      return at_site ("dp", "brd.disp.start", m_actor["dp"]->post ([np] { brd_dispatch_job (np); }), why);
    }

    // the channel thread goes on to its next control message
    void release_channel ()
    {
      std::string site = sched ().advance ("c1", BLOCKS);
      while (site == "adopt.yield.cas" || site == "adopt.watch.stored" || site == "adopt.watch.scanned")
	{
	  site = sched ().advance ("c1", BLOCKS);
	}
    }

    // the next step of thread t in the path after step i, "" when none
    const model_path::step *next_of (std::size_t i, int t) const
    {
      for (std::size_t j = i + 1; j < m_path.steps.size (); j++)
	{
	  if (at (m_path.steps[j - 1].state, "pc", t) != at (m_path.steps[j].state, "pc", t))
	    {
	      return &m_path.steps[j];
	    }
	}
      return nullptr;
    }

    bool compare (const std::map<std::string, std::string> &to, std::string &why)
    {
      // the model gives a seat back at the session's end (Send), the code at css_free_conn (FreeConn); a yielded
      // session under the planted leak_on_yield gives none back at either
      int normal, admin, reserve, admitted;
      bridge_css_seats (&normal, &admin, &reserve, &admitted);
      int model_seats = std::atoi (at (to, "seats", 1).c_str ());
      const bool leak_on_yield = m_path.constant ("Mutant") == "\"leak_on_yield\"";
      for (int t = 1; t <= m_nt; t++)
	{
	  const std::string pc = at (to, "pc", t);
	  model_seats -= at (to, "slot", t) == "TRUE" && (pc == "deact" || pc == "send")
			 && ! (leak_on_yield && at (to, "yld", t) == "TRUE");
	}
      if (normal != model_seats)
	{
	  why = " the server's seats " + std::to_string (normal) + ", the model's " + std::to_string (model_seats);
	  return false;
	}
      // a session thread comes from the pool (#672) and may have served a connection before: that it starts clean (the
      // model's dirtyStart) is what the optdebug TLS-block check at its reset asserts
      static const char *const names[] = { "busy", "idle", "yielded", "closing" };
      // a refusal's or reset's pass is one hold of registry_mutex: the code is at its end while the model walks it,
      // and a refusal's scan ran with the refusal while the model queues it ("try")
      if (at (to, "q", 1) == "try")
	{
	  return true;
	}
      for (const std::string &c : split (to.at ("cpc")))
	{
	  if (c == "tcas" || c == "twake" || c == "rmark" || c == "rcas")
	    {
	      return true;
	    }
	}
      for (int t = 1; t <= m_nt; t++)
	{
	  const std::string pc = at (to, "pc", t), st = at (to, "st", t);
	  if (m_t[t].port == 0 || pc == "new" || pc == "claim" || pc == "send" || pc == "done" || pc == "end"
	      || pc == "free" || pc == "deact" || pc == "exit")
	    {
	      continue;
	    }
	  const int code = cubconn::adoption::bridge_adoption_auto_state (m_t[t].port);
	  const std::string got = code < 0 ? "none" : names[code];
	  if (got != st)
	    {
	      why = " thread " + std::to_string (t) + " is " + got + ", the model's " + st;
	      return false;
	    }
	}
      return true;
    }

    bool take (std::size_t i, std::string &why)
    {
      const model_path::step &step = m_path.steps[i];
      const std::string &a = step.action;
      const std::map<std::string, std::string> &from = m_path.steps[i - 1].state, &to = step.state;
      const int t = thread_of (i);
      const std::string name = "t" + std::to_string (t);

      // the dispatcher
      if (a == "BStart")
	{
	  const int j = std::atoi (to.at ("job").c_str ());
	  const int s = std::atoi (at (to, "tgt", j).c_str ()), d = std::atoi (at (to, "db", j).c_str ());
	  if (!queue_job (j, d, s, at (to, "cred", j), why))
	    {
	      return false;
	    }
	  (void) d;
	  T_MAX_HEAP_NODE *n = &m_node[j];
	  g_broker_shm->keep_connection = m_on[j] ? KEEP_CON_ON : KEEP_CON_AUTO;
	  return at_site ("dp", "brd.disp.start", m_actor["dp"]->post ([n] { brd_dispatch_job (n); }), why);
	}
      if (a == "BTop")
	{
	  const int j = std::atoi (from.at ("job").c_str ());
	  if (to.at ("bpc") == "wait")
	    {
	      // refused: the server's channel thread marks the seats wanted and scans for an idle session in the
	      // handoff's own message, before its reply, which the dispatcher waits for; with no scan (the planted
	      // no_refusal_scan) the reply comes at once and the dispatcher parks the job.  The model's CStart of the
	      // queued try tells which it should have been.
	      (void) sched ().advance ("dp", BLOCKS);
	      m_scanned = sched ().site_of ("c1", std::chrono::seconds (2)) == "adopt.yield.cas";
	      return m_scanned
		     || at_site ("dp", model_path::scheduler::IDLE, sched ().site_of ("dp", std::chrono::seconds (10)), why);
	    }
	  // admitted: the handoff, to the end of the dispatch; the session thread starts (only an admitted handoff names
	  // one: a refused one's name would be taken by the next session a pool thread starts)
	  expect_thread (g_session_names, "t" + std::to_string (j));
	  return at_site ("dp", model_path::scheduler::IDLE, sched ().advance ("dp", std::chrono::seconds (10)), why)
		 && at_site ("t" + std::to_string (j), "drv.sess.start", sched ().site_of ("t" + std::to_string (j)), why);
	}
      if (a == "BSlot")
	{
	  // a seat was given back: its SEAT_HINT puts the job back into the broker's queue, and it is admitted
	  const int j = std::atoi (from.at ("job").c_str ());
	  expect_thread (g_session_names, "t" + std::to_string (j));
	  return redispatch (j, why)
		 && at_site ("dp", model_path::scheduler::IDLE, sched ().advance ("dp", std::chrono::seconds (10)), why)
		 && at_site ("t" + std::to_string (j), "drv.sess.start", sched ().site_of ("t" + std::to_string (j)), why);
	}
      if (a == "BTimeout")
	{
	  // the deadline: the job's last try takes a free seat, or is refused, its scan finds no idle session and the
	  // driver gets the error
	  const int j = std::atoi (from.at ("job").c_str ());
	  const bool admitted = at (to, "slot", j) == "TRUE";
	  if (admitted)
	    {
	      expect_thread (g_session_names, "t" + std::to_string (j));
	    }
	  m_deadline = true;
	  const bool queued = redispatch (j, why);
	  m_deadline = false;
	  if (!queued)
	    {
	      return false;
	    }
	  if (admitted)
	    {
	      return at_site ("dp", model_path::scheduler::IDLE, sched ().advance ("dp", std::chrono::seconds (10)), why)
		     && at_site ("t" + std::to_string (j), "drv.sess.start", sched ().site_of ("t" + std::to_string (j)),
				 why);
	    }
	  (void) sched ().advance ("dp", BLOCKS);
	  return at_site ("c1", "adopt.yield.cas", sched ().site_of ("c1", std::chrono::seconds (10)), why)
		 && end_refusal (why);
	}
      if (a == "EReset")
	{
	  return bridge_brd_reset_broker (), true;
	}

      // the server's channel thread: it parks at each control message and at the steps of one; between messages it
      // runs free (a HANDOFF of the dispatch, the replies and wakes it sends, which the parked actors take later)
      if (a == "CStart")
	{
	  if (at (from, "q", 1) == "try")
	    {
	      // the refusal's scan, which the channel thread ran in the handoff's message: it is at its end.  The code
	      // passes its scan's step with no session registered too, where the model's scan does nothing.
	      m_in_pass = false;
	      const bool scans = to.at ("cpc") != "idle" || at (to, "rset", 1).empty ();
	      if (scans != m_scanned)
		{
		  why = m_scanned ? " the refusal scanned the registry, the model's does not"
			: " the refusal did not scan the registry, the model's does";
		  return false;
		}
	      return !m_scanned || to.at ("cpc") != "idle" || end_refusal (why);
	    }
	  m_in_pass = false;
	  if (!at_site ("c1", "adopt.ctl.recv", sched ().site_of ("c1"), why))
	    {
	      return false;
	    }
	  // a reset with no session ends in this step
	  if (to.at ("cpc") == "idle")
	    {
	      release_channel ();
	    }
	  return true;
	}
      if (a == "CTCas")
	{
	  // the scan's compare-and-swap, which the code ran before its UNIT_TEST_STEP; the wake follows it
	  if (!at_site ("c1", "adopt.yield.cas", sched ().site_of ("c1", std::chrono::seconds (10)), why))
	    {
	      return false;
	    }
	  m_in_pass = true;
	  return to.at ("cpc") != "idle" || end_refusal (why);	// idle: no session yields
	}
      if (a == "CTWake")
	{
	  if (! (m_in_pass && sched ().site_of ("c1", std::chrono::milliseconds (50)) == "adopt.yield.cas"))
	    {
	      why = " the channel thread wakes no session it yielded: its pass over the registry has not run";
	      return false;
	    }
	  return end_refusal (why);
	}
      if (a == "CRMark" || a == "CRCas")
	{
	  // the reset's pass in one hold of registry_mutex: the first step of the pass takes it
	  if (!m_in_pass)
	    {
	      m_in_pass = true;
	      release_channel ();
	    }
	  return true;
	}

      // a session thread
      if (a == "Create")
	{
	  if (to.at ("pc").empty () || at (to, "pc", t) == "send")
	    {
	      why = " a session table full is not driven";
	      return false;
	    }
	  std::string site = sched ().advance (name, std::chrono::seconds (20));
	  if (site == "drv.sess.claim_gone")
	    {
	      site = sched ().advance (name, std::chrono::seconds (20));	// the presented session is gone
	    }
	  return at_site (name, "drv.sess.login", site, why) && to_loop (t, std::atoi (at (to, "att", t).c_str ()), why);
	}
      if (a == "Claim")
	{
	  const bool refused = at (to, "pc", t) == "send";
	  if (!at_site (name, refused ? "drv.sess.claim_refused" : "drv.sess.claimed",
			sched ().advance (name, std::chrono::seconds (20)), why))
	    {
	      return false;
	    }
	  if (refused)
	    {
	      // refused: the error reply, then the retire to the sign-off, which Send takes
	      std::string site = sched ().advance (name);
	      while (site == "adopt.auto.exit" || site == "adopt.auto.finished" || site == "adopt.auto.yield_ended"
		     || site == "drv.sess.conn_freed"
		     || site == "drv.sess.deact")
		{
		  site = sched ().advance (name);
		}
	      return at_site (name, "adopt.finish.erased", site, why);
	    }
	  return true;
	}
      if (a == "Swap")
	{
	  if (!at_site (name, "drv.sess.swapped", sched ().advance (name, std::chrono::seconds (20)), why))
	    {
	      return false;
	    }
	  // the thread goes on in the context its session kept, with what the session's requests left there
	  const int s = std::atoi (at (to, "att", t).c_str ());
	  void *ctx = nullptr;
	  (void) sched ().inject (name, [&ctx] { ctx = csc_current (); });
	  const bool retained = at (to, "obs", t) == at (to, "ver", s);
	  if ((ctx == m_ctx[s]) != retained)
	    {
	      why = " thread " + std::to_string (t) + (retained ? " is in another context than" : " is in the context of")
		    + " session " + std::to_string (s) + "'s first connection";
	      return false;
	    }
	  return true;
	}
      if (a == "Auth")
	{
	  if (!at_site (name, "drv.sess.authed", sched ().advance (name, std::chrono::seconds (20)), why))
	    {
	      return false;
	    }
	  if (at (to, "pc", t) == "top")
	    {
	      return at_site (name, "drv.sess.login", sched ().advance (name, std::chrono::seconds (20)), why)
		     && to_loop (t, std::atoi (at (to, "att", t).c_str ()), why);
	    }
	  return true;
	}
      if (a == "Top")
	{
	  // from the loop's top: registry_auto_ready, or the request's wait
	  const std::string site = sched ().advance (name, at (to, "clean", t) == "TRUE" ? std::chrono::seconds (5)
				   : BLOCKS);
	  if (at (to, "st", t) == "idle" && at (from, "st", t) != "idle")
	    {
	      return at_site (name, "adopt.auto.idle", site, why);
	    }
	  if (site == "adopt.auto.idle")
	    {
	      return true;	// idle again
	    }
	  return site.empty () || at_site (name, "(the wait)", site, why);
	}
      if (a == "Rst")
	{
	  return at_site (name, at (to, "pc", t) == "wait" ? "adopt.auto.reset_yielded" : "adopt.auto.no_reset",
			  sched ().advance (name), why);
	}
      if (a == "Wch")
	{
	  // registry_auto_ready reads the seats' mark: the session takes it and yields itself, or there is none
	  const std::string d = at (from, "db", t);
	  const int k = std::atoi (d.c_str ());
	  const bool took = at (from, "wanted", k) == "TRUE" && at (to, "wanted", k) == "FALSE";
	  if (m_on[t] && !took)
	    {
	      // an ON session returns before the seats' mark: it stays at its reset check until its wait
	      return at_site (name, "adopt.auto.no_reset", sched ().site_of (name, std::chrono::milliseconds (50)), why);
	    }
	  return at_site (name, took ? "adopt.auto.seat_yielded" : "adopt.auto.seat_unwanted", sched ().advance (name), why);
	}
      if (a == "WakeSeen")
	{
	  if (at (to, "pc", t) != "exit")
	    {
	      return true;	// a wake of a session that is not yielded: it waits on
	    }
	  // the wait ends as a request header that registry_auto_begin_request refuses
	  std::string site = after_wait (name);
	  if (site == "adopt.auto.begin")
	    {
	      site = sched ().advance (name);
	    }
	  return at_site (name, "adopt.auto.exit", site, why);
	}
      if (a == "Request")
	{
	  // a request whose end is what the thread's next Top in the path takes: out of a transaction or in one
	  const model_path::step *next = next_of (i + 1, t);
	  bool clean = true;
	  for (std::size_t j = i + 1; j < m_path.steps.size (); j++)
	    {
	      if (m_path.steps[j].action == "Top" && thread_of (j) == t)
		{
		  clean = at (m_path.steps[j].state, "clean", t) == "TRUE";
		  break;
		}
	    }
	  (void) next;
	  const std::string req = clean ? std::string (1, (char) CAS_FC_END_TRAN) + arg_char (CCI_TRAN_COMMIT)
				  : std::string (1, (char) CAS_FC_EXECUTE_BATCH) + arg_char (0) + arg_int (0)
				  + arg_str ("INSERT INTO b3t VALUES (1)");
	  if (!send_request (m_t[t].client, req))
	    {
	      why = " the request could not be sent";
	      return false;
	    }
	  if (!at_site (name, "adopt.auto.begin", after_wait (name), why))
	    {
	      return false;
	    }
	  if (at (to, "pc", t) == "exit")
	    {
	      return at_site (name, "adopt.auto.exit", sched ().advance (name), why);
	    }
	  return true;
	}
      if (a == "Exec")
	{
	  // a keep end next: the request ends its transaction with the reset of a transaction's end (FN_KEEP_SESS),
	  // and the thread stops before the yield of its own binding
	  const model_path::step *next = next_of (i, t);
	  const bool keep_end = next != nullptr && next->action == "KeepEnd";
	  m_reset_flag = keep_end;
	  const std::string site = sched ().advance (name, std::chrono::seconds (10));
	  m_reset_flag = false;
	  if (!at_site (name, keep_end ? "drv.sess.keep_sess" : "drv.sess.top", site, why))
	    {
	      return false;
	    }
	  std::string body;
	  (void) read_reply (m_t[t].client, body, 500);
	  return true;
	}
      if (a == "KeepEnd")
	{
	  // the thread yields its own binding (registry_auto_reclaim), or under keep_ignored leaves it busy
	  std::string site = sched ().advance (name);
	  if (at (to, "st", t) == "yielded")
	    {
	      if (!at_site (name, "adopt.auto.reclaim_yielded", site, why))
		{
		  return false;
		}
	      site = sched ().advance (name);
	    }
	  return at_site (name, "adopt.auto.exit", site, why);
	}
      if (a == "ClientClose")
	{
	  // the end of the stream is read as a request header: registry_auto_begin_request, then the end
	  (void) shutdown (m_t[t].client, SHUT_WR);
	  std::string site = after_wait (name);
	  if (site == "adopt.auto.begin")
	    {
	      site = sched ().advance (name);
	    }
	  return at_site (name, "adopt.auto.exit", site, why);
	}
      if (a == "Finish")
	{
	  // the exchange tells whether the connection ended by a yield (the model's yld, the keep decision, is that but
	  // under on_not_kept and close_keeps, whose keep differs from the exchange: their EndSession tells it)
	  const std::string mutant = m_path.constant ("Mutant");
	  const bool yielded = mutant == "\"on_not_kept\"" || mutant == "\"close_keeps\"" ? at (from, "st", t) == "yielded"
			       : at (to, "yld", t) == "TRUE";
	  return at_site (name, yielded ? "adopt.auto.yield_ended" : "adopt.auto.finished",
			  sched ().advance (name), why);
	}
      if (a == "EndSession")
	{
	  // a failed login of a resume ends the connection through registry_auto_finish first
	  std::string site = sched ().advance (name);
	  while (site == "adopt.auto.exit" || site == "adopt.auto.finished" || site == "adopt.auto.yield_ended")
	    {
	      site = sched ().advance (name);
	    }
	  // the session is kept for the client's next connection, or ended
	  const int s = std::atoi (at (from, "att", t).c_str ());
	  return at_site (name, at (to, "kept", s) == "TRUE" ? "drv.sess.kept" : "drv.sess.ended", site, why);
	}
      if (a == "FreeConn")
	{
	  return at_site (name, "drv.sess.conn_freed", sched ().advance (name), why);
	}
      if (a == "Deact")
	{
	  return at_site (name, "drv.sess.deact", sched ().advance (name, std::chrono::seconds (10)), why);
	}
      if (a == "Send")
	{
	  std::string site = sched ().advance (name);
	  while (site == "adopt.finish.erased" || site == "adopt.finish.picked")
	    {
	      site = sched ().advance (name);
	    }
	  if (!at_site (name, "adopt.finish.done", site, why))
	    {
	      return false;
	    }
	  (void) sched ().advance (name, BLOCKS);	// it closes the connection and ends
	  return true;
	}

      // the session control daemon and time
      if (a == "Timeout")
	{
	  usleep (1200 * 1000);	// session_state_timeout (one second) passes
	  return true;
	}
      if (a == "XScan")
	{
	  if (from.at ("snapTaken") == "TRUE")
	    {
	      return true;	// the round's iteration is one call
	    }
	  // the round's iteration: it stops after it, before the check under each candidate's mutex
	  const std::string site = m_actor["x"]->post ([this]
	  {
	    (void) bridge_session_remove_expired_sessions (m_entries["x"]);
	  });
	  return at_site ("x", to.at ("xpc") == "recheck" ? "expiry.scanned" : model_path::scheduler::IDLE, site, why);
	}
      if (a == "XRecheck")
	{
	  // the next candidate under its mutex: expired still and unattached, or its client came back
	  std::string site = sched ().site_of ("x");
	  if (site == "expiry.scanned" || site == "session.expire.erased")
	    {
	      site = sched ().advance ("x");
	    }
	  if (to.at ("xpc") != "tear")
	    {
	      return site == model_path::scheduler::IDLE || site == "session.expire.locked"
		     || at_site ("x", "(passed by)", site, why);
	    }
	  return at_site ("x", "session.expire.locked", site, why);
	}
      if (a == "XTear")
	{
	  return at_site ("x", "session.expire.erased", sched ().advance ("x"), why);
	}
      if (a == "XEndPass")
	{
	  std::string site = sched ().site_of ("x");
	  if (site == "session.expire.erased")
	    {
	      site = sched ().advance ("x");
	    }
	  return at_site ("x", model_path::scheduler::IDLE, site, why);
	}

      why = " " + a + " is not driven";
      return false;
    }

    const model_path::path &m_path;
    const int m_nt;
    std::vector<thread_of_model> m_t;
    std::map<int, T_MAX_HEAP_NODE> m_node;
    std::map<int, std::string> m_blob;	// a model session's driver session blob
    std::map<int, void *> m_ctx;	// a model session's client context, from the connection that made it
    std::atomic<bool> m_deadline { false };	// read by the broker's peek thread
    std::atomic<bool> m_reset_flag { false };	// read by the session thread that runs the request
    std::map<int, bool> m_on;	// the connections of the path's OnT
    bool m_in_pass = false;	// the channel thread did the refusal's or reset's pass the model walks
    bool m_scanned = false;	// the last refusal scanned the registry in its message (adopt.yield.cas)
    std::map<std::string, std::unique_ptr<model_path::actor>> m_actor;
    std::map<std::string, THREAD_ENTRY *> m_entries;
    int m_listen = -1, m_port = 0;
    bool m_ok = false;
};

/*
 * HaNotice (docs/tla/CBRD-27430-I12): the HA idle close. The server of this process and the broker of
 * broker_direct.cpp (read-write: the server refuses its type in STANDBY, the model's st) with one channel. Client
 * c1's session is KEEP_CONNECTION=AUTO, c2's ON: the broker's keep_connection is set before each handoff. Actors: the
 * changer "t1" (bridge_ha_server_state_set, admission_changed), the dialer "dl", the dispatcher "dp"; engine threads
 * named at their first site: the server's channel thread "sch" (adopt.ack.recv), the broker's reader "rd"
 * (brd.reader.admission), the session thread of client c "s<c>" (drv.sess.start). A driver is a loopback connection.
 * Compared after every step: each live session's AUTO state, the server's verdict for the broker, the broker's copy,
 * and each client's connection (open, closed, its last answer).
 */
class ha_notice_driver
{
  public:
    explicit ha_notice_driver (const model_path::path &p)
      : m_path (p)
    {
      for (const char *name :
	   { "t1", "dl", "dp"
	   })
	{
	  m_actor[name].reset (new model_path::actor (name));
	  THREAD_ENTRY **slot = &m_entries[name];
	  m_actor[name]->post ([slot] { *slot = claim_server_entry (); });
	}
      m_listen = loopback_listener (m_port);
      prm_set_integer_value (PRM_ID_TCP_CONNECTION_TIMEOUT, 1);
      set_state (false);
      std::string why;
      m_ok = m_listen >= 0 && g_broker && cubconn::adoption::start (database ()) == NO_ERROR && chan_up (why)
	     && recv_ack (why) && connect_session (1, why) && connect_session (2, why);
      m_setup = why;
    }

    ~ha_notice_driver ()
    {
      sched ().uninstall ();
      for (auto &c : m_c)
	{
	  shut (c.second.client);
	}
      shut (m_listen);
      for (auto &a : m_actor)
	{
	  a.second.reset ();
	}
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
	  why = " the setup failed:" + m_setup;
	  return 0;
	}
      for (i = 1; i < m_path.steps.size (); i++)
	{
	  if (getenv ("MODEL_PATH_TRACE") != NULL)
	    {
	      std::cerr << "step " << m_path.steps[i].n << " " << m_path.steps[i].action << " "
			<< m_path.steps[i].who () << std::endl;
	    }
	  if (!take (i, why) || !compare (m_path.steps[i].state, why))
	    {
	      break;
	    }
	}
      return i;
    }

    bool invariants_hold (std::string &)
    {
      return true;		// the model's invariants are over ghosts (badClose, staleAck, cr) the code does not hold
    }

  private:
    struct client
    {
      int client = -1;
      int port = 0;
      std::string answer = "busy";	// what the client saw last: busy (a session), closed, check, away, postref
    };

    static constexpr std::chrono::milliseconds BLOCKS { 300 };
    static const char *broker_name ()
    {
      return "r705brk";
    }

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

    static void set_state (bool refuses)
    {
      bridge_ha_server_state_set (refuses ? HA_SERVER_STATE_STANDBY : HA_SERVER_STATE_ACTIVE);
    }

    static std::uint32_t bit ()
    {
      return cubconn::adoption::admission_type_bit (READ_WRITE_ACCESS_MODE, 0);
    }

    static bool at_site (const std::string &name, const char *site, const std::string &got, std::string &why)
    {
      if (got == site)
	{
	  return true;
	}
      why = " " + name + " is at '" + got + "', not at " + site;
      return false;
    }

    static int index_of (const std::string &c)
    {
      return c == "c1" ? 1 : c == "c2" ? 2 : 0;
    }

    static std::string thread_of (int c)
    {
      return "s" + std::to_string (c);
    }

    // the thread runs on through every site to its next wait (a recv, a poll, the pool), "" there
    static std::string run_out (const std::string &name, int limit = 12)
    {
      std::string site = sched ().site_of (name, std::chrono::milliseconds (50));
      for (int n = 0; n < limit && !site.empty () && site != model_path::scheduler::IDLE; n++)
	{
	  site = sched ().advance (name, BLOCKS);
	}
      return site;
    }

    static bool read_reply (int fd, std::string &body, int timeout_ms = 3000)
    {
      struct timeval limit = { timeout_ms / 1000, (timeout_ms % 1000) * 1000 };
      (void) setsockopt (fd, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof (limit));
      uint32_t n = 0;
      if (recv (fd, &n, 4, MSG_WAITALL) != 4)
	{
	  return false;
	}
      body.assign (4 + ntohl (n), '\0');
      return recv (fd, &body[0], body.size (), MSG_WAITALL) == (ssize_t) body.size ();
    }

    // the connection's end has reached the client (the session thread closed it)
    static bool ended (int fd)
    {
      char b;
      for (int tries = 0; tries < 50; tries++)
	{
	  const ssize_t r = recv (fd, &b, 1, MSG_PEEK | MSG_DONTWAIT);
	  if (r == 0 || (r < 0 && errno != EAGAIN && errno != EWOULDBLOCK))
	    {
	      return true;
	    }
	  usleep (10 * 1000);
	}
      return false;
    }

    static std::string db_info ()
    {
      std::string info (cubconn::adoption::DRIVER_DB_INFO_SIZE, '\0');
      const char *db = database ();
      memcpy (&info[0], db, std::min<std::size_t> (strlen (db), 31));
      memcpy (&info[32], "dba", 3);
      memcpy (&info[64], "r705pw", 6);
      return info;
    }

    static void driver_header (T_MAX_HEAP_NODE &n)
    {
      memcpy (n.driver_info, "CUBRK", 5);
      n.driver_info[5] = 1;	// CAS_CLIENT_CCI
      n.driver_info[6] = (char) (0x40 | 13);	// CAS_PROTO_INDICATOR | the protocol
      n.driver_info[7] = (char) (0x80 | 0x40);	// BROKER_RENEWED_ERROR_CODE | BROKER_SUPPORT_HOLDABLE_RESULT
    }

    // c1 is an AUTO session, c2 an ON one: the handoff takes the broker's keep_connection of its dispatch
    static void keep_mode_of (int c)
    {
      g_broker_shm->keep_connection = c == 1 ? KEEP_CON_AUTO : KEEP_CON_ON;
    }

    // a new channel: the dial, the HELLO's ADMISSION the reader takes and acknowledges, the RESYNC; the server's
    // channel thread then holds the ack at adopt.ack.recv (the model's ChanUp: the copy is of now, its ack in flight)
    bool chan_up (std::string &why)
    {
      expect_thread (g_hello_names, "sch");
      expect_thread (g_reader_names, "rd");
      const std::string db = database ();
      (void) m_actor["dl"]->post ([db] { (void) bridge_brd_dial (db.c_str ()); }, BLOCKS);
      if (!at_site ("rd", "brd.reader.admission", sched ().site_of ("rd"), why)
	  || !at_site ("rd", "brd.reader.stored", sched ().advance ("rd"), why))
	{
	  return false;
	}
      (void) sched ().advance ("rd", BLOCKS);
      return at_site ("dl", model_path::scheduler::IDLE, sched ().site_of ("dl"), why)
	     && at_site ("sch", "adopt.ack.recv", sched ().site_of ("sch"), why);
    }

    // the server's channel thread takes the ack: ha_close_set, then it reads on
    bool recv_ack (std::string &why)
    {
      if (!at_site ("sch", "adopt.ack.recv", sched ().site_of ("sch", BLOCKS), why)
	  || !at_site ("sch", "adopt.haclose.set", sched ().advance ("sch"), why))
	{
	  return false;
	}
      const std::string next = sched ().advance ("sch", BLOCKS);
      return next.empty () || next == "adopt.ack.recv" || (why = " sch went on to '" + next + "'", false);
    }

    // a session of client c through the broker, to the top of its request loop (the model's busy)
    bool connect_session (int c, std::string &why)
    {
      client &v = m_c[c];
      int server_end = -1;
      shut (v.client);
      if (!connect_tool (m_listen, m_port, v.client, server_end))
	{
	  why = " the driver could not connect";
	  return false;
	}
      struct sockaddr_in local;
      socklen_t len = sizeof (local);
      (void) getsockname (v.client, (struct sockaddr *) &local, &len);
      v.port = ntohs (local.sin_port);
      T_MAX_HEAP_NODE &n = m_node[c];
      memset (&n, 0, sizeof (n));
      n.id = 3000 + (++m_jobs);
      n.clt_sock_fd = server_end;
      n.ip_addr[0] = 127;
      n.ip_addr[3] = 1;
      n.port = (unsigned short) v.port;
      driver_header (n);
      if (!bridge_brd_queue_job (n.id, db_info ().c_str ()))
	{
	  why = " the broker took no job";
	  return false;
	}
      keep_mode_of (c);
      expect_thread (g_session_names, thread_of (c));
      T_MAX_HEAP_NODE *np = &n;
      (void) m_actor["dp"]->post ([np] { brd_dispatch_job (np); }, BLOCKS);
      const std::string s = thread_of (c);
      if (!at_site (s, "drv.sess.start", sched ().site_of (s), why)
	  || !at_site (s, "drv.sess.top", sched ().advance (s, std::chrono::seconds (10)), why)
	  || !at_site ("dp", model_path::scheduler::IDLE, sched ().site_of ("dp"), why))
	{
	  return false;
	}
      std::string body;
      (void) read_reply (v.client, body);
      v.answer = "busy";
      return clean (c, why);
    }

    // the closed driver connects again: the broker acks its header or refuses it in the place of the ack
    bool park (int c, std::string &why)
    {
      client &v = m_c[c];
      shut (v.client);
      if (!m_broker_up)
	{
	  v.answer = "away";	// no broker listens: the driver's next altHost
	  return true;
	}
      int server_end = -1;
      if (!connect_tool (m_listen, m_port, v.client, server_end))
	{
	  why = " the driver could not connect";
	  return false;
	}
      struct sockaddr_in local;
      socklen_t len = sizeof (local);
      (void) getsockname (v.client, (struct sockaddr *) &local, &len);
      v.port = ntohs (local.sin_port);
      struct timeval limit = { 10, 0 };
      (void) setsockopt (v.client, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof (limit));
      T_MAX_HEAP_NODE job;
      memset (&job, 0, sizeof (job));
      job.id = 3000 + (++m_jobs);
      job.clt_sock_fd = server_end;
      job.ip_addr[0] = 127;
      job.ip_addr[3] = 1;
      job.port = (unsigned short) v.port;
      driver_header (job);
      std::thread receiver ([server_end, job] () mutable
      {
	THREAD_ENTRY *entry = claim_server_entry ();
	brd_park_client (server_end, &job);
	entry->m_status = cubthread::entry::status::TS_DEAD;
      });
      int first = -1;
      const bool answered = recv (v.client, &first, sizeof (first), MSG_WAITALL) == (ssize_t) sizeof (first);
      receiver.join ();
      v.answer = answered && first == 0 ? "check" : "away";
      if (v.answer == "away")
	{
	  shut (v.client);
	}
      return true;
    }

    // after the ack the driver sends its db_info; the dispatcher takes the job and the session answers
    bool admit (int c, std::string &why)
    {
      client &v = m_c[c];
      const std::string info = db_info ();
      if (send (v.client, info.data (), info.size (), MSG_NOSIGNAL) != (ssize_t) info.size ())
	{
	  why = " the driver could not send its db_info";
	  return false;
	}
      T_MAX_HEAP_NODE &job = m_node[c];
      bool queued = false;
      for (int tries = 0; tries < 200 && !queued; tries++)
	{
	  pthread_mutex_lock (&g_broker_queue_mutex);
	  queued = max_heap_delete (g_broker_queue.data (), &job) >= 0;
	  pthread_mutex_unlock (&g_broker_queue_mutex);
	  if (!queued)
	    {
	      usleep (10 * 1000);
	    }
	}
      if (!queued)
	{
	  why = " the broker queued no job for the driver";
	  return false;
	}
      keep_mode_of (c);
      const std::string s = thread_of (c);
      expect_thread (g_session_names, s);
      T_MAX_HEAP_NODE *np = &job;
      (void) m_actor["dp"]->post ([np] { brd_dispatch_job (np); }, BLOCKS);
      if (!at_site (s, "drv.sess.start", sched ().site_of (s), why))
	{
	  return false;
	}
      const std::string site = sched ().advance (s, std::chrono::seconds (10));
      if (!at_site ("dp", model_path::scheduler::IDLE, sched ().site_of ("dp"), why))
	{
	  return false;
	}
      std::string body;
      if (site == "drv.sess.top")
	{
	  (void) read_reply (v.client, body);
	  v.answer = "busy";
	  return clean (c, why);
	}
      // refused after the ack (admission_check): the error, and the session thread leaves
      (void) run_out (s);
      v.answer = read_reply (v.client, body) && body.size () >= 8 ? "postref" : "closed";
      shut (v.client);
      return true;
    }

    // an out-of-transaction request: END_TRAN commit
    bool send_request (int fd)
    {
      const std::string req = std::string (1, (char) CAS_FC_END_TRAN) + std::string ("\0\0\0\1", 4) + std::string (1,
			      (char) CCI_TRAN_COMMIT);
      std::string frame (8, '\0');
      const uint32_t n = htonl ((uint32_t) req.size ());
      memcpy (&frame[0], &n, 4);
      frame += req;
      return send (fd, frame.data (), frame.size (), MSG_NOSIGNAL) == (ssize_t) frame.size ();
    }

    // a new session's first loop top is not detachable: one out-of-transaction request, and the thread is back at
    // the top with nothing tied to the connection (the model's busy: its next step publishes idle)
    bool clean (int c, std::string &why)
    {
      const std::string s = thread_of (c);
      const std::string wait = sched ().advance (s, BLOCKS);
      if (!wait.empty ())
	{
	  why = " " + s + " went on to '" + wait + "' before its first request";
	  return false;
	}
      if (!send_request (m_c[c].client))
	{
	  why = " the request could not be sent";
	  return false;
	}
      if (!at_site (s, "adopt.auto.begin", sched ().site_of (s), why)
	  || !at_site (s, "drv.sess.top", sched ().advance (s), why))
	{
	  return false;
	}
      std::string body;
      (void) read_reply (m_c[c].client, body);
      return true;
    }

    // the session thread of client c ends its yielded session: the connection's end reaches the driver
    bool close_session (int c, std::string &why)
    {
      (void) run_out (thread_of (c));
      if (!ended (m_c[c].client))
	{
	  why = " the connection of " + thread_of (c) + " is still open";
	  return false;
	}
      m_c[c].answer = "closed";
      return true;
    }

    bool take (std::size_t i, std::string &why)
    {
      const model_path::step &step = m_path.steps[i];
      const std::string &a = step.action;
      const std::map<std::string, std::string> &to = step.state;
      const int c = index_of (step.who ());
      const std::string s = c > 0 ? thread_of (c) : std::string ();

      if (a == "Write")
	{
	  const bool refuses = to.at ("st") == "TRUE";
	  return at_site ("t1", model_path::scheduler::IDLE, m_actor["t1"]->post ([refuses] { set_state (refuses); }),
			  why);
	}
      if (a == "Push")
	{
	  // admission_changed to its end: with no channel the broker's notice and its walk (adopt.haclose.set) too
	  std::string site = m_actor["t1"]->post ([] { cubconn::adoption::admission_changed (); });
	  for (int n = 0; n < 4 && site == "adopt.haclose.set"; n++)
	    {
	      site = sched ().advance ("t1");
	    }
	  return at_site ("t1", model_path::scheduler::IDLE, site, why);
	}
      if (a == "Take")
	{
	  return at_site ("rd", "brd.reader.admission", sched ().site_of ("rd"), why)
		 && at_site ("rd", "brd.reader.stored", sched ().advance ("rd"), why);
	}
      if (a == "Ack")
	{
	  if (!at_site ("rd", "brd.reader.stored", sched ().site_of ("rd"), why))
	    {
	      return false;
	    }
	  (void) sched ().advance ("rd", BLOCKS);
	  return at_site ("sch", "adopt.ack.recv", sched ().site_of ("sch"), why);
	}
      if (a == "RecvAck")
	{
	  return recv_ack (why);
	}
      if (a == "ChanDown")
	{
	  bridge_brd_kill (database ());
	  m_broker_up = false;
	  // the server's channel thread reads the end: ha_close_set under admission_mutex, then it ends
	  (void) run_out ("sch");
	  (void) run_out ("rd");
	  return true;
	}
      if (a == "ChanUp")
	{
	  m_broker_up = true;
	  return chan_up (why);
	}
      if (a == "EndTran")
	{
	  // the request's end: back at the loop's top, or, on a refusing server, the end its commit's boundary reset
	  // gives it (xtran_should_connection_reset)
	  if (!at_site (s, "adopt.auto.begin", sched ().site_of (s), why))
	    {
	      return false;
	    }
	  const std::string next = sched ().advance (s);
	  if (to.at ("dr." + step.who ()) == "closed")
	    {
	      // the commit's reply comes before the reset's end of the connection
	      std::string reply;
	      return at_site (s, "adopt.auto.exit", next, why) && read_reply (m_c[c].client, reply)
		     && close_session (c, why);
	    }
	  if (!at_site (s, "drv.sess.top", next, why))
	    {
	      return false;
	    }
	  std::string body;
	  (void) read_reply (m_c[c].client, body);
	  return true;
	}
      if (a == "EndReq")
	{
	  return at_site (s, "drv.sess.top", sched ().site_of (s), why)
		 && at_site (s, "adopt.auto.idle", sched ().advance (s), why);
	}
      if (a == "IdleCheck")
	{
	  if (!at_site (s, "adopt.auto.idle", sched ().site_of (s), why))
	    {
	      return false;
	    }
	  const std::string site = sched ().advance (s, BLOCKS);
	  return site.empty () || site == "adopt.auto.ha_yielded" || site == "adopt.auto.begin"
		 || (why = " " + s + " went on to '" + site + "'", false);
	}
      if (a == "BeginReq")
	{
	  if (!send_request (m_c[c].client))
	    {
	      why = " the request could not be sent";
	      return false;
	    }
	  if (to.at ("dr." + step.who ()) == "closed")
	    {
	      return close_session (c, why);
	    }
	  // the request waits at its CAS idle -> busy; the model's EndTran runs it
	  return at_site (s, "adopt.auto.begin", sched ().site_of (s), why);
	}
      if (a == "Close")
	{
	  return close_session (c, why);
	}
      if (a == "Park")
	{
	  return park (c, why);
	}
      if (a == "Admit")
	{
	  return admit (c, why);
	}
      if (a == "Done")
	{
	  return true;
	}
      why = " no step for action " + a;
      return false;
    }

    bool compare (const std::map<std::string, std::string> &to, std::string &why)
    {
      const std::int64_t verdict = cubconn::adoption::bridge_adoption_ha_close (broker_name ());
      const bool notice = verdict > 0 && (verdict & bit ()) != 0;
      if (notice != (to.at ("nv") == "TRUE"))
	{
	  why = std::string (" the server's verdict for the broker ") + (notice ? "refuses" : "takes") + " its type";
	  return false;
	}
      if (to.at ("bu") == "TRUE")
	{
	  std::uint32_t refused = 0;
	  if (!bridge_brd_channel (database (), &refused))
	    {
	      why = " the broker has no channel";
	      return false;
	    }
	  if (((refused & bit ()) != 0) != (to.at ("cv") == "TRUE"))
	    {
	      why = " the broker's copy differs from the model's";
	      return false;
	    }
	}
      static const char *const names[] = { "busy", "idle", "yielded", "closing" };
      for (int c = 1; c <= 2; c++)
	{
	  const std::string key = "c" + std::to_string (c), dr = to.at ("dr." + key);
	  if (dr == "busy" || dr == "done" || dr == "pubidle" || dr == "idle")
	    {
	      const int code = cubconn::adoption::bridge_adoption_auto_state (m_c[c].port);
	      const std::string got = code < 0 ? "none" : names[code];
	      if (got != to.at ("bs." + key))
		{
		  why = " " + key + "'s session is " + got + ", the model's " + to.at ("bs." + key);
		  return false;
		}
	      continue;
	    }
	  if (dr == "closed")
	    {
	      if (m_c[c].client < 0 || !ended (m_c[c].client))
		{
		  why = " " + key + "'s connection is open, the model's is closed";
		  return false;
		}
	      continue;
	    }
	  if (dr != m_c[c].answer)
	    {
	      why = " " + key + " saw " + m_c[c].answer + ", the model's " + dr;
	      return false;
	    }
	}
      return true;
    }

    const model_path::path &m_path;
    std::map<std::string, std::unique_ptr<model_path::actor>> m_actor;
    std::map<std::string, THREAD_ENTRY *> m_entries;
    std::map<int, client> m_c;
    std::map<int, T_MAX_HEAP_NODE> m_node;
    int m_listen = -1;
    int m_port = 0;
    int m_jobs = 0;
    bool m_broker_up = true;
    bool m_ok = false;
    std::string m_setup;
};

/*
 * ReadAhead (docs/tla/CBRD-27430-readahead): the read-ahead of a folded session's read_buffer (). The broker of
 * broker_direct.cpp is AUTO; the session thread's read-ahead holds 20 bytes (CUBRID_UNIT_TEST_READ_AHEAD_SIZE: the
 * model's CAP of 5 units of 4 bytes). The driver of connection c is a loopback connection whose bytes the test
 * writes as the path's SendReq steps give them: request r is its 8-byte header and an END_TRAN commit whose argument
 * pads the body to the model's Body[r] units (BodyMain, <<3, 5>>, or a recorded run's <<3, 5, 3>>). Actors: the
 * dispatcher "dp"; the session thread, named "s<c>" at drv.sess.start of connection c (one pool thread serves both
 * connections, which the test checks).
 * Yield is a broker reset, handle_reset's pass, which the channel thread runs free. Compared after every step: the
 * bytes the session thread's read-ahead holds (bq) and the session's AUTO state (st).
 */
class read_ahead_driver
{
  public:
    explicit read_ahead_driver (const model_path::path &p)
      : m_path (p)
      , m_dp (new model_path::actor ("dp"))
    {
      m_listen = loopback_listener (m_port);
      g_broker_shm->keep_connection = KEEP_CON_AUTO;
      prm_set_integer_value (PRM_ID_TCP_CONNECTION_TIMEOUT, 1);
      // a path with the session timeout's end (a recorded run's Fail) times out in a second
      for (const model_path::step &st : p.steps)
	{
	  if (st.action == "Fail")
	    {
	      g_broker_shm->session_timeout = 1;
	    }
	}
      m_nr = std::atoi (p.constant ("NR").c_str ());
      m_ok = m_listen >= 0 && g_broker && (m_nr == 2 || m_nr == 3) && p.constant ("HS") == "2"
	     && p.constant ("CAP") == "5" && p.constant ("Tool") == "{}"
	     && cubconn::adoption::start (database ()) == NO_ERROR;
      bridge_css_seats_reset (2, 0);
      m_ok = m_ok && connect (1, m_setup);
    }

    ~read_ahead_driver ()
    {
      g_broker_shm->session_timeout = 300;
      sched ().uninstall ();
      shut (m_client);
      shut (m_listen);
      m_dp.reset ();
      cubconn::adoption::stop ();
    }

    std::size_t follow (std::string &why)
    {
      std::size_t i;
      if (!m_ok)
	{
	  why = " the adoption manager, the broker or the first connection could not be set up:" + m_setup;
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

    bool invariants_hold (std::string &which)
    {
      (void) which;
      return true;		// the model's invariants are over ghosts the code does not hold
    }

  private:
    static model_path::scheduler &sched ()
    {
      return model_path::scheduler::instance ();
    }

    static constexpr std::chrono::milliseconds BLOCKS { 300 };

    static void shut (int &fd)
    {
      if (fd >= 0)
	{
	  close (fd);
	  fd = -1;
	}
    }

    // one reply of the session: a length, the CAS info, the body
    static bool read_reply (int fd)
    {
      struct timeval limit = { 3, 0 };
      (void) setsockopt (fd, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof (limit));
      uint32_t n = 0;
      if (recv (fd, &n, 4, MSG_WAITALL) != 4)
	{
	  return false;
	}
      std::string body (4 + ntohl (n), '\0');
      return recv (fd, &body[0], body.size (), MSG_WAITALL) == (ssize_t) body.size ();
    }

    // request r of a connection: the header, then END_TRAN commit with its argument padded to Body[r] units
    static std::string request (int body_units)
    {
      const std::size_t body_size = 4 * (std::size_t) body_units;
      const std::size_t arg_size = body_size - 1 - 4;
      std::string body (1, (char) CAS_FC_END_TRAN);
      const uint32_t n = htonl ((uint32_t) arg_size);
      body.append ((const char *) &n, 4);
      body.push_back ((char) CCI_TRAN_COMMIT);
      body.append (arg_size - 1, '\0');
      std::string frame (8, '\0');
      const uint32_t size = htonl ((uint32_t) body.size ());
      memcpy (&frame[0], &size, 4);
      return frame + body;
    }

    // connection c: a driver's connection dispatched to the server, its login, the session thread at the loop's top
    bool connect (int c, std::string &why)
    {
      int server_end = -1;
      if (!connect_tool (m_listen, m_port, m_client, server_end))
	{
	  why = " the driver could not connect";
	  return false;
	}
      struct sockaddr_in local;
      socklen_t len = sizeof (local);
      (void) getsockname (m_client, (struct sockaddr *) &local, &len);
      m_client_port = ntohs (local.sin_port);
      char info[cubconn::adoption::DRIVER_DB_INFO_SIZE];
      memset (info, 0, sizeof (info));
      memcpy (info, database (), std::min<std::size_t> (strlen (database ()), 31));
      memcpy (info + 32, "dba", 3);
      memcpy (info + 64, "r705pw", 6);
      memset (&m_node, 0, sizeof (m_node));
      m_node.id = 3000 + c;
      m_node.clt_sock_fd = server_end;
      m_node.ip_addr[0] = 127;
      m_node.ip_addr[3] = 1;
      m_node.port = (unsigned short) m_client_port;
      memcpy (m_node.driver_info, "CUBRK", 5);
      m_node.driver_info[5] = 1;	// CAS_CLIENT_CCI
      m_node.driver_info[6] = (char) (0x40 | 13);	// CAS_PROTO_INDICATOR | the protocol
      m_node.driver_info[7] = (char) (0x80 | 0x40);	// BROKER_RENEWED_ERROR_CODE | BROKER_SUPPORT_HOLDABLE_RESULT
      if (!bridge_brd_queue_job (m_node.id, info))
	{
	  why = " the broker did not queue the job";
	  return false;
	}
      m_name = "s" + std::to_string (c);
      expect_thread (g_session_names, m_name);
      T_MAX_HEAP_NODE *np = &m_node;
      if (m_dp->post ([np] { brd_dispatch_job (np); }, std::chrono::seconds (10)) != model_path::scheduler::IDLE)
	{
	  why = " the dispatch did not end";
	  return false;
	}
      m_at = sched ().site_of (m_name, std::chrono::seconds (10));
      if (m_at != "drv.sess.start")
	{
	  why = " " + m_name + " is at '" + m_at + "', not at drv.sess.start";
	  return false;
	}
      // the login: the connect reply goes out on the way to the request loop's top
      m_at = sched ().advance (m_name, std::chrono::seconds (20));
      m_used = true;
      if (m_at != "drv.sess.top" || !read_reply (m_client))
	{
	  why = " " + m_name + " is at '" + m_at + "' after the login, not at drv.sess.top with the connect reply sent";
	  return false;
	}
      // BodyMain <<3, 5>>, or a recorded run's BodyTrace <<3, 5, 3>>
      m_stream = request (3) + request (5) + (m_nr == 3 ? request (3) : std::string ());
      m_sent = 0;
      return true;
    }

    // the thread's next site is the one that ends the step; a site the thread reached in an earlier step without a
    // site of its own (Top outside a transaction's end) ends this one
    bool step_to (const char *site, std::string &why)
    {
      if (m_used)
	{
	  m_at = sched ().advance (m_name, std::chrono::seconds (5));
	}
      m_used = true;
      if (m_at != site)
	{
	  why = " " + m_name + " is at '" + m_at + "', not at " + site;
	  return false;
	}
      return true;
    }

    long tid_of (const std::string &name)
    {
      std::lock_guard<std::mutex> lock (g_names_mutex);
      return g_tids.count (name) != 0 ? g_tids[name] : -1;
    }

    bool take (std::size_t i, std::string &why)
    {
      const model_path::step &step = m_path.steps[i];
      const std::map<std::string, std::string> &from = m_path.steps[i - 1].state, &to = step.state;
      // a recorded run's unlogged step: the driver's close or its send
      const std::string a = step.action != "Hidden" ? step.action : to.at ("closed") != from.at ("closed") ? "ClientClose"
			    : "SendReq";

      // the driver
      if (a == "SendReq")
	{
	  const std::size_t k = 4 * (std::size_t) (std::atoi (to.at ("snt").c_str ()) - std::atoi (from.at ("snt").c_str ()));
	  if (m_sent + k > m_stream.size ()
	      || send (m_client, m_stream.data () + m_sent, k, MSG_NOSIGNAL) != (ssize_t) k)
	    {
	      why = " the driver could not send its next " + std::to_string (k) + " bytes";
	      return false;
	    }
	  m_sent += k;
	  return true;
	}
      if (a == "ClientClose")
	{
	  (void) shutdown (m_client, SHUT_WR);
	  return true;
	}
      // a broker reset: handle_reset yields the idle session and wakes it
      if (a == "Yield")
	{
	  bridge_brd_reset_broker ();
	  for (int tries = 0; tries < 500; tries++)
	    {
	      if (cubconn::adoption::bridge_adoption_auto_state (m_client_port) == 2)
		{
		  return true;
		}
	      usleep (10 * 1000);
	    }
	  why = " the broker reset did not yield the session";
	  return false;
	}

      // the session thread
      if (a == "Top")
	{
	  if (to.at ("st") == "idle")
	    {
	      return step_to ("adopt.auto.idle", why);
	    }
	  // inside a transaction: the thread goes on to the read's first site, which ends the next step
	  m_at = sched ().advance (m_name, std::chrono::seconds (5));
	  m_used = false;
	  return true;
	}
      if (a == "Serve")
	{
	  return step_to ("cas.read.ahead", why);
	}
      if (a == "EnterPoll")
	{
	  return step_to ("cas.read.poll", why);
	}
      if (a == "PollData" || a == "PollEof")
	{
	  return step_to ("cas.read.read", why);
	}
      // the poll ends on the wake descriptor of the yielded session, or on the session timeout: the read fails and the
      // thread goes on to registry_auto_begin_request (a header's read) or to the request's end, sites of the Reset
      if (a == "PollWake" || a == "Fail")
	{
	  m_at = sched ().advance (m_name, std::chrono::seconds (10));
	  m_used = false;
	  if (m_at != "adopt.auto.begin" && m_at != "adopt.auto.exit")
	    {
	      why = " " + m_name + " is at '" + m_at + "' after the failed read";
	      return false;
	    }
	  return true;
	}
      if (a == "Begin")
	{
	  if (!step_to ("adopt.auto.begin", why))
	    {
	      return false;
	    }
	  // refused: the connection ends as CHANGE CLIENT, through registry_auto_finish
	  return to.at ("pc") != "end" || step_to ("adopt.auto.exit", why);
	}
      if (a == "Exec")
	{
	  if (!step_to ("drv.sess.top", why))
	    {
	      return false;
	    }
	  if (!read_reply (m_client))
	    {
	      why = " no reply to request " + from.at ("r");
	      return false;
	    }
	  return true;
	}
      if (a == "Reset")
	{
	  // the connection's end: the retire, then the thread's reset (net_session_reset)
	  std::string site = m_used ? sched ().advance (m_name, std::chrono::seconds (10)) : m_at;
	  while (site == "adopt.auto.begin" || site == "adopt.auto.exit")
	    {
	      site = sched ().advance (m_name, std::chrono::seconds (10));
	    }
	  m_at = site;
	  m_used = true;
	  if (site != "drv.thread.reset")
	    {
	      why = " " + m_name + " is at '" + site + "', not at drv.thread.reset";
	      return false;
	    }
	  if (to.at ("pc") == "done")
	    {
	      return true;
	    }
	  // the next connection, on the same pool thread
	  const std::string before = m_name;
	  (void) sched ().advance (m_name, BLOCKS);
	  shut (m_client);
	  if (!connect (std::atoi (to.at ("c").c_str ()), why))
	    {
	      return false;
	    }
	  if (tid_of (before) != tid_of (m_name))
	    {
	      why = " connection " + to.at ("c") + " runs on another thread than the one before it";
	      return false;
	    }
	  return true;
	}

      why = " " + a + " is not driven";
      return false;
    }

    bool compare (const std::map<std::string, std::string> &to, std::string &why)
    {
      if (to.at ("pc") == "done")
	{
	  return true;
	}
      if (to.at ("pc") != "end")
	{
	  static const char *const names[] = { "busy", "idle", "yielded", "closing" };
	  const int code = cubconn::adoption::bridge_adoption_auto_state (m_client_port);
	  const std::string got = code < 0 || code > 3 ? "none" : names[code];
	  if (got != to.at ("st"))
	    {
	      why = " the session is " + got + ", the model's " + to.at ("st");
	      return false;
	    }
	}
      // what the thread's read-ahead holds, read in its own thread at its site
      int held = -1;
      (void) sched ().inject (m_name, [&held] { held = bridge_net_read_ahead_held (); });
      if (held != 4 * std::atoi (to.at ("bq").c_str ()))
	{
	  why = " the read-ahead holds " + std::to_string (held) + " bytes, the model's " + std::to_string (4 * std::atoi (
			to.at ("bq").c_str ()));
	  return false;
	}
      return true;
    }

    const model_path::path &m_path;
    std::unique_ptr<model_path::actor> m_dp;
    T_MAX_HEAP_NODE m_node;
    std::string m_name;	// the session thread's name for the current connection
    std::string m_at;		// the site it is parked at
    bool m_used = true;	// that site ended a step already
    std::string m_stream;	// the bytes the driver sends on the current connection
    std::size_t m_sent = 0;
    int m_nr = 0;
    int m_listen = -1, m_port = 0, m_client = -1, m_client_port = 0;
    bool m_ok = false;
    std::string m_setup;
};

TEST (MasterAdoptPath, Follow)
{
  model_path::path p = model_path::load (g_path_file);
  ASSERT_FALSE (p.steps.empty ()) << g_path_file;
  signal (SIGPIPE, SIG_IGN);
  g_b3 = p.cfg.compare (0, 6, "HaGate") == 0;
  g_b1a = p.cfg.compare (0, 7, "Handoff") == 0;
  if (g_b1a)
    {
      // the trace spec names the two halves of handle_cancel by the recorded events; they are the model's SCancel
      for (model_path::step &st : p.steps)
	{
	  if (st.action == "SCancelLook" || st.action == "SCancelInt")
	    {
	      st.action = "SCancel";
	    }
	}
    }
  // a run recorded on a build with a defect (the trace's Mutant constant) is one the code must leave
  const bool recorded_defect = p.consts.find ("Mutant = ") != std::string::npos
			       && p.constant ("Mutant").find ("none") == std::string::npos;
  g_b1b = p.cfg.compare (0, 11, "AutoSession") == 0;
  if (g_b1b)
    {
      // the control daemon's rounds are the test's; a session without a connection expires after a second
      setenv ("CUBRID_UNIT_TEST_SESSION_STATE_TIMEOUT", "1", 1);
    }
  g_i12 = p.cfg.compare (0, 8, "HaNotice") == 0;
  g_readahead = p.cfg.compare (0, 9, "ReadAhead") == 0;
  if (g_readahead)
    {
      // the model's read-ahead of 5 units of 4 bytes
      setenv ("CUBRID_UNIT_TEST_READ_AHEAD_SIZE", "20", 1);
    }
  if (p.cfg.compare (0, 13, "AdmissionPush") == 0 || g_b1a || g_b1b || g_i12 || g_readahead)
    {
      ASSERT_EQ (er_init (NULL, ER_NEVER_EXIT), NO_ERROR);
      ASSERT_TRUE (start_broker ())
	  << "the broker did not start";
    }
  ASSERT_NO_FATAL_FAILURE (boot ());
  model_path::scheduler::instance ().install ();
  unit_test_set_step_hook (&on_step);

  std::string why;
  std::size_t followed = 0;
  bool exit_after_verdict = false;	// the run ends after the verdict (a planted deadlock at the path's end)
  bool holds;
  {
    std::string inv;
    // said before a driver's teardown, which may wait on what a divergence left behind
    auto say_left = [&p, &followed, &why] ()
    {
      if (followed < p.steps.size () && getenv ("MODEL_PATH_TRACE") != NULL)
	{
	  std::cerr << p.cfg << ": left at step " << p.steps[followed].n << " (" << p.steps[followed].action << "):"
		    << why << std::endl;
	}
      if (followed < p.steps.size () && !p.is_mutant () && p.expect.compare (0, 6, "reject") != 0)
	{
	  // a witness path left: where every actor stood, before the teardown changes it (a -j 8 divergence, #710)
	  std::cerr << model_path::scheduler::instance ().describe () << std::flush;
	}
    };
    if (g_readahead)
      {
	read_ahead_driver d (p);
	followed = d.follow (why);
	holds = d.invariants_hold (inv);
	say_left ();
      }
    else if (g_b1b)
      {
	std::unique_ptr<auto_session_driver> d (new auto_session_driver (p));
	followed = d->follow (why);
	holds = d->invariants_hold (inv);
	say_left ();
	if (followed == p.steps.size () && d->expiry_in_use ())
	  {
	    // the daemon tears a session a thread still holds (the defect's end): the two wait on each other, and the
	    // run ends with the verdict below instead of a teardown
	    exit_after_verdict = true;
	    (void) d.release ();
	  }
      }
    else if (g_b1a)
      {
	handoff_driver d (p);
	followed = d.follow (why);
	holds = d.invariants_hold (inv);
	say_left ();
      }
    else if (p.cfg.compare (0, 6, "HaGate") == 0)
      {
	ha_gate_driver d (p);
	followed = d.follow (why);
	holds = d.invariants_hold (inv);
	say_left ();
      }
    else if (g_i12)
      {
	ha_notice_driver d (p);
	followed = d.follow (why);
	holds = d.invariants_hold (inv);
	say_left ();
      }
    else if (p.cfg.compare (0, 13, "AdmissionPush") == 0)
      {
	admission_driver d (p);
	followed = d.follow (why);
	holds = d.invariants_hold (inv);
	say_left ();
      }
    else if (p.cfg.compare (0, 11, "RemoteAdmit") == 0)
      {
	remote_admit_driver d (p);
	followed = d.follow (why);
	holds = d.invariants_hold (inv);
	say_left ();
      }
    else if (p.cfg.compare (0, 13, "RemoteChannel") == 0)
      {
	remote_channel_driver d (p);
	followed = d.follow (why);
	holds = d.invariants_hold (inv);
	say_left ();
      }
    else
      {
	master_adopt_driver d (p);
	followed = d.follow (why);
	holds = d.invariants_hold (inv);
	say_left ();
      }
    if (!holds)
      {
	why += " | invariant: " + inv;
      }
  }
  if (!exit_after_verdict)
    {
      (void) xboot_shutdown_server (g_boot_thread, ER_THREAD_FINAL);
    }

  if (p.is_mutant () || p.expect.compare (0, 6, "reject") == 0 || recorded_defect)
    {
      // the defect's path must be left before its last state, with the invariants kept where the code left it
      EXPECT_LT (followed, p.steps.size ()) << p.cfg << ": the code followed the mutant path to the end";
      EXPECT_TRUE (holds) << p.cfg << " at step " << followed << ":" << why;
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
      EXPECT_TRUE (holds) << p.cfg << ":" << why;
    }
  if (exit_after_verdict)
    {
      std::cout << std::flush;
      std::cerr << std::flush;
      std::_Exit (::testing::Test::HasFailure () ? 1 : 0);
    }
}

int
main (int argc, char **argv)
{
  ::testing::InitGoogleTest (&argc, argv);
  if (argc != 2)
    {
      std::cerr << "usage: test_master_adopt_paths <path file>" << std::endl;
      return 2;
    }
  g_path_file = argv[1];
  // the adoption sockets of the test's servers, the only ones the broker's scan finds: not the install's tmp, where
  // another binary's in-process server may listen at the same time (its items hold another RESOURCE_LOCK)
  const std::string tmp = tla_tmp::set_cubrid_tmp (false);
  const int rc = RUN_ALL_TESTS ();
  tla_tmp::remove (tmp);
  return rc;
}
