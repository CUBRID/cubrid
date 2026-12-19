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
 * test_ha_master_paths.cpp - cub_master's side of the HA thread groups, driven along the paths of HaGroupImpl
 *
 * The spec (tooling repository docs/tla/CBRD-27430-U3, HaGroupImpl.tla) and its refinement map (MAP.md) describe
 * cub_master's entries of the HA thread groups and the server that runs them. This binary links cub_master's own code
 * (master_heartbeat.c and what it calls) and drives it as cub_master does: a user's start and stop
 * (hb_start_util_process, hb_deregister_by_args), a notice the server sends (hb_resource_receive_group_notice), the
 * server's connection closing (hb_cleanup_conn_and_start_process) and the resource jobs (the restart, the confirm of
 * a deregistration and its last step, the SIGKILL of the server), each run as the job worker runs it.
 * The server is the test: its end of a socketpair is the connection the server registered on, where it reads
 * cub_master's requests and writes the notices the path says it sends; its pid is a child of the test that the last
 * step of a deregistration kills. The server's own steps are marks here (test_ha_group_paths drives them).
 * After every step the entries (ent) and the requests on the connection (toSrv) are compared with the model's.
 */

#include "model_path.hpp"

#include "client_support.h"
#include "connection_cl.h"
#include "error_manager.h"
#include "heartbeat.h"
#include "master_heartbeat.h"
#include "message_catalog.h"
#include "system_parameter.h"

#include "gtest/gtest.h"

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cstring>
#include <deque>
#include <set>

// master_heartbeat.c, under CUBRID_UNIT_TEST_ENABLED
extern int bridge_hb_group_master_init (void);
extern int bridge_hb_group_server_registered (CSS_CONN_ENTRY *conn, int server_pid, const char *server_args);
extern int bridge_hb_proc_state (const char *args);
extern bool bridge_hb_run_resource_job (unsigned int job_type, const char *args);
extern bool bridge_hb_resource_job_queued (unsigned int job_type, const char *args);

namespace
{
  std::string g_path_file;
  const char *DB = "hapathsdb";

  // the type of each message of a sequence the path flattens ("{'t': 'start', 'n': 1}:{...}")
  std::vector<std::string> fields (const std::string &seq, const char *field)
  {
    std::vector<std::string> out;
    const std::string key = std::string ("'") + field + "': '";
    for (std::size_t at = seq.find (key); at != std::string::npos; at = seq.find (key, at + 1))
      {
	const std::size_t b = at + key.size ();
	out.push_back (seq.substr (b, seq.find ('\'', b) - b));
      }
    return out;
  }

  std::string joined (const std::deque<std::string> &q)
  {
    std::string out;
    for (const std::string &e : q)
      {
	out += (out.empty () ? "" : ",") + e;
      }
    return out;
  }

  class master_driver
  {
    public:
      explicit master_driver (const model_path::path &p) : m_path (p)
      {
	const bool twin = p.consts.find ("KeyTwin") != std::string::npos;
	std::string v = p.constant ("Groups");
	int k = 0;
	for (std::string g : model_path::split (v.substr (1, v.size () - 2), ','))
	  {
	    g.erase (0, g.find_first_not_of (" \""));
	    g.erase (g.find_last_not_of (" \"") + 1);
	    m_args[g] = std::string ("cub_admin copylogdb -L /nonexistent/") + DB + "_paths/" + (twin ? std::string ("k") : g)
			+ " -m " + (twin && k++ > 0 ? "async" : "sync") + " " + DB + "@peerhost";
	    m_group_of[m_args[g]] = g;
	  }
	m_ok = bridge_hb_group_master_init () == NO_ERROR;
	model_path::scheduler::instance ().set_choice ([this] (const std::string &choice, const void *, bool computed)
	{
	  // the restart's delay is over; the confirm retries of a deregistration are used up only at its last step
	  return choice == "hbgroup.restart_delayed" ? false : choice == "hbgroup.dereg_given_up" ? m_give_up : computed;
	});
      }

      ~master_driver ()
      {
	server_ends ();
	drop_conn ();
      }

