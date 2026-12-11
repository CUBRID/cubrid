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
#include "message_catalog.h"
#include "system_parameter.h"
#include "tcp.h"
#include "thread_entry.hpp"
#include "thread_manager.hpp"
#include "tz_support.h"

#include "gtest/gtest.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cstring>
#include <deque>
#include <memory>
#include <mutex>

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
	struct sockaddr_in addr;
	socklen_t len = sizeof (addr);
	int on = 1;

	m_tool.assign (m_nc + 1, -1);
	m_master.assign (m_nc + 1, -1);
	m_flight.assign (m_nc + 1, -1);
	m_site.assign (m_nc + 1, "");
	m_sess_site.assign (m_nc + 1, "");
	m_fd_of.assign (m_nc + 1, 0);
	// the connector's thread is a thread of the server
	m_k->post ([this]
	{
	  m_k_entry = cubthread::get_manager ()->claim_entry ();
	  m_k_entry->register_id ();
	  m_k_entry->type = TT_SERVER;
	  m_k_entry->tran_index = NULL_TRAN_INDEX;
	  m_k_entry->m_status = cubthread::entry::status::TS_RUN;
	  m_k_entry->shutdown = false;
	  m_k_entry->get_error_context ().register_thread_local ();
	});
	m_seat_base = seats ();
	m_ok = cubconn::adoption::start (database ()) == NO_ERROR;
	m_listen = socket (AF_INET, SOCK_STREAM, 0);
	(void) setsockopt (m_listen, SOL_SOCKET, SO_REUSEADDR, &on, sizeof (on));
	memset (&addr, 0, sizeof (addr));
	addr.sin_family = AF_INET;
	addr.sin_addr.s_addr = htonl (INADDR_LOOPBACK);
	m_ok = m_ok && bind (m_listen, (struct sockaddr *) &addr, sizeof (addr)) == 0 && listen (m_listen, 8) == 0
	       && getsockname (m_listen, (struct sockaddr *) &addr, &len) == 0;
	m_port = ntohs (addr.sin_port);
	m_ok = m_ok && link_up ();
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

      // the first frame of a tool: a DIRECT_CONNECT of a csql for the test's database
      bool send_direct_connect (int c)
      {
	cubconn::adoption::msg_header header;
	cubconn::adoption::direct_connect_body body;
	memset (&body, 0, sizeof (body));
	header.magic = cubconn::adoption::PROTO_MAGIC;
	header.op = (unsigned int) cubconn::adoption::msg_op::DIRECT_CONNECT;
	header.length = (unsigned int) sizeof (body);
	body.client_type = (unsigned char) DB_CLIENT_TYPE_CSQL;
	memcpy (body.driver_header, "CUBRK", 5);
	body.driver_header[5] = 1;	// CAS_CLIENT_CCI
	body.driver_header[6] = 0x40 | 12;	// CAS_PROTO_INDICATOR | a protocol version
	strncpy (body.db_info, database (), 31);
	strncpy (body.db_info + 32, "public", 31);
	return send (m_tool[c], &header, sizeof (header), MSG_NOSIGNAL) == (ssize_t) sizeof (header)
	       && send (m_tool[c], &body, sizeof (body), MSG_NOSIGNAL) == (ssize_t) sizeof (body);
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
	    struct sockaddr_in addr;
	    memset (&addr, 0, sizeof (addr));
	    addr.sin_family = AF_INET;
	    addr.sin_addr.s_addr = htonl (INADDR_LOOPBACK);
	    addr.sin_port = htons ((unsigned short) m_port);
	    m_tool[c] = socket (AF_INET, SOCK_STREAM, 0);
	    if (connect (m_tool[c], (struct sockaddr *) &addr, sizeof (addr)) != 0
		|| (m_master[c] = accept (m_listen, NULL, NULL)) < 0)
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
	    const std::string site = m_k->post ([this, f, refuse, &got]
	    {
	      // as request_new_client: the request word, the descriptor, then the adoption
	      unsigned int request;
	      unsigned short rid;
	      if (recv (m_link_server, &request, sizeof (request), MSG_WAITALL) != (ssize_t) sizeof (request))
		{
		  return;
		}
	      int fd = css_open_new_socket_from_master (m_link_server, &rid);
	      if (fd < 0)
		{
		  return;
		}
	      if (!refuse)
		{
		  // the kernel gave the descriptor a number; the model chose f
		  (void) dup2 (fd, number (f));
		  close (fd);
		  fd = number (f);
		}
	      got = fd;
	      cubconn::adoption::adopt_remote (fd, refuse ? cubconn::adoption::reject_reason::INACCESSIBLE_IP
					       : (cubconn::adoption::reject_reason) 0);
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
	    if (!send_direct_connect (c))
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
	if (action == "Commit")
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
	if (action == "SessUnregister" || action == "SessCloseEarly")
	  {
	    // the tool leaves: the session's login or its wait for a request ends
	    const int c = changed (i, "ss");
	    bool channel, session, direct;
	    int registered, finishers;
	    (void) cubconn::adoption::bridge_adoption_peek (number (m_fd_of[c]), &channel, &session, &direct, &registered,
		&finishers);
	    (void) shutdown (m_tool[c], SHUT_RDWR);
	    if (action == "SessCloseEarly")
	      {
		return session_to (c, "drv.sess.closed", "close its descriptor before it leaves the registry", why);
	      }
	    m_session_end = m_session_end || (session && !direct);
	    return session_to (c, "adopt.finish.erased", "leave the registry", why);
	  }
	if (action == "SessUnregLate")
	  {
	    const int c = changed (i, "ss");
	    if (!session_to (c, "adopt.finish.erased", "leave the registry", why)
		|| !session_to (c, "adopt.finish.done", "sign off", why))
	      {
		return false;
	      }
	    release (se (c));
	    return true;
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
					: ss == "off" ? "adopt.finish.done" : ss == "closed" ? "drv.sess.closed" : "";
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
    master_adopt_driver d (p);
    followed = d.follow (why);
    std::string inv;
    holds = d.invariants_hold (inv);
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
