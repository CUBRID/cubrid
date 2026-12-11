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

#include "adoption.hpp"
#include "boot_sr.h"
#include "connection_defs.h"
#include "connection_globals.h"
#include "connection_sr.h"
#include "critical_section.h"
#include "db_client_type.hpp"
#include "error_manager.h"
#include "log_impl.h"
#include "log_manager.h"
#include "message_catalog.h"
#include "system_parameter.h"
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
#pragma GCC diagnostic pop

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>

// network_sr.c, under CUBRID_UNIT_TEST_ENABLED: the request table, which net_server_start fills
extern void bridge_net_server_init (void);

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

  bool mapped (const char *site)
  {
    return strncmp (site, "adopt.", 6) == 0 || strncmp (site, "drv.sess.", 9) == 0;
  }

  void on_step (const char *site)
  {
    model_path::scheduler &s = model_path::scheduler::instance ();
    if (!mapped (site))
      {
	return;
      }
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
    body.driver_header[6] = 0x40 | 12;	// CAS_PROTO_INDICATOR | a protocol version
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
	       && m_k->post ([this] { m_fd0 = receive_and_adopt (m_link_server, -1, false); }) == IDLE && m_fd0 >= 0
	       && model_path::scheduler::instance ().site_of ("ch0") == "adopt.chan.start" && send_direct_connect (m_tool0)
	       && model_path::scheduler::instance ().advance ("ch0") == "adopt.direct.prepped"
	       && model_path::scheduler::instance ().advance ("ch0") == "adopt.direct.committed"
	       && model_path::scheduler::instance ().advance ("ch0") == "adopt.chan.closed"
	       && model_path::scheduler::instance ().site_of ("s0") == "drv.sess.start";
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
	  (void) cubconn::adoption::registry_session_begin (token);
	  cubconn::adoption::registry_request_begin ();
	}) == "drv.sess.start";
      }

      ~remote_channel_driver ()
      {
	model_path::scheduler::instance ().uninstall ();
	for (int *fd : { &m_tool0, &m_master0, &m_tool1, &m_master1, &m_link_master, &m_link_server, &m_listen })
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
   * the request (DBA-only on develop: lockdb; on files its tool names: unloaddb; neither: tranlist). The address
   * class is the answer to the choice adopt.peer_near; the users are the fixture's. Decide is the connection: its
   * DIRECT_CONNECT, the session's login, the reply the tool reads. Request is one utility request and its reply; the
   * test answers the file operations a session of another host asks its tool for (#693) and counts them.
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
	for (int *fd : { &m_tool, &m_master, &m_link_master, &m_link_server, &m_listen })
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
	for (const char *suffix : { "_schema", "_objects", "_indexes", "_trigger", "_info", "_serial" })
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
	return code == ER_AU_INVALID_PASSWORD || code == ER_AU_REJECT_LOGIN ? "ER_AU_INVALID_PASSWORD" : code == ER_INACCESSIBLE_IP ? "ER_INACCESSIBLE_IP"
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
	// a request the request table gives a DBA client alone (checkdb: BO_CHECK_DBCONSISTENCY; statdump would read the
	// request workers' statistics, and a server booted without its network layer has no workers), one on files its
	// tool names, one for any user (tranlist: LOG_GETPACK_TRANTB)
	m_utility = yes (in, "reqFiles") ? "unloaddb" : yes (in, "reqDba") ? "checkdb" : "tranlist";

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
	const std::string url = client_type == DB_CLIENT_TYPE_CSQL || ctype == "copier" ? "thin_csql" : "thin_util:" + m_utility;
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
	    const int reason = value.size () >= 4 ? *(const int32_t *) value.data () : 0;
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
	    // the schema of the whole database as a member of the DBA group, into the test's directory (unloaddb_thin:
	    // UNLD_REQ_SCHEMA_ONLY | UNLD_REQ_AS_DBA | UNLD_REQ_HAS_OUTPUT_PATH)
	    const int ints[CAS_CSQL_UTILITY_INT_ARGS] = { 0x0008 | 0x0200 | 0x1000, 0, 100, 1024, 100, -1, 0 | (1 << 8), 0 };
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
	(void) in;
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
}

TEST (MasterAdoptPath, Follow)
{
  model_path::path p = model_path::load (g_path_file);
  ASSERT_FALSE (p.steps.empty ()) << g_path_file;
  signal (SIGPIPE, SIG_IGN);
  ASSERT_NO_FATAL_FAILURE (boot ());
  model_path::scheduler::instance ().install ();
  unit_test_set_step_hook (&on_step);

  std::string why;
  std::size_t followed;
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
    };
    if (p.cfg.compare (0, 11, "RemoteAdmit") == 0)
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
  (void) xboot_shutdown_server (g_boot_thread, ER_THREAD_FINAL);

  if (p.is_mutant () || p.expect.compare (0, 6, "reject") == 0)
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
  return RUN_ALL_TESTS ();
}
