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
 * test_log_lease_paths.cpp - the index of a session's SQL log files, driven along the paths of LogLease
 *
 * The spec (tooling repository docs/tla/CBRD-27430-B2, LogLease.tla) and its refinement map (MAP.md) describe how a
 * session takes the lowest index N no session of its broker holds (a flock on var/cas_log_slots/<broker>_<N>.lock)
 * and opens its <broker>_<N> log files under it. A path file is a TLC counterexample of one cfg.
 *
 * Each server process of the model is a child process of the test, forked before any thread exists; its sessions are
 * threads s<k> of that child, which runs a scheduler of its own and takes the test's commands over a socket:
 *   SBegin: cas_server_session_slot_begin and cas_server_session_log_begin, parked at lease.begun;
 *   STry: one flock of the loop, parked at lease.tried;
 *   SOpen: the rest of cas_server_session_log_begin, then cas_log_open and cas_slow_log_open (driver_session_run's
 *      order), into the test's log directory;
 *   SClose: logddl_destroy, cas_log_close, cas_slow_log_close;
 *   SRelease: cas_server_session_slot_end; SDone: nothing (the model's end of the session);
 *   Crash: kill -9 of the child; the kernel closes its descriptors.
 * After every step the code's state is compared with the model's: which session holds each index's lock (lock), the
 * index a session holds or tries next (idx), where it is (pc: try, hold), whether its SQL log is open (logopen) and
 * which processes live (alive). A witness path, or a recorded run's path, must be followed state by state; a mutant
 * path must be left by the code before the end.
 */

#include "model_path.hpp"

#include "adoption.hpp"
#include "broker_config.h"
#include "cas_common_vars.h"
#include "cas_log.h"
#include "cas_protocol.h"
#include "ddl_log.h"
#include "environment_variable.h"
#include "error_manager.h"
#include "system_parameter.h"

#include "gtest/gtest.h"

#include <dirent.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <climits>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

extern void cas_server_session_slot_begin (int client_type, int client_version, const char *driver_info,
    const char *broker, const char *client_ip, const cubconn::adoption::session_config *config);
extern int cas_server_session_log_begin (void);
extern void cas_server_session_slot_end (void);
extern bool bridge_lease_state (int *index, int *next);

namespace
{
  std::string g_path_file;
  std::string g_dir;	// the test's log directory
  std::string g_broker;	// a broker name of this run: its lock files are its own
  int g_ns = 0, g_np = 0, g_ni = 0;

  int proc_of (int s)
  {
    return ((s - 1) % g_np) + 1;
  }

  /* ---- a server process of the model: a child of the test ---- */

  // one line in, one line out
  bool read_line (int fd, std::string &line)
  {
    line.clear ();
    char c;
    while (true)
      {
	const ssize_t n = read (fd, &c, 1);
	if (n <= 0)
	  {
	    return false;
	  }
	if (c == '\n')
	  {
	    return true;
	  }
	line += c;
      }
  }

  bool write_line (int fd, const std::string &line)
  {
    const std::string out = line + "\n";
    return write (fd, out.data (), out.size ()) == (ssize_t) out.size ();
  }

  [[noreturn]] void child_main (int p, int fd)
  {
    (void) er_init (NULL, ER_NEVER_EXIT);
    (void) sysprm_load_and_init (NULL, NULL, SYSPRM_LOAD_ALL);
    model_path::scheduler &sched = model_path::scheduler::instance ();
    sched.install ({ "lease." });
    std::map<int, std::unique_ptr<model_path::actor>> actors;
    for (int s = 1; s <= g_ns; s++)
      {
	if (proc_of (s) == p)
	  {
	    actors[s].reset (new model_path::actor ("s" + std::to_string (s)));
	  }
      }

    std::string line;
    while (read_line (fd, line))
      {
	std::istringstream in (line);
	char cmd;
	int s = 0;
	in >> cmd >> s;
	const std::string name = "s" + std::to_string (s);
	std::string reply;
	if (cmd == 'B')
	  {
	    reply = actors[s]->post ([s] ()
	    {
	      cubconn::adoption::session_config config;
	      std::memset (&config, 0, sizeof (config));
	      config.sql_log_mode = SQL_LOG_MODE_ALL;
	      config.slow_log_mode = SLOW_LOG_MODE_ON;
	      config.sql_log_max_size = 100000;
	      config.long_query_time = 60000;
	      config.max_string_length = -1;
	      snprintf (config.log_dir, sizeof (config.log_dir), "%s", g_dir.c_str ());
	      snprintf (config.slow_log_dir, sizeof (config.slow_log_dir), "%s", g_dir.c_str ());
	      snprintf (config.err_log_dir, sizeof (config.err_log_dir), "%s", g_dir.c_str ());
	      char driver_info[SRV_CON_CLIENT_INFO_SIZE] = { 'C', 'U', 'B', 'R', 'K', 3, 0, 0, 0, 0 };
	      const std::string ip = "10.0.0." + std::to_string (s);
	      cas_server_session_slot_begin (3, 0, driver_info, g_broker.c_str (), ip.c_str (), &config);
	      (void) cas_server_session_log_begin ();
	    });
	  }
	else if (cmd == 'A')
	  {
	    reply = sched.advance (name);
	  }
	else if (cmd == 'O' || cmd == 'C' || cmd == 'R')
	  {
	    // the session's thread ends its log_begin first (it is parked after the flock that took the index)
	    reply = sched.site_of (name, std::chrono::milliseconds (100));
	    if (reply != model_path::scheduler::IDLE)
	      {
		reply = sched.advance (name);
	      }
	    if (reply == model_path::scheduler::IDLE)
	      {
		reply = actors[s]->post (cmd == 'O' ? std::function<void ()> ([] ()
		{
		  cas_log_open (broker_name);
		  cas_slow_log_open (broker_name);
		}) : cmd == 'C' ? std::function<void ()> ([] ()
		{
		  logddl_destroy ();
		  cas_log_close (true);
		  cas_slow_log_close ();
		}) : std::function<void ()> ([] { cas_server_session_slot_end (); }));
	      }
	  }
	else if (cmd == 'Q')
	  {
	    // every session of this process: s held index next open
	    for (auto &a : actors)
	      {
		int index = 0, next = 0;
		bool held = false, open = false;
		(void) sched.inject ("s" + std::to_string (a.first), [&index, &next, &held, &open] ()
		{
		  held = bridge_lease_state (&index, &next);
		  open = cas_log_is_open ();
		});
		reply += std::to_string (a.first) + " " + (held ? "1 " : "0 ") + std::to_string (index) + " "
			 + std::to_string (next) + " " + (open ? "1" : "0") + ";";
	      }
	  }
	else if (cmd == 'X')
	  {
	    break;
	  }
	if (!write_line (fd, reply))
	  {
	    break;
	  }
      }
    _exit (0);
  }

  /* ---- the test: the model's steps ---- */

  struct process
  {
    pid_t pid = -1;
    int fd = -1;
    bool alive = false;
  };
  std::vector<process> g_procs;

  std::string ask (int p, const std::string &command)
  {
    std::string reply;
    if (!g_procs[p].alive || !write_line (g_procs[p].fd, command) || !read_line (g_procs[p].fd, reply))
      {
	return "<no reply>";
      }
    return reply;
  }

  class log_lease_driver
  {
    public:
      explicit log_lease_driver (const model_path::path &p)
	: m_path (p)
	, m_mutant (p.constant ("Mutant"))
	, m_begun (g_ns + 1, false)
	, m_ended (g_ns + 1, false)
      {
      }

      std::size_t follow (std::string &why)
      {
	std::size_t i;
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

      // the session (or process, for Crash) whose state changed
      int changed (std::size_t i, const char *var, int n) const
      {
	for (int k = 1; k <= n; k++)
	  {
	    if (at (m_path.steps[i - 1].state, var, k) != at (m_path.steps[i].state, var, k))
	      {
		return k;
	      }
	  }
	return 0;
      }

      bool expect_site (int s, const std::string &want, const std::string &got, std::string &why)
      {
	if (got == want)
	  {
	    return true;
	  }
	why = " s" + std::to_string (s) + " is at '" + got + "', not at " + want;
	return false;
      }

      bool take (std::size_t i, std::string &why)
      {
	const std::string &a = m_path.steps[i].action;
	if (a == "Crash")
	  {
	    const int p = changed (i, "alive", g_np);
	    if (p == 0 || !g_procs[p].alive)
	      {
		why = " no process to crash";
		return false;
	      }
	    (void) kill (g_procs[p].pid, SIGKILL);
	    (void) waitpid (g_procs[p].pid, NULL, 0);
	    g_procs[p].alive = false;
	    for (int s = 1; s <= g_ns; s++)
	      {
		m_ended[s] = m_ended[s] || proc_of (s) == p;
	      }
	    return true;
	  }
	// the session whose place, index or files changed
	int s = changed (i, "pc", g_ns);
	s = s != 0 ? s : changed (i, "idx", g_ns);
	s = s != 0 ? s : changed (i, "logopen", g_ns);
	if (s == 0 && a == "STry")
	  {
	    // a failed flock on the last index: the model stays (idx[s] < NI is its guard), nothing changes
	    why = " a step of no session";
	    return false;
	  }
	if (a == "SDone")
	  {
	    m_ended[s] = true;
	    return true;
	  }
	const int p = proc_of (s);
	const std::string ss = std::to_string (s);
	if (a == "SBegin")
	  {
	    m_begun[s] = true;
	    return expect_site (s, "lease.begun", ask (p, "B " + ss), why);
	  }
	if (a == "STry")
	  {
	    return expect_site (s, "lease.tried", ask (p, "A " + ss), why);
	  }
	if (a == "SOpen" || a == "SClose" || a == "SRelease")
	  {
	    return expect_site (s, model_path::scheduler::IDLE,
				ask (p, std::string (a == "SOpen" ? "O " : a == "SClose" ? "C " : "R ") + ss), why);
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

      bool compare (const std::map<std::string, std::string> &want, std::string &why)
      {
	std::vector<int> lock (g_ni + 1, 0);
	std::vector<std::string> logopen (g_ns + 1, "FALSE"), alive (g_np + 1, "FALSE");
	for (int p = 1; p <= g_np; p++)
	  {
	    alive[p] = g_procs[p].alive ? "TRUE" : "FALSE";
	    if (!g_procs[p].alive)
	      {
		continue;
	      }
	    std::istringstream rows (ask (p, "Q 0"));
	    std::string row;
	    while (std::getline (rows, row, ';'))
	      {
		int s, held, index, next, open;
		if (sscanf (row.c_str (), "%d %d %d %d %d", &s, &held, &index, &next, &open) != 5)
		  {
		    continue;
		  }
		logopen[s] = open ? "TRUE" : "FALSE";
		if (held && index + 1 <= g_ni)
		  {
		    lock[index + 1] = s;
		  }
		// the index a session holds, or the one it tries next
		const std::string pc = at (want, "pc", s);
		if (m_begun[s] && !m_ended[s] && (pc == "try" || pc == "hold"))
		  {
		    const std::string code_pc = held ? "hold" : "try";
		    const int code_idx = held ? index + 1 : next;
		    if (code_pc != pc || std::to_string (code_idx) != at (want, "idx", s))
		      {
			why = " s" + std::to_string (s) + ": the model has " + pc + " of index " + at (want, "idx", s)
			      + ", the code " + code_pc + " of index " + std::to_string (code_idx);
			return false;
		      }
		  }
	      }
	  }
	std::string l, o, al;
	for (int i = 1; i <= g_ni; i++)
	  {
	    l += (i > 1 ? ":" : "") + std::to_string (lock[i]);
	  }
	for (int s = 1; s <= g_ns; s++)
	  {
	    o += (s > 1 ? ":" : "") + logopen[s];
	  }
	for (int p = 1; p <= g_np; p++)
	  {
	    al += (p > 1 ? ":" : "") + alive[p];
	  }
	// no_lease: the model keeps no lock (the mutant excludes the sessions of one server only)
	return (m_mutant.find ("no_lease") != std::string::npos || expect (want, "lock", l, why))
	       && expect (want, "logopen", o, why)
	       && expect (want, "alive", al, why);
      }

      const model_path::path &m_path;
      const std::string m_mutant;
      std::vector<bool> m_begun, m_ended;
  };

  model_path::path g_path;
}

TEST (LogLeasePath, Follow)
{
  const model_path::path &p = g_path;
  ASSERT_FALSE (p.steps.empty ()) << g_path_file;

  std::string why;
  std::size_t followed;
  {
    log_lease_driver d (p);
    followed = d.follow (why);
    if (followed < p.steps.size () && getenv ("MODEL_PATH_TRACE") != NULL)
      {
	std::cerr << p.cfg << ": left at step " << p.steps[followed].n << " (" << p.steps[followed].action << "):" << why
		  << std::endl;
      }
  }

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
      std::cerr << "usage: test_log_lease_paths <path file>" << std::endl;
      return 2;
    }
  g_path_file = argv[1];
  g_path = model_path::load (g_path_file);
  g_ns = std::atoi (g_path.constant ("NS").c_str ());
  g_np = std::atoi (g_path.constant ("NP").c_str ());
  g_ni = std::atoi (g_path.constant ("NI").c_str ());
  char cwd[PATH_MAX];
  g_dir = std::string (getcwd (cwd, sizeof (cwd)) != NULL ? cwd : ".") + "/ll_" + std::to_string (getpid ());
  (void) mkdir (g_dir.c_str (), 0700);
  g_broker = "ll" + std::to_string (getpid ());

  // the server processes, forked while this process has one thread
  g_procs.resize (g_np + 1);
  for (int p = 1; p <= g_np; p++)
    {
      int sv[2];
      if (socketpair (AF_UNIX, SOCK_STREAM, 0, sv) != 0)
	{
	  return 2;
	}
      const pid_t pid = fork ();
      if (pid == 0)
	{
	  close (sv[0]);
	  child_main (p, sv[1]);
	}
      close (sv[1]);
      g_procs[p].pid = pid;
      g_procs[p].fd = sv[0];
      g_procs[p].alive = pid > 0;
    }

  const int rc = RUN_ALL_TESTS ();

  for (int p = 1; p <= g_np; p++)
    {
      if (g_procs[p].alive)
	{
	  (void) write_line (g_procs[p].fd, "X 0");
	  (void) waitpid (g_procs[p].pid, NULL, 0);
	}
    }
  // the run's files: its lock files and its log directory
  char path[PATH_MAX];
  for (int i = 1; i <= g_ni; i++)
    {
      (void) envvar_vardir_file (path, sizeof (path), ("cas_log_slots/" + g_broker + "_" + std::to_string (i)
				 + ".lock").c_str ());
      (void) unlink (path);
    }
  DIR *dir = opendir (g_dir.c_str ());
  if (dir != NULL)
    {
      for (struct dirent *e = readdir (dir); e != NULL; e = readdir (dir))
	{
	  if (e->d_name[0] != '.')
	    {
	      (void) unlink ((g_dir + "/" + e->d_name).c_str ());
	    }
	}
      closedir (dir);
    }
  (void) rmdir (g_dir.c_str ());
  return rc;
}