      std::size_t follow (std::string &why)
      {
	const bool states = m_path.expect.compare (0, 6, "reject") != 0;
	const bool trace = getenv ("MODEL_PATH_TRACE") != NULL;
	std::size_t i;
	if (!m_ok)
	  {
	    why = " cub_master's resource table could not be made";
	    return 0;
	  }
	for (i = 1; i < m_path.steps.size (); i++)
	  {
	    if (trace)
	      {
		std::cerr << "step " << m_path.steps[i].n << " " << m_path.steps[i].action << " " << m_path.steps[i].who ()
			  << std::endl;
	      }
	    // a reject whose event's outcome was changed ends at that event: its state is the outcome the code must not reach
	    const bool flipped = !states && i + 1 == m_path.steps.size ()
				 && m_path.expect.find (" changed to ") != std::string::npos;
	    if (!take (i, why) || ((states || flipped) && !compare (m_path.steps[i].state, why)))
	      {
		return i;
	      }
	  }
	// a lasso that ends in stuttering: the fair steps of cub_master (its resource jobs) must not move the code
	if (m_path.loop_to > 0 && m_path.lasso_end == m_path.steps.size () && moves_on_stutter (why))
	  {
	    return i - 1;
	  }
	return i;
      }

    private:
      // the server of the database: a process (a child that waits) on its end of the connection
      bool server_starts (std::string &why)
      {
	int fds[2];
	if (socketpair (AF_UNIX, SOCK_STREAM, 0, fds) != 0)
	  {
	    why = " no socketpair";
	    return false;
	  }
	m_pid = fork ();
	if (m_pid == 0)
	  {
	    while (true)
	      {
		pause ();
	      }
	  }
	m_server_fd = fds[1];
	m_conn = __gv_cvar.css_make_conn (fds[0]);
	const std::string server_args = std::string ("cub_server ") + DB;
	if (m_pid < 0 || m_conn == NULL || bridge_hb_group_server_registered (m_conn, m_pid, server_args.c_str ()) != NO_ERROR)
	  {
	    why = " the server could not register";
	    return false;
	  }
	return true;
      }

      // the server process ends: its connection closes with it (cub_master has not seen it yet)
      void server_ends ()
      {
	if (m_pid > 0)
	  {
	    kill (m_pid, SIGKILL);
	    (void) waitpid (m_pid, NULL, 0);
	    m_pid = -1;
	  }
	if (m_server_fd >= 0)
	  {
	    close (m_server_fd);
	    m_server_fd = -1;
	  }
	for (auto &kv : m_to_srv)
	  {
	    kv.second.clear ();	// what the server had not read is gone with it
	  }
      }

      // cub_master's end of the server's connection is closed (it saw it close, or cub_master itself ended)
      void drop_conn ()
      {
	if (m_conn != NULL)
	  {
	    __gv_cvar.css_free_conn (m_conn);
	    m_conn = NULL;
	  }
      }

      // the requests cub_master sent the server since the last look: start or stop, per group
      void drain ()
      {
	struct
	{
	  int request;
	  char args[HB_MAX_SZ_PROC_ARGS];
	} msg;
	while (m_server_fd >= 0)
	  {
	    struct pollfd p = { m_server_fd, POLLIN, 0 };
	    if (poll (&p, 1, 0) <= 0 || recv (m_server_fd, &msg, sizeof (msg), MSG_WAITALL) != (ssize_t) sizeof (msg))
	      {
		return;
	      }
	    msg.args[sizeof (msg.args) - 1] = '\0';
	    auto it = m_group_of.find (msg.args);
	    if (it != m_group_of.end ())
	      {
		m_to_srv[it->second].push_back (ntohl (msg.request) == SERVER_START_HA_GROUP ? "start" : "stop");
	      }
	  }
      }

      // the server sends a notice on its connection: it stays there for cub_master to read, also after the server died
      void send_notice (const std::string &g, const std::string &t)
      {
	HBP_GROUP_NOTICE n;
	memset (&n, 0, sizeof (n));
	n.started = htonl (t == "started" ? HB_GROUP_STARTED : t == "ended" ? HB_GROUP_ENDED : HB_GROUP_ENDED_FOR_GOOD);
	strncpy (n.args, m_args[g].c_str (), sizeof (n.args) - 1);
	if (m_server_fd >= 0)
	  {
	    (void) send (m_server_fd, &n, sizeof (n), MSG_NOSIGNAL);
	  }
      }

