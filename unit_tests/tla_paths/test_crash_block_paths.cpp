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
 * test_crash_block_paths.cpp - the crash block record, driven along the paths of CrashBlock
 *
 * The spec (tooling repository docs/tla/CBRD-27430-I10, CrashBlock.tla) and its refinement map (MAP.md) describe how
 * a fault of a session thread in the client half writes a line for the thread's statement into the database's crash
 * block record before the default action ends the server, and how a booting server refuses every statement with Th
 * lines of its build. A path file is a TLC counterexample of one cfg. The code runs in this process with no server:
 *   t<k>, the thread of model thread k: it holds a crash slot (bridge_crash_slot_begin); Start asks the table
 *      (bridge_crash_block_refuses, the lookup of cas_server_crash_blocked) and publishes the statement
 *      (cas_server_crash_sql_begin); Enter and Exit open and close an in-process request (bridge_fold_request_depth);
 *      Finish withdraws the statement (cas_server_crash_sql_end); Write and Reset are er_crash_set_default, the crash
 *      handler's first steps, run in the thread with a siginfo of a fault (si_code > 0) for a signal of the test's
 *      own (a real-time signal whose disposition stands for the fault signal's); UserSignal is er_crash_block_record
 *      with a user's SIGABRT (SI_USER).
 *   the test: a fault under the default action, Return and Kill end the "process": the threads leave their
 *      statements and the record's descriptor is closed; Boot loads the record again (bridge_crash_block_load) for the
 *      current build; Delete removes a statement's lines of the build from the file; Upgrade names another build.
 * After every step the code's state is compared with the model's: each thread's published statement (st), the
 * signal's disposition (disp), the lines per statement and build (rec) and in all (lines), the table (blocked), the
 * statements the lookup refused (refused) and whether the record is open (up).
 *   - a witness path must be followed state by state;
 *   - a mutant path (the counterexample of the spec with a planted defect) must be left by the code before the end.
 *     The same test fails on a build with the defect planted (the mutant's patch).
 */

#include "model_path.hpp"

#include "error_manager.h"
#include "message_catalog.h"
#include "thread_entry.hpp"
#include "thread_manager.hpp"

#include "gtest/gtest.h"

#include <signal.h>
#include <unistd.h>

#include <climits>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <vector>

extern void cas_server_crash_sql_begin (const char *sql, int sql_size, const char *bind, int bind_size, bool framed);
extern void cas_server_crash_sql_end (void);
extern void bridge_crash_slot_begin (const char *broker);
extern void bridge_crash_slot_end (void);
extern const void *bridge_crash_slot_mine (void);
extern void bridge_crash_slot_read (const void *node, int *in_use, unsigned int *session_id, int *sql_size,
				    const char **sql);
extern void bridge_crash_block_load (const char *path, const char *build);
extern void bridge_crash_block_close (void);
extern bool bridge_crash_block_open (void);
extern bool bridge_crash_block_refuses (const char *sql);
extern std::size_t bridge_crash_block_table (unsigned long long *hashes, std::size_t max);
extern unsigned long long bridge_crash_block_hash (const char *sql);
extern void bridge_fold_request_depth (int depth);

namespace
{
  std::string g_path_file;

  void on_test_signal (int)
  {
  }

  class crash_block_driver
  {
    public:
      explicit crash_block_driver (const model_path::path &p)
	: m_path (p)
	, m_nt (std::atoi (p.constant ("NT").c_str ()))
	, m_ns (std::atoi (p.constant ("NS").c_str ()))
	, m_nb (std::atoi (p.constant ("NB").c_str ()))
	, m_sig (SIGRTMIN + 3)
      {
	const char *tmp = getenv ("CUBRID_TMP");
	m_record = std::string (tmp != NULL ? tmp : ".") + "/crash_block_paths." + std::to_string (getpid ());
	std::ofstream (m_record, std::ios::trunc);
	for (int s = 1; s <= m_ns; s++)
	  {
	    m_text.push_back ("SELECT 'r678-s" + std::to_string (s) + "' FROM db_root");
	  }
	for (int s = 1; s <= m_ns; s++)
	  {
	    m_hash[bridge_crash_block_hash (m_text[s - 1].c_str ())] = s;
	  }
	handler ();
	bridge_crash_block_load (m_record.c_str (), build_name (1).c_str ());
	m_node.assign (m_nt + 1, nullptr);
	for (int t = 1; t <= m_nt; t++)
	  {
	    const std::string name = "t" + std::to_string (t);
	    m_actor[name].reset (new model_path::actor (name));
	    m_site[t] = model_path::scheduler::IDLE;
	    const void **node = &m_node[t];
	    m_ok = m_ok && m_actor[name]->post ([node] { bridge_crash_slot_begin ("crashblk"); *node = bridge_crash_slot_mine (); })
		   == model_path::scheduler::IDLE && *node != nullptr;
	  }
	m_fault.si_signo = m_sig;
	m_fault.si_code = 1;	// SEGV_MAPERR: the kernel's
	m_user.si_signo = SIGABRT;
	m_user.si_code = SI_USER;
	m_user.si_pid = getpid () + 1;
      }

      ~crash_block_driver ()
      {
	sched ().uninstall ();
	for (auto &a : m_actor)
	  {
	    (void) a.second->post ([] { cas_server_crash_sql_end (); bridge_fold_request_depth (0); bridge_crash_slot_end (); });
	    a.second.reset ();
	  }
	bridge_crash_block_close ();
	signal (m_sig, SIG_IGN);
	unlink (m_record.c_str ());
      }

      std::size_t follow (std::string &why)
      {
	std::size_t i;
	if (!m_ok)
	  {
	    why = " the threads' crash slots could not be taken";
	    return 0;
	  }
	if (!compare (m_path.steps[0].state, why))
	  {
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
      static model_path::scheduler &sched ()
      {
	return model_path::scheduler::instance ();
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

      static std::string build_name (int b)
      {
	return "test-build-" + std::to_string (b);
      }

      void handler ()
      {
	struct sigaction act;
	memset (&act, 0, sizeof (act));
	act.sa_handler = on_test_signal;
	sigemptyset (&act.sa_mask);
	sigaction (m_sig, &act, NULL);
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

      // the thread a step moves: the one whose place (pc) changed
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
	return 0;
      }

      // the end of the process: every thread leaves its handler and its statement, the record's descriptor closes
      bool die (std::string &why)
      {
	// a dead process's handlers never go on: its descriptor of the record is gone first, and the disposition stays
	// as the death found it, while the threads parked in a handler are let out of it
	struct sigaction kept;
	sigaction (m_sig, NULL, &kept);
	bridge_crash_block_close ();
	for (int t = 1; t <= m_nt; t++)
	  {
	    const std::string name = "t" + std::to_string (t);
	    std::string site = m_site[t];
	    for (int n = 0; n < 4 && site != model_path::scheduler::IDLE; n++)
	      {
		site = sched ().advance (name);
	      }
	    if (!at_site (name, model_path::scheduler::IDLE, site, why)
		|| !at_site (name, model_path::scheduler::IDLE,
			     m_actor[name]->post ([] { cas_server_crash_sql_end (); bridge_fold_request_depth (0); }), why))
	      {
		return false;
	      }
	    m_site[t] = model_path::scheduler::IDLE;
	  }
	sigaction (m_sig, &kept, NULL);
	return true;
      }

      // the crash handler's steps in thread t: from its start (idle) or from the site it parks at
      bool handler_step (int t, const char *site, std::string &why)
      {
	const std::string name = "t" + std::to_string (t);
	const int sig = m_sig;
	const siginfo_t *info = &m_fault;
	const std::string got = m_site[t] == model_path::scheduler::IDLE
				? m_actor[name]->post ([sig, info] { (void) er_crash_set_default (sig, info); })
				: sched ().advance (name);
	m_site[t] = got;
	return at_site (name, site, got, why);
      }

      bool take (std::size_t i, std::string &why)
      {
	const model_path::step &st = m_path.steps[i];
	const std::map<std::string, std::string> &from = m_path.steps[i - 1].state;
	const std::string &a = st.action;
	int t = thread_of (i);

	if (a == "Start")
	  {
	    int s = 0;
	    if (t != 0)
	      {
		s = std::atoi (at (st.state, "st", t).c_str ());
	      }
	    else
	      {
		// refused: the statement that joined refused, asked by an idle thread
		std::set<std::string> before;
		for (const std::string &r : split (from.at ("refused"), ','))
		  {
		    before.insert (r);
		  }
		for (const std::string &r : split (st.state.at ("refused"), ','))
		  {
		    s = before.count (r) == 0 ? std::atoi (r.c_str ()) : s;
		  }
		for (t = 1; t <= m_nt && at (from, "pc", t) != "idle"; t++)
		  {
		  }
	      }
	    if (s < 1 || s > m_ns || t > m_nt)
	      {
		why = " no statement or thread for Start";
		return false;
	      }
	    const char *text = m_text[s - 1].c_str ();
	    const int size = (int) m_text[s - 1].size ();
	    bool refused = false;
	    if (!at_site ("t" + std::to_string (t), model_path::scheduler::IDLE,
			  m_actor["t" + std::to_string (t)]->post ([text, size, &refused]
	    {
	      refused = bridge_crash_block_refuses (text);
		if (!refused)
		  {
		    cas_server_crash_sql_begin (text, size, NULL, 0, false);
		  }
	      }), why))
	    {
	      return false;
	    }
	    if (refused)
	      {
		m_refused.insert (s);
	      }
	    return true;
	  }
	if (a == "Enter" || a == "Exit")
	  {
	    const int depth = a == "Enter" ? 1 : 0;
	    return at_site ("t" + std::to_string (t), model_path::scheduler::IDLE,
			    m_actor["t" + std::to_string (t)]->post ([depth] { bridge_fold_request_depth (depth); }), why);
	  }
	if (a == "Finish")
	  {
	    return at_site ("t" + std::to_string (t), model_path::scheduler::IDLE,
			    m_actor["t" + std::to_string (t)]->post ([] { cas_server_crash_sql_end (); }), why);
	  }
	if (a == "Fault")
	  {
	    // the signal arrives; under the default action it ends the process at once
	    return from.at ("up") == "TRUE" && st.state.at ("up") == "FALSE" ? die (why) : true;
	  }
	if (a == "Write")
	  {
	    return handler_step (t, "block.write", why);
	  }
	if (a == "Reset")
	  {
	    return handler_step (t, "block.reset", why);
	  }
	if (a == "Return" || a == "Kill")
	  {
	    return die (why);
	  }
	if (a == "UserSignal")
	  {
	    // the thread of the statement whose line appeared, in the client half
	    int s = 0;
	    for (int k = 1; k <= m_ns * m_nb; k++)
	      {
		s = at (from, "rec", k) != at (st.state, "rec", k) ? (k - 1) / m_nb + 1 : s;
	      }
	    for (t = 1; t <= m_nt && ! (at (from, "pc", t) == "cli" && at (from, "st", t) == std::to_string (s)); t++)
	      {
	      }
	    if (t > m_nt)
	      {
		why = " no thread for UserSignal";
		return false;
	      }
	    const std::string name = "t" + std::to_string (t);
	    const siginfo_t *info = &m_user;
	    if (!at_site (name, "block.write", m_actor[name]->post ([info] { er_crash_block_record (SIGABRT, info); }), why))
	      {
		return false;
	      }
	    return at_site (name, model_path::scheduler::IDLE, sched ().advance (name), why);
	  }
	if (a == "Boot")
	  {
	    handler ();
	    bridge_crash_block_load (m_record.c_str (), build_name (m_build).c_str ());
	    return true;
	  }
	if (a == "Delete")
	  {
	    // the statement whose lines of the build went away
	    int s = 0;
	    for (int k = 1; k <= m_ns * m_nb; k++)
	      {
		s = at (from, "rec", k) != at (st.state, "rec", k) ? (k - 1) / m_nb + 1 : s;
	      }
	    std::ifstream in (m_record);
	    std::ostringstream kept;
	    const std::string prefix = build_name (m_build) + " " + hex (bridge_crash_block_hash (m_text[s - 1].c_str ())) + " ";
	    for (std::string line; std::getline (in, line);)
	      {
		if (line.compare (0, prefix.size (), prefix) != 0)
		  {
		    kept << line << "\n";
		  }
	      }
	    in.close ();
	    std::ofstream (m_record, std::ios::trunc) << kept.str ();
	    return true;
	  }
	if (a == "Upgrade")
	  {
	    m_build++;
	    return true;
	  }
	if (a == "Done")
	  {
	    return true;
	  }
	why = " no driver for action " + a;
	return false;
      }

      static std::string hex (unsigned long long hash)
      {
	char text[17];
	snprintf (text, sizeof (text), "%016llx", hash);
	return text;
      }

      static std::string set_text (const std::set<int> &values)
      {
	std::string out;
	for (int v : values)
	  {
	    out += (out.empty () ? "" : ",") + std::to_string (v);
	  }
	return out;
      }

      bool expect (const std::map<std::string, std::string> &want, const std::string &var, const std::string &got,
		   std::string &why)
      {
	if (want.at (var) == got)
	  {
	    return true;
	  }
	why = " " + var + ": the model has '" + want.at (var) + "', the code '" + got + "'";
	return false;
      }

      bool compare (const std::map<std::string, std::string> &want, std::string &why)
      {
	// the lines of the file, per statement and build
	std::vector<int> rec (m_ns * m_nb, 0);
	int lines = 0;
	std::ifstream in (m_record);
	for (std::string line; std::getline (in, line);)
	  {
	    lines++;
	    for (int b = 1; b <= m_nb; b++)
	      {
		const std::string build = build_name (b) + " ";
		if (line.compare (0, build.size (), build) == 0)
		  {
		    auto it = m_hash.find (std::strtoull (line.c_str () + build.size (), NULL, 16));
		    if (it != m_hash.end ())
		      {
			rec[ (it->second - 1) * m_nb + (b - 1)]++;
		      }
		  }
	      }
	  }
	std::string rec_text, st_text;
	for (std::size_t k = 0; k < rec.size (); k++)
	  {
	    rec_text += (k == 0 ? "" : ":") + std::to_string (rec[k]);
	  }
	for (int t = 1; t <= m_nt; t++)
	  {
	    int in_use = 0, size = 0;
	    unsigned int session = 0;
	    const char *sql = nullptr;
	    bridge_crash_slot_read (m_node[t], &in_use, &session, &size, &sql);
	    int s = 0;
	    for (int k = 1; k <= m_ns; k++)
	      {
		s = size > 0 && sql == m_text[k - 1].c_str () ? k : s;
	      }
	    st_text += (t == 1 ? "" : ":") + std::to_string (s);
	  }
	unsigned long long hashes[16];
	const std::size_t n = bridge_crash_block_table (hashes, 16);
	std::set<int> blocked;
	for (std::size_t k = 0; k < n && k < 16; k++)
	  {
	    auto it = m_hash.find (hashes[k]);
	    blocked.insert (it != m_hash.end () ? it->second : 0);
	  }
	struct sigaction now;
	sigaction (m_sig, NULL, &now);
	return expect (want, "st", st_text, why)
	       && expect (want, "rec", rec_text, why)
	       && expect (want, "lines", std::to_string (lines), why)
	       && expect (want, "blocked", set_text (blocked), why)
	       && expect (want, "refused", set_text (m_refused), why)
	       && expect (want, "disp", now.sa_handler == SIG_DFL ? "dfl" : "hnd", why)
	       && expect (want, "up", bridge_crash_block_open () ? "TRUE" : "FALSE", why);
      }

      const model_path::path &m_path;
      const int m_nt, m_ns, m_nb, m_sig;
      std::string m_record;
      std::vector<std::string> m_text;	// the statement of each model statement
      std::map<unsigned long long, int> m_hash;	// the model statement of each hash
      std::map<std::string, std::unique_ptr<model_path::actor>> m_actor;
      std::vector<const void *> m_node;	// each thread's crash slot
      std::map<int, std::string> m_site;	// where each thread's handler parks (IDLE: not in it)
      std::set<int> m_refused;
      int m_build = 1;
      siginfo_t m_fault {}, m_user {};
      bool m_ok = true;
  };
}

TEST (CrashBlockPath, Follow)
{
  model_path::path p = model_path::load (g_path_file);
  ASSERT_FALSE (p.steps.empty ()) << g_path_file;
  model_path::scheduler::instance ().install ({ "block." });

  std::string why;
  std::size_t followed;
  {
    crash_block_driver d (p);
    followed = d.follow (why);
    if (followed < p.steps.size () && getenv ("MODEL_PATH_TRACE") != NULL)
      {
	std::cerr << p.cfg << ": left at step " << p.steps[followed].n << " (" << p.steps[followed].action << "):" << why
		  << std::endl;
      }
  }

  if (p.is_mutant ())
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
      std::cerr << "usage: test_crash_block_paths <path file>" << std::endl;
      return 2;
    }
  g_path_file = argv[1];
  // the boot's notifications (er_set) run in this thread: a thread entry of its own, as the server's boot thread
  THREAD_ENTRY *boot_thread = nullptr;
  cubthread::initialize (boot_thread);
  if (boot_thread == nullptr || msgcat_init () != NO_ERROR || er_init (NULL, ER_NEVER_EXIT) != NO_ERROR)
    {
      return 2;
    }
  return RUN_ALL_TESTS ();
}
