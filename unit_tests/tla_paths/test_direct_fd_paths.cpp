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
 * test_direct_fd_paths.cpp - a local tool's DIRECT_CONNECT, its descriptor and the server's stop, driven along the
 *                            paths of DirectConnectFd
 *
 * The spec (tooling repository docs/tla/CBRD-27430-B5, DirectConnectFd.tla) and its refinement map (MAP.md) describe
 * who owns the descriptor of a local tool's connection to the server's adoption socket: the channel until the commit
 * hands it to the session, the session until it closes it after leaving the registry, against the server's stop.
 * A path file is a TLC counterexample of one cfg. This test boots the server in-process on a database of its own,
 * starts the adoption manager and runs:
 *   acc, the manager's accept thread, parked at adopt.accept.wait: Accept is the tool's connect to the adoption
 *      socket and one turn of the thread (the channel's thread starts);
 *   ch<c>, the channel thread of connection c: DIRECT_CONNECT to adopt.direct.prepped (DirectPrep), a refused one or
 *      the undo of a prepared one to adopt.chan.closed (DirectRejectEarly; DirectAbortPrep, by the choice
 *      adopt.direct.refuse before the stop), adopt.direct.committed (DirectCommit), adopt.chan.closed after the
 *      handover (ChannelExitAfterTransfer);
 *   s<c>, the session thread of connection c: the tool leaves, the session leaves the registry (SessUnregister, to
 *      adopt.finish.erased and the direct branch, adopt.finish.direct) and signs off and closes the descriptor
 *      (SessFinishClose, to drv.sess.closed);
 *   k, cubconn::adoption::stop (), at the sites adopt.stop.*.
 * The kernel numbers a descriptor; the test reads the number the accept thread got off the manager
 * (bridge_adoption_peek) and keeps it for the model's descriptor. After every step the code's state is compared with
 * the model's: which descriptors are open (fdOpen), whether a channel or a registered session holds each one, the
 * registry's size (inReg), the connection seats (connTaken), the sign-offs inside the manager (finishers), where the
 * stop is (stopPhase), and whether a direct session's end went to a broker (directSessEnd).
 *   - a witness path, or a recorded run's path, must be followed state by state;
 *   - a mutant path must be left by the code before the end. The same test fails on a build with the defect planted.
 */

#include "model_path.hpp"

#include "adoption.hpp"
#include "boot_sr.h"
#include "connection_defs.h"
#include "connection_globals.h"
#include "critical_section.h"
#include "db_client_type.hpp"
#include "environment_variable.h"
#include "error_manager.h"
#include "message_catalog.h"
#include "system_parameter.h"
#include "thread_entry.hpp"
#include "thread_manager.hpp"
#include "tz_support.h"

#include "gtest/gtest.h"

#include <fcntl.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <atomic>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>

extern void bridge_net_server_init (void);

namespace
{
  std::string g_path_file;
  THREAD_ENTRY *g_boot_thread = nullptr;
  constexpr const char *IDLE = model_path::scheduler::IDLE;

  const char *database ()
  {
    const char *name = getenv ("DIRECT_FD_PATHS_DB");
    return name != nullptr ? name : "dfpdb";
  }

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
    prm_set_bool_value (PRM_ID_CALL_STACK_DUMP_ON_ERROR, false);
    prm_set_integer_list_value (PRM_ID_CALL_STACK_DUMP_ACTIVATION, NULL);
  }

  // the names the driver has ready for the next channel thread and the next session thread of the engine
  std::mutex g_names_mutex;
  std::deque<std::string> g_channel_names, g_session_names;
  bool g_accept_named = false;
  // the stop freed the manager: a session's end parks after its seat is freed, before its sign-off
  std::atomic<bool> g_freed (false);

  bool parks (const std::string &name, const char *site)
  {
    static const std::set<std::string> channel =
    {
      "adopt.chan.start", "adopt.direct.prepped", "adopt.direct.committed", "adopt.chan.closed"
    };
    static const std::set<std::string> session =
    {
      "drv.sess.start", "adopt.finish.erased", "adopt.finish.direct", "adopt.finish.picked", "adopt.finish.done",
      "drv.sess.closed"
    };
    if (name == "acc")
      {
	return strcmp (site, "adopt.accept.wait") == 0;
      }
    if (name == "k")
      {
	// the stop's later rounds (#716) are no step of this spec: its stop shuts the registry once and waits
	return strncmp (site, "adopt.stop.", 11) == 0 && strcmp (site, "adopt.stop.round") != 0;
      }
    if (name.compare (0, 2, "ch") == 0)
      {
	return channel.count (site) != 0;
      }
    if (name[0] == 's')
      {
	return session.count (site) != 0 || (g_freed.load () && strcmp (site, "drv.sess.deact") == 0);
      }
    return false;
  }

  void on_step (const char *site)
  {
    model_path::scheduler &s = model_path::scheduler::instance ();
    // a session thread comes from the pool (#672): at the start of its next session it takes the name of that one
    if (model_path::scheduler::current ().empty () || strcmp (site, "drv.sess.start") == 0)
      {
	std::string name;
	{
	  std::lock_guard<std::mutex> lock (g_names_mutex);
	  std::deque<std::string> *names = strcmp (site, "adopt.chan.start") == 0 ? &g_channel_names
					   : strcmp (site, "drv.sess.start") == 0 ? &g_session_names : nullptr;
	  if (names != nullptr && !names->empty ())
	    {
	      name = names->front ();
	      names->pop_front ();
	    }
	  else if (strcmp (site, "adopt.accept.wait") == 0 && !g_accept_named)
	    {
	      g_accept_named = true;
	      name = "acc";
	    }
	}
	if (name.empty () && model_path::scheduler::current ().empty ())
	  {
	    return;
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

  bool send_frame (int fd, cubconn::adoption::msg_op op, const void *body, std::size_t length)
  {
    cubconn::adoption::msg_header header;
    header.magic = cubconn::adoption::PROTO_MAGIC;
    header.op = (unsigned int) op;
    header.length = (unsigned int) length;
    return send (fd, &header, sizeof (header), MSG_NOSIGNAL) == (ssize_t) sizeof (header)
	   && (length == 0 || send (fd, body, length, MSG_NOSIGNAL) == (ssize_t) length);
  }

  // a csql's DIRECT_CONNECT for the test's database, or for another (the server refuses it early)
  bool send_direct_connect (int fd, bool right_database)
  {
    cubconn::adoption::direct_connect_body body;
    memset (&body, 0, sizeof (body));
    body.client_type = (unsigned char) DB_CLIENT_TYPE_CSQL;
    memcpy (body.driver_header, "CUBRK", 5);
    body.driver_header[5] = 1;	// CAS_CLIENT_CCI
    body.driver_header[6] = 0x40 | 12;	// CAS_PROTO_INDICATOR | a protocol version
    strncpy (body.db_info, right_database ? database () : "nosuchdb", 31);
    strncpy (body.db_info + 32, "public", 31);
    return send_frame (fd, cubconn::adoption::msg_op::DIRECT_CONNECT, &body, sizeof (body));
  }

  class direct_fd_driver
  {
    public:
      explicit direct_fd_driver (const model_path::path &p)
	: m_path (p)
	, m_nc (std::stoi (p.constant ("NC")))
	, m_nf (std::stoi (p.constant ("NF")))
	, m_k (new model_path::actor ("k"))
      {
	m_tool.assign (m_nc + 1, -1);
	m_fd_of_conn.assign (m_nc + 1, -1);
	m_code_fd.assign (m_nf + 1, -1);
	m_ch_site.assign (m_nc + 1, "");
	m_sess_site.assign (m_nc + 1, "");
	m_k->post ([this] { m_k_entry = claim_server_entry (); });
	m_seat_base = seats ();
	model_path::scheduler::instance ().set_choice ([this] (const std::string &choice, const void *, bool computed)
	{
	  return choice == "adopt.direct.refuse" ? m_refuse || computed : computed;
	});
	m_ok = cubconn::adoption::start (database ()) == NO_ERROR
	       && model_path::scheduler::instance ().site_of ("acc") == "adopt.accept.wait";
      }

      ~direct_fd_driver ()
      {
	model_path::scheduler::instance ().set_choice (nullptr);
	model_path::scheduler::instance ().uninstall ();
	for (int c = 1; c <= m_nc; c++)
	  {
	    shut (m_tool[c]);
	  }
	m_k.reset ();
	if (!m_freed)
	  {
	    cubconn::adoption::stop ();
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
	    why = " the adoption manager or its accept thread could not be set up";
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

    private:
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

      static int seats ()
      {
	int total = 0;
	for (int i = 0; i < css_Conn_rules_size; i++)
	  {
	    total += css_Conn_rules[i].num_curr_conn;
	  }
	return total;
      }

      static std::string ch (int c)
      {
	return "ch" + std::to_string (c);
      }

      static std::string se (int c)
      {
	return "s" + std::to_string (c);
      }

      static std::string el (const std::map<std::string, std::string> &state, const char *name, int c)
      {
	const std::vector<std::string> parts = model_path::split (state.at (name), ':');
	return (int) parts.size () >= c ? parts[c - 1] : std::string ();
      }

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

      bool channel_to (int c, const char *until, const char *what, std::string &why)
      {
	m_ch_site[c] = sched ().advance (ch (c));
	if (m_ch_site[c] != until)
	  {
	    why = " the channel of connection " + std::to_string (c) + " went to " + (m_ch_site[c].empty () ? "no site" : m_ch_site[c])
		  + " to " + what + ", not to " + until;
	    return false;
	  }
	return true;
      }

      bool session_to (int c, const char *until, const char *what, std::string &why)
      {
	m_sess_site[c] = sched ().advance (se (c), std::chrono::seconds (10));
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
	m_k_site = sched ().advance ("k");
	if (m_k_site != until)
	  {
	    why = " the stop went to " + (m_k_site.empty () ? std::string ("no site") : m_k_site) + ", not to " + until;
	    return false;
	  }
	return true;
      }

      // the descriptor a channel holds now that no descriptor the test knows is: the one the accept thread got
      int accepted_fd () const
      {
	std::set<int> known;
	for (int c = 1; c <= m_nc; c++)
	  {
	    known.insert (m_fd_of_conn[c]);
	  }
	for (int fd = 3; fd < 4096; fd++)
	  {
	    bool channel = false, session = false, direct = false;
	    int registered, finishers;
	    if (fcntl (fd, F_GETFD) != -1
		&& cubconn::adoption::bridge_adoption_peek (fd, &channel, &session, &direct, &registered, &finishers) && channel
		&& (known.count (fd) == 0 || m_closed.count (fd) != 0))
	      {
		return fd;
	      }
	  }
	return -1;
      }

      // the tool reads the server's HANDOFF_REJECT and leaves
      bool tool_refused (int c, std::string &why)
      {
	struct timeval limit = { 5, 0 };
	(void) setsockopt (m_tool[c], SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof (limit));
	cubconn::adoption::msg_header header;
	// a prepared session's channel sent DIRECT_ACCEPT before it refused
	for (int frames = 0; frames < 3; frames++)
	  {
	    if (recv (m_tool[c], &header, sizeof (header), MSG_WAITALL) != (ssize_t) sizeof (header))
	      {
		break;
	      }
	    std::string body (header.length, '\0');
	    if (header.length > 0 && recv (m_tool[c], &body[0], header.length, MSG_WAITALL) != (ssize_t) header.length)
	      {
		break;
	      }
	    if (header.op == (unsigned int) cubconn::adoption::msg_op::HANDOFF_REJECT)
	      {
		(void) shutdown (m_tool[c], SHUT_RDWR);
		return true;
	      }
	  }
	why = " the tool of connection " + std::to_string (c) + " got no HANDOFF_REJECT";
	return false;
      }

      bool take (std::size_t i, std::string &why)
      {
	const std::string &action = m_path.steps[i].action;
	const std::map<std::string, std::string> &to = m_path.steps[i].state;

	if (action == "Accept")
	  {
	    const int c = changed (i, "chState");
	    const int f = std::stoi (el (to, "chFd", c));
	    const char *tmp = envvar_get ("TMP");
	    const std::string path = std::string (tmp != nullptr && tmp[0] != '\0' ? tmp : "/tmp") + "/" + envvar_prefix ()
				     + "_adopt_" + database ();
	    struct sockaddr_un addr;
	    memset (&addr, 0, sizeof (addr));
	    addr.sun_family = AF_UNIX;
	    strncpy (addr.sun_path, path.c_str (), sizeof (addr.sun_path) - 1);
	    m_tool[c] = socket (AF_UNIX, SOCK_STREAM, 0);
	    if (m_tool[c] < 0 || ::connect (m_tool[c], (struct sockaddr *) &addr, sizeof (addr)) != 0)
	      {
		why = " the tool could not connect to " + path;
		return false;
	      }
	    {
	      std::lock_guard<std::mutex> lock (g_names_mutex);
	      g_channel_names.push_back (ch (c));
	    }
	    // one turn of the accept thread: the accept, the channel's thread; then it waits again
	    if (sched ().advance ("acc") != "adopt.accept.wait")
	      {
		why = " the accept thread did not come back to its wait";
		return false;
	      }
	    m_ch_site[c] = sched ().site_of (ch (c));
	    if (m_ch_site[c] != "adopt.chan.start")
	      {
		why = " no channel thread started for connection " + std::to_string (c);
		return false;
	      }
	    const int fd = accepted_fd ();
	    if (fd < 0)
	      {
		why = " no channel holds a new descriptor";
		return false;
	      }
	    m_closed.erase (fd);
	    m_fd_of_conn[c] = fd;
	    m_code_fd[f] = fd;
	    return true;
	  }
	if (action == "DirectRejectEarly")
	  {
	    // the server refuses the tool (HANDOFF_REJECT); the tool, refused, leaves, and the channel ends
	    const int c = changed (i, "chState");
	    if (!send_direct_connect (m_tool[c], false))
	      {
		why = " the tool could not send its first frame";
		return false;
	      }
	    (void) sched ().advance (ch (c), std::chrono::milliseconds (300));	// the refusal; the channel reads on
	    if (!tool_refused (c, why))
	      {
		return false;
	      }
	    m_ch_site[c] = sched ().site_of (ch (c));
	    if (m_ch_site[c] != "adopt.chan.closed")
	      {
		why = " the channel of connection " + std::to_string (c) + " did not end after the refusal";
		return false;
	      }
	    m_closed.insert (m_fd_of_conn[c]);
	    (void) sched ().advance (ch (c), std::chrono::milliseconds (100));
	    return true;
	  }
	if (action == "DirectPrep")
	  {
	    const int c = changed (i, "chState");
	    {
	      std::lock_guard<std::mutex> lock (g_names_mutex);
	      g_session_names.push_back (se (c));
	    }
	    if (!send_direct_connect (m_tool[c], true))
	      {
		why = " the tool could not send its first frame";
		return false;
	      }
	    return channel_to (c, "adopt.direct.prepped", "prepare the session", why);
	  }
	if (action == "DirectAbortPrep")
	  {
	    const int c = changed (i, "chState");
	    m_refuse = true;
	    std::string got = sched ().advance (ch (c), std::chrono::milliseconds (300));
	    m_refuse = false;
	    if (!got.empty () || !tool_refused (c, why))
	      {
		why = why.empty () ? " the channel of connection " + std::to_string (c) + " went to " + got + " to undo the session start" : why;
		return false;
	      }
	    const bool ok = (m_ch_site[c] = sched ().site_of (ch (c))) == "adopt.chan.closed"
			    || (why = " the channel of connection " + std::to_string (c) + " did not end after the refusal", false);
	    if (!ok)
	      {
		return false;
	      }
	    m_closed.insert (m_fd_of_conn[c]);
	    (void) sched ().advance (ch (c), std::chrono::milliseconds (100));
	    return true;
	  }
	if (action == "DirectCommit")
	  {
	    const int c = changed (i, "chState");
	    if (!channel_to (c, "adopt.direct.committed", "hand the descriptor to the session", why))
	      {
		return false;
	      }
	    m_sess_site[c] = sched ().site_of (se (c));
	    if (m_sess_site[c] != "drv.sess.start")
	      {
		why = " the session thread of connection " + std::to_string (c) + " did not start";
		return false;
	      }
	    return true;
	  }
	if (action == "ChannelExitAfterTransfer")
	  {
	    const int c = changed (i, "chState");
	    if (!channel_to (c, "adopt.chan.closed", "end after the handover", why))
	      {
		return false;
	      }
	    (void) sched ().advance (ch (c), std::chrono::milliseconds (100));
	    return true;
	  }
	if (action == "SessUnregister")
	  {
	    // the tool leaves: the session's login ends, it leaves the registry; a direct session's end goes to no broker
	    const int c = changed (i, "sessState");
	    (void) shutdown (m_tool[c], SHUT_RDWR);
	    if (m_freed)
	      {
		// the stop freed the manager (a session registered after it drained, planted): the session has freed
		// its seat and signs off next (registry_session_finished) against the freed manager
		return session_to (c, "drv.sess.deact", "sign off with the manager freed", why);
	      }
	    if (!session_to (c, "adopt.finish.erased", "leave the registry", why))
	      {
		return false;
	      }
	    m_sess_site[c] = sched ().advance (se (c));
	    m_session_end = m_session_end || m_sess_site[c] == "adopt.finish.picked";
	    return m_sess_site[c] == "adopt.finish.direct" || m_sess_site[c] == "adopt.finish.picked"
		   || (why = " the session went to " + m_sess_site[c] + " after leaving the registry", false);
	  }
	if (action == "SessFinishClose")
	  {
	    const int c = changed (i, "sessState");
	    std::string site = sched ().advance (se (c), std::chrono::seconds (10));
	    for (int hop = 0; hop < 3 && site != "drv.sess.closed" && !site.empty (); hop++)
	      {
		site = sched ().advance (se (c), std::chrono::seconds (10));
	      }
	    if (site != "drv.sess.closed")
	      {
		why = " the session of connection " + std::to_string (c) + " went to " + site + ", not to drv.sess.closed";
		return false;
	      }
	    m_closed.insert (m_fd_of_conn[c]);
	    (void) sched ().advance (se (c), std::chrono::milliseconds (100));
	    return true;
	  }
	if (action == "StopBegin")
	  {
	    // the stop joins the accept thread, which the test keeps at its wait: it goes on, to the closed socket
	    (void) sched ().advance ("acc", std::chrono::milliseconds (0));
	    m_k_site = m_k->post ([] { cubconn::adoption::stop (); });
	    return m_k_site == "adopt.stop.begun" || (why = " the stop did not begin", false);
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
	if (action == "StopJoinChannels")
	  {
	    std::string site = sched ().advance ("k");
	    for (int hop = 0; hop < 2 && site != IDLE && !site.empty (); hop++)
	      {
		site = sched ().advance ("k");
	      }
	    if (site != IDLE)
	      {
		why = " the stop went to " + site + ", not to its end";
		return false;
	      }
	    m_freed = true;
	    g_freed.store (true);
	    return true;
	  }
	why = " no driver step for action " + action;
	return false;
      }

      bool differ (const std::string &name, const std::string &code, const std::string &model, std::string &why)
      {
	if (code != model)
	  {
	    why = " " + name + " is " + code + " in the code, " + model + " in the model";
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
	auto phase = phase_of.find (m_k_site);
	if (differ ("stopPhase", m_freed ? "freed" : phase != phase_of.end () ? phase->second : "run",
		    model.at ("stopPhase"), why))
	  {
	    return false;
	  }
	int registered = 0, finishers = 0, in_reg = 0, taken = 0;
	for (int f = 1; f <= m_nf; f++)
	  {
	    const int fd = m_code_fd[f];
	    const bool open = fd >= 0 && m_closed.count (fd) == 0 && fcntl (fd, F_GETFD) != -1;
	    const std::string fs = std::to_string (f);
	    if (differ ("fdOpen[" + fs + "]", open ? "TRUE" : "FALSE", el (model, "fdOpen", f), why))
	      {
		return false;
	      }
	    bool model_channel = false, model_session = false;
	    for (int c = 1; c <= m_nc; c++)
	      {
		model_channel = model_channel || el (model, "chFd", c) == fs;
		model_session = model_session || (el (model, "sessFd", c) == fs && el (model, "inReg", c) == "TRUE");
	      }
	    bool channel = false, session = false, direct = false;
	    if (!m_freed && fd >= 0
		&& cubconn::adoption::bridge_adoption_peek (fd, &channel, &session, &direct, &registered, &finishers)
		&& (differ ("a channel holds descriptor " + fs, channel ? "TRUE" : "FALSE", model_channel ? "TRUE" : "FALSE", why)
		    || differ ("a registered session holds descriptor " + fs, session ? "TRUE" : "FALSE",
			       model_session ? "TRUE" : "FALSE", why)))
	      {
		return false;
	      }
	  }
	for (int c = 1; c <= m_nc; c++)
	  {
	    in_reg += el (model, "inReg", c) == "TRUE";
	    taken += el (model, "connTaken", c) == "TRUE";
	  }
	if (!m_freed && m_code_fd[1] < 0)
	  {
	    bool channel, session, direct;
	    (void) cubconn::adoption::bridge_adoption_peek (-1, &channel, &session, &direct, &registered, &finishers);
	  }
	if (!m_freed && (differ ("the registry's size", std::to_string (registered), std::to_string (in_reg), why)
			 || differ ("finishers", std::to_string (finishers), model.at ("finishers"), why)))
	  {
	    return false;
	  }
	return !differ ("the seats held (connTaken)", std::to_string (seats () - m_seat_base), std::to_string (taken), why)
	       && !differ ("directSessEnd", m_session_end ? "TRUE" : "FALSE", model.at ("directSessEnd"), why);
      }

      const model_path::path &m_path;
      const int m_nc, m_nf;
      std::unique_ptr<model_path::actor> m_k;
      THREAD_ENTRY *m_k_entry = nullptr;
      bool m_ok = false;
      int m_seat_base = 0;
      std::vector<int> m_tool;	// the tool's end of each connection
      std::vector<int> m_fd_of_conn;	// the server's descriptor of each connection
      std::vector<int> m_code_fd;	// the model's descriptor number -> the server's descriptor it stands for
      std::set<int> m_closed;	// descriptors the code closed (their number may be the kernel's again)
      std::vector<std::string> m_ch_site, m_sess_site;
      std::string m_k_site = IDLE;
      bool m_freed = false;
      bool m_refuse = false;
      bool m_session_end = false;
  };
}

TEST (DirectConnectFdPath, Follow)
{
  model_path::path p = model_path::load (g_path_file);
  ASSERT_FALSE (p.steps.empty ()) << g_path_file;
  signal (SIGPIPE, SIG_IGN);
  ASSERT_NO_FATAL_FAILURE (boot ());
  model_path::scheduler::instance ().install ();
  unit_test_set_step_hook (&on_step);

  std::string why;
  std::size_t followed;
  {
    direct_fd_driver d (p);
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
      std::cerr << "usage: test_direct_fd_paths <path file>" << std::endl;
      return 2;
    }
  g_path_file = argv[1];
  // the adoption socket of this test's server, away from every other server of the host
  const char *dbs = getenv ("CUBRID_DATABASES");
  static std::string tmp = std::string (dbs != nullptr ? dbs : ".") + "/t";
  (void) mkdir (tmp.c_str (), 0700);
  setenv ("CUBRID_TMP", tmp.c_str (), 1);
  return RUN_ALL_TESTS ();
}