      bool take (std::size_t i, std::string &why)
      {
	const model_path::step &s = m_path.steps[i];
	const std::map<std::string, std::string> &from = m_path.steps[i - 1].state, &to = s.state;
	std::string action = s.action;
	// the group of the step: its actor in a model's path, its key in a recorded run's (whose actor is the process)
	const std::string g = m_args.count (s.actor) ? s.actor : s.keys.empty () ? std::string () : s.keys[0];
	char args[HB_MAX_SZ_PROC_ARGS];
	strncpy_bufsize (args, m_args.count (g) ? m_args.at (g).c_str () : "");

	if (action == "Hidden")
	  {
	    // a step the recorded run does not log: the end or the start of a process, named by what it changed
	    action = from.at ("mUp") != to.at ("mUp") ? (to.at ("mUp") == "TRUE" ? "MasterStart" : "MasterCrash")
		     : from.at ("srvUp") == to.at ("srvUp") ? "Unknown" : to.at ("srvUp") == "TRUE" ? "ServerStart"
		     : from.at ("stopping") == "TRUE" ? "ServerExit" : "ServerCrash";
	  }
	if (action == "UserStart")
	  {
	    (void) hb_start_util_process (args);
	    drain ();
	    return true;
	  }
	if (action == "UserStop")
	  {
	    hb_deregister_by_args (args);
	    drain ();
	    return true;
	  }
	if (action == "Restart" || action == "StopJob")
	  {
	    const unsigned int job = action == "Restart" ? HB_RJOB_PROC_START : HB_RJOB_PROC_DEREG;
	    if (!bridge_hb_run_resource_job (job, args))
	      {
		why = " no " + action + " job is queued for " + g;
		return false;
	      }
	    drain ();
	    return true;
	  }
	if (action == "MasterRecv")
	  {
	    const std::vector<std::string> wire = fields (from.at ("wire." + g), "t");
	    if (wire.empty () || m_conn == NULL)
	      {
		why = " no notice of the server for " + g + " is on the connection";
		return false;
	      }
	    hb_resource_receive_group_notice (m_conn);
	    return true;
	  }
	if (action == "MasterSeesServerGone")
	  {
	    hb_cleanup_conn_and_start_process (m_conn, m_conn != NULL ? m_conn->fd : INVALID_SOCKET);
	    drop_conn ();
	    return true;
	  }
	if (action == "MasterEscalate")
	  {
	    // the deregistration's job, then its confirm with the retries used up: SIGKILL to the server
	    (void) bridge_hb_run_resource_job (HB_RJOB_PROC_DEREG, args);
	    m_give_up = true;
	    const bool ran = bridge_hb_run_resource_job (HB_RJOB_CONFIRM_DEREG, args);
	    m_give_up = false;
	    int status = 0;
	    if (!ran || m_pid <= 0 || waitpid (m_pid, &status, 0) != m_pid || !WIFSIGNALED (status))
	      {
		why = " the last step of the deregistration did not kill the server";
		return false;
	      }
	    m_pid = -1;
	    server_ends ();
	    return true;
	  }
	if (action == "MasterCrash")
	  {
	    // cub_master's process ends: every entry and job with it; a new one starts with none
	    drop_conn ();
	    return bridge_hb_group_master_init () == NO_ERROR;
	  }
	if (action == "ServerRegister")
	  {
	    return server_starts (why);	// a server process registers once: a new one
	  }
	if (action == "ServerExit" || action == "ServerCrash")
	  {
	    server_ends ();
	    return true;
	  }
	if (action == "ServerRecv")
	  {
	    // the server reads the oldest request: it must be the one cub_master sent
	    const std::vector<std::string> model = fields (from.at ("toSrv." + g), "t");
	    if (m_to_srv[g].empty () || model.empty () || m_to_srv[g].front () != model[0])
	      {
		why = " the request on the connection for " + g + " is not the model's";
		return false;
	      }
	    m_to_srv[g].pop_front ();
	    return true;
	  }
	if (action == "QSend")
	  {
	    // the connector sends the oldest queued notice (the server's step; cub_master reads it at its MasterRecv)
	    const std::vector<std::string> gs = fields (from.at ("q"), "g"), ts = fields (from.at ("q"), "t");
	    if (gs.empty () || ts.empty ())
	      {
		why = " no notice is queued for the connector to send";
		return false;
	      }
	    if (from.at ("link") == "up")
	      {
		send_notice (gs[0], ts[0]);
	      }
	    return true;
	  }
	if (action == "MasterStart" || action == "ServerStart" || action == "ServerShutdown"
	    || action == "ServerSeesMasterGone" || action == "Next" || action == "GroupEnd" || action == "Unknown")
	  {
	    return true;	// the server's steps and the start of a process: marks
	  }
	why = " no driver step for action " + action;
	return false;
      }

      // the fair steps of cub_master a stuttering end leaves enabled: a queued restart, the last step of a
      // deregistration. The code must not take them: if it does, it leaves the model's stutter
      bool moves_on_stutter (std::string &why)
      {
	const std::map<std::string, std::string> &last = m_path.steps.back ().state;
	for (const auto &kv : m_args)
	  {
	    const std::string &g = kv.first;
	    char args[HB_MAX_SZ_PROC_ARGS];
	    strncpy_bufsize (args, kv.second.c_str ());
	    if (last.at ("ent." + g) == "dead" && bridge_hb_run_resource_job (HB_RJOB_PROC_START, args))
	      {
		drain ();
		if (bridge_hb_proc_state (args) != HB_PSTATE_DEAD)
		  {
		    why = " cub_master starts the dead entry " + g + " again (Restart)";
		    return true;
		  }
	      }
	    if (last.at ("ent." + g) == "dereg" && m_pid > 0)
	      {
		(void) bridge_hb_run_resource_job (HB_RJOB_PROC_DEREG, args);
		m_give_up = true;
		const bool ran = bridge_hb_run_resource_job (HB_RJOB_CONFIRM_DEREG, args);
		m_give_up = false;
		int status = 0;
		pid_t gone = 0;
		for (int k = 0; ran && k < 200 && (gone = waitpid (m_pid, &status, WNOHANG)) == 0; k++)
		  {
		    usleep (10 * 1000);
		  }
		if (ran && gone == m_pid)
		  {
		    m_pid = -1;
		    why = " cub_master kills the server of the deregistered entry " + g + " (MasterEscalate)";
		    return true;
		  }
	      }
	  }
	return false;
      }

      bool compare (const std::map<std::string, std::string> &model, std::string &why)
      {
	drain ();
	for (const auto &kv : m_args)
	  {
	    const std::string &g = kv.first;
	    const int st = bridge_hb_proc_state (kv.second.c_str ());
	    const std::string ent = st == -1 ? "none" : st == HB_PSTATE_DEAD ? "dead" : st == HB_PSTATE_DEREGISTERED ? "dereg"
				    : st == HB_PSTATE_STARTED || st == HB_PSTATE_NOT_REGISTERED ? "started" : "registered";
	    if (ent != model.at ("ent." + g))
	      {
		why = " ent." + g + " is " + ent + " in the code, " + model.at ("ent." + g) + " in the model";
		return false;
	      }
	    std::deque<std::string> msgs;
	    for (const std::string &t : fields (model.at ("toSrv." + g), "t"))
	      {
		msgs.push_back (t);
	      }
	    if (joined (msgs) != joined (m_to_srv[g]))
	      {
		why = " toSrv." + g + " is " + joined (m_to_srv[g]) + " in the code, " + joined (msgs) + " in the model";
		return false;
	      }
	  }
	return true;
      }

      const model_path::path &m_path;
      bool m_ok = false;
      bool m_give_up = false;
      pid_t m_pid = -1;
      int m_server_fd = -1;
      CSS_CONN_ENTRY *m_conn = NULL;
      std::map<std::string, std::string> m_args, m_group_of;
      std::map<std::string, std::deque<std::string>> m_to_srv;
  };
}

TEST (HaMasterPath, Follow)
{
  model_path::path p = model_path::load (g_path_file);
  ASSERT_FALSE (p.steps.empty ()) << g_path_file;
  ASSERT_EQ (er_init (NULL, ER_NEVER_EXIT), NO_ERROR);
  ASSERT_EQ (msgcat_init (), NO_ERROR);
  (void) sysprm_load_and_init (NULL, NULL, SYSPRM_LOAD_ALL);
  model_path::scheduler::instance ().install ({ "hbgroup." });

  std::string why;
  std::size_t followed;
  {
    master_driver d (p);
    followed = d.follow (why);
  }
  model_path::scheduler::instance ().uninstall ();

  if (p.is_mutant () || p.expect.compare (0, 6, "reject") == 0)
    {
      EXPECT_LT (followed, p.steps.size ()) << p.cfg << ": the code followed the mutant path to the end";
      if (followed < p.steps.size ())
	{
	  std::cout << p.cfg << ": the code left the path at step " << p.steps[followed].n << " ("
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
      std::cerr << "usage: test_ha_master_paths <path file>" << std::endl;
      return 2;
    }
  g_path_file = argv[1];
  // cub_master's main ignores SIGPIPE: a request to a server that died is a failed send, not the end of cub_master
  (void) signal (SIGPIPE, SIG_IGN);
  return RUN_ALL_TESTS ();
}
