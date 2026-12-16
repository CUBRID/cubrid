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
 * model_path.hpp - drive engine code along a path of a TLA+ spec (header only)
 *
 * A path file (written by the tooling repository's tools/tla/tla2path from a TLC counterexample) lists the model's
 * steps and the model state after each one. A test runs each thread the model names as an "actor": a thread with a
 * command queue. Engine code marks the end of every model step with UNIT_TEST_STEP (fault_injection.h); the
 * scheduler parks the actor there, so the test lets exactly one actor take exactly one step, then reads the code's
 * state through bridge_* functions and compares it with the path's state.
 */

#ifndef _MODEL_PATH_HPP_
#define _MODEL_PATH_HPP_

#include "fault_injection.h"

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <fstream>
#include <functional>
#include <map>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include <cstdio>
#include <cstdlib>
#include <sys/wait.h>
#include <unistd.h>

namespace model_path
{
  struct step
  {
    int n = 0;
    std::string action;			// the TLA+ action, "Init" for the first state
    std::string actor;			// the process whose pc it changed, "-" for none
    std::vector<std::string> keys;	// the function keys its changes touched (the processes it is about)

    // the process the step is about: its actor, else the first key it touched
    std::string who () const
    {
      return actor != "-" ? actor : keys.empty () ? std::string () : keys[0];
    }
    std::map<std::string, std::string> state;	// name=value after the step (has.s1=TRUE, reg=s1,s2, fly=s2:1)
  };

  struct path
  {
    std::string cfg;
    std::string expect;			// "violation <Name>", "liveness", "pass"
    std::string consts;
    std::vector<step> steps;
    int loop_to = 0;			// a lasso goes back to this state (liveness), 0 for a finite path
    std::size_t lasso_end = 0;		// the steps after this index are the cycle replayed (LASSO_ROUNDS times)

    // the value of a CONSTANT of the cfg ("Slots" -> "1")
    std::string constant (const std::string &name) const
    {
      std::size_t at = consts.find (name + " = ");
      if (at == std::string::npos)
	{
	  throw std::runtime_error ("no constant " + name + " in " + cfg);
	}
      at += name.size () + 3;
      std::size_t end = consts[at] == '{' ? consts.find ('}', at) + 1 : consts.find (' ', at);
      return consts.substr (at, end == std::string::npos ? std::string::npos : end - at);
    }

    bool is_witness () const
    {
      return cfg.find (".witness-") != std::string::npos;
    }
    bool is_mutant () const
    {
      return cfg.find (".mutant-") != std::string::npos;
    }
  };

  inline std::vector<std::string>
  split (const std::string &s, char sep)
  {
    std::vector<std::string> out;
    std::string item;
    std::istringstream in (s);
    while (std::getline (in, item, sep))
      {
	if (!item.empty ())
	  {
	    out.push_back (item);
	  }
      }
    return out;
  }

  // a liveness counterexample's cycle is followed this many times after its stem
  constexpr int LASSO_ROUNDS = 2;

  inline path
  load (const std::string &file)
  {
    std::ifstream in (file);
    if (!in)
      {
	throw std::runtime_error ("cannot open path file " + file);
      }
    path p;
    std::string line;
    while (std::getline (in, line))
      {
	if (line.empty () || line[0] == '#')
	  {
	    continue;
	  }
	if (line.compare (0, 2, "  ") == 0)
	  {
	    std::size_t eq = line.find ('=');
	    p.steps.back ().state[line.substr (2, eq - 2)] = line.substr (eq + 1);
	    continue;
	  }
	std::istringstream words (line);
	std::string tag;
	words >> tag;
	std::string rest;
	std::getline (words, rest);
	if (!rest.empty () && rest[0] == ' ')
	  {
	    rest.erase (0, 1);
	  }
	if (tag == "cfg")
	  {
	    p.cfg = rest;
	  }
	else if (tag == "expect")
	  {
	    p.expect = rest;
	  }
	else if (tag == "const")
	  {
	    p.consts = rest;
	  }
	else if (tag == "loop")
	  {
	    std::istringstream lw (rest);
	    step closing;
	    std::string keys;
	    lw >> p.loop_to >> closing.action >> closing.actor >> keys;
	    closing.keys = split (keys, ',');
	    p.lasso_end = p.steps.size ();
	    if (!closing.action.empty () && closing.action != "-")
	      {
		// the cycle: the closing step back to state loop_to, then the steps after it, LASSO_ROUNDS times
		std::vector<step> cycle;
		closing.state = p.steps[p.loop_to - 1].state;
		cycle.push_back (closing);
		cycle.insert (cycle.end (), p.steps.begin () + p.loop_to, p.steps.end ());
		for (int r = 0; r < LASSO_ROUNDS; r++)
		  {
		    for (step c : cycle)
		      {
			c.n = (int) p.steps.size () + 1;
			p.steps.push_back (c);
		      }
		  }
	      }
	  }
	else if (tag == "step")
	  {
	    step s;
	    std::istringstream sw (rest);
	    std::string keys;
	    sw >> s.n >> s.action >> s.actor >> keys;
	    s.keys = split (keys, ',');
	    p.steps.push_back (s);
	  }
      }
    return p;
  }

  // Parks the actors at the step sites of the engine code. One instance per process; install () hooks it in.
  class scheduler
  {
    public:
      static constexpr const char *IDLE = "cmd.done";	// an actor that waits for its next command

      static scheduler &instance ()
      {
	// never destroyed: an actor thread the test leaves parked (a detached engine thread) may still be leaving park ()
	// while exit () runs the static destructors
	static scheduler *s = new scheduler ();
	return *s;
      }

      // sites: the prefixes of the step sites this test's spec maps ("kill.", "suspend."); the actors pass every
      // other site of the engine without parking. None given: every site parks.
      void install (std::vector<std::string> sites = {})
      {
	{
	  std::lock_guard<std::mutex> lock (m_mutex);
	  m_sites = std::move (sites);
	  m_off = false;
	}
	unit_test_set_step_hook (&scheduler::on_step);
	unit_test_set_choice_hook (&scheduler::on_choice);
      }

      void uninstall ()
      {
	unit_test_set_step_hook (NULL);
	unit_test_set_choice_hook (NULL);
	std::lock_guard<std::mutex> lock (m_mutex);
	m_choice = nullptr;
	m_off = true;
	for (auto &a : m_actors)
	  {
	    a.second.go = true;
	  }
	m_cv.notify_all ();
      }

      // the test decides a UNIT_TEST_CHOICE (a time threshold the model leaves open)
      void set_choice (std::function<bool (const std::string &, const void *, bool)> choice)
      {
	std::lock_guard<std::mutex> lock (m_mutex);
	m_choice = std::move (choice);
      }

      // called in the actor's own thread: from now on its step sites park it
      void bind (const std::string &name)
      {
	t_actor = name;
	std::lock_guard<std::mutex> lock (m_mutex);
	m_actors[name];
      }

      // called in the actor's own thread at a site: parks until the test lets it go on
      void park (const char *site)
      {
	std::unique_lock<std::mutex> lock (m_mutex);
	if (m_off)
	  {
	    return;	// a thread that was inside the step hook when the test uninstalled it
	  }
	actor_state &a = m_actors[t_actor];
	a.site = site;
	a.parked = true;
	a.go = false;
	a.parks++;
	// no allocation here: a path may count the parked thread's allocations (a planted out of memory)
	a.history[a.parks % a.history.size ()] = { site, std::chrono::steady_clock::now () };
	m_cv.notify_all ();
	while (true)
	  {
	    m_cv.wait (lock, [this, &a] { return a.go || m_off; });
	    if (!a.injected)
	      {
		break;
	      }
	    // work the test gives the thread at this site (see inject ()); it may park at sites of its own
	    std::function<void ()> work = std::move (a.injected);
	    a.injected = nullptr;
	    a.parked = false;
	    lock.unlock ();
	    work ();
	    lock.lock ();
	    a.site = site;
	    a.parked = true;
	    a.go = false;
	    a.parks++;
	    m_cv.notify_all ();
	  }
	a.parked = false;
      }

      // lets the actor go on from its site and returns the next site it parks at, "" after the timeout
      std::string advance (const std::string &name, std::chrono::milliseconds timeout = std::chrono::seconds (5))
      {
	std::unique_lock<std::mutex> lock (m_mutex);
	actor_state &a = m_actors[name];
	const unsigned long before = a.parks;
	a.go = true;
	m_cv.notify_all ();
	// the next park, counted: the actor may leave and park again before this thread wakes up
	if (!m_cv.wait_for (lock, timeout, [&a, before] { return a.parks > before; }))
	  {
	    return "";
	  }
	return a.site;
      }

      // has the actor, parked at a site, run work in its own thread there (what its thread does inside the model
      // step it is in: a lock request of the call, an error it sets, a read of its thread-local state) and returns
      // the next site it parks at: a site of the work, or the same site again when the work is done
      std::string inject (const std::string &name, std::function<void ()> work,
			  std::chrono::milliseconds timeout = std::chrono::seconds (5))
      {
	{
	  std::lock_guard<std::mutex> lock (m_mutex);
	  m_actors[name].injected = std::move (work);
	}
	return advance (name, timeout);
      }

      // every actor: where it is, whether it is parked, how often it parked, and its last sites with the time since the
      // scheduler was made (what a witness path's unexpected divergence prints before the driver's teardown)
      std::string describe ()
      {
	std::lock_guard<std::mutex> lock (m_mutex);
	std::ostringstream out;
	out << "model_path: actors at " << since_start () << (m_off ? " (uninstalled)" : "") << "\n";
	for (const auto &kv : m_actors)
	  {
	    const actor_state &a = kv.second;
	    out << "  " << kv.first << ": site " << (a.site.empty () ? "-" : a.site) << (a.parked ? " parked" : " running")
		<< " parks " << a.parks << (a.go ? " go" : "") << "\n   ";
	    const unsigned long n = a.history.size ();
	    for (unsigned long k = a.parks > n ? a.parks - n + 1 : 1; k <= a.parks; k++)
	      {
		const auto &h = a.history[k % n];
		out << " " << since_start (h.second) << " " << (h.first != NULL ? h.first : "-");
	      }
	    out << "\n";
	  }
	return out.str ();
      }

      // uninstall () was called: no thread parks any more
      bool off ()
      {
	std::lock_guard<std::mutex> lock (m_mutex);
	return m_off;
      }

      // the actor of the calling thread ("" for a thread the test did not start)
      static const std::string &current ()
      {
	return t_actor;
      }

      // the site an actor is parked at, "" while it runs or waits elsewhere
      std::string site_of (const std::string &name, std::chrono::milliseconds timeout = std::chrono::seconds (5))
      {
	std::unique_lock<std::mutex> lock (m_mutex);
	actor_state &a = m_actors[name];
	// an actor let go (go) but not yet woken still shows the site it is leaving: wait for its next park
	if (!m_cv.wait_for (lock, timeout, [&a] { return a.parked && !a.go; }))
	  {
	    return "";
	  }
	return a.site;
      }

    private:
      // "12.345s": the time since the scheduler was made
      std::string since_start (std::chrono::steady_clock::time_point at = std::chrono::steady_clock::now ()) const
      {
	char buf[32];
	snprintf (buf, sizeof (buf), "%.3fs", std::chrono::duration<double> (at - m_start).count ());
	return buf;
      }

      struct actor_state
      {
	// the last sites it parked at and when, by park count (the site names are the sites' string literals)
	std::array<std::pair<const char *, std::chrono::steady_clock::time_point>, 16> history {};
	std::string site;
	bool parked = false;
	bool go = false;
	unsigned long parks = 0;
	std::function<void ()> injected;
      };

      static void on_step (const char *site)
      {
	if (!t_actor.empty () && instance ().parks_at (site))
	  {
	    instance ().park (site);
	  }
      }

      // written by install () before any actor runs
      bool parks_at (const char *site) const
      {
	if (m_sites.empty ())
	  {
	    return true;
	  }
	for (const std::string &prefix : m_sites)
	  {
	    if (prefix.compare (0, prefix.size (), site, prefix.size ()) == 0)
	      {
		return true;
	      }
	  }
	return false;
      }

      static bool on_choice (const char *choice, const void *subject, bool computed)
      {
	scheduler &s = instance ();
	std::function<bool (const std::string &, const void *, bool)> f;
	{
	  std::lock_guard<std::mutex> lock (s.m_mutex);
	  f = s.m_choice;
	}
	return f ? f (choice, subject, computed) : computed;
      }

      std::mutex m_mutex;
      const std::chrono::steady_clock::time_point m_start = std::chrono::steady_clock::now ();
      bool m_off = false;	// uninstalled: no thread parks any more
      std::condition_variable m_cv;
      std::map<std::string, actor_state> m_actors;
      std::vector<std::string> m_sites;
      std::function<bool (const std::string &, const void *, bool)> m_choice;
      static inline thread_local std::string t_actor;
  };

  // A thread the model names: it runs one command at a time and parks at IDLE between commands.
  class actor
  {
    public:
      explicit actor (const std::string &name)
	: m_name (name)
	, m_thread ([this]
      {
	run ();
      })
      {
	scheduler::instance ().site_of (m_name);	// started and parked at IDLE
      }

      ~actor ()
      {
	{
	  std::lock_guard<std::mutex> lock (m_mutex);
	  m_stop = true;
	}
	m_cv.notify_all ();
	// let it go from wherever it parks until it returns from run ()
	while (!m_done.load ())
	  {
	    scheduler::instance ().advance (m_name, std::chrono::milliseconds (100));
	  }
	m_thread.join ();
      }

      const std::string &name () const
      {
	return m_name;
      }

      // gives the idle actor its next command and returns the first site it parks at; after uninstall () no site
      // parks, so it waits until the command is done (IDLE), "" after the timeout
      std::string post (std::function<void ()> command, std::chrono::milliseconds timeout = std::chrono::seconds (5))
      {
	std::unique_lock<std::mutex> lock (m_mutex);
	m_commands.push_back (std::move (command));
	const unsigned long ticket = ++m_posted;
	if (scheduler::instance ().off ())
	  {
	    m_cv.notify_all ();
	    return m_cv.wait_for (lock, timeout, [this, ticket] { return m_finished >= ticket; }) ? scheduler::IDLE : "";
	  }
	lock.unlock ();
	return scheduler::instance ().advance (m_name, timeout);
      }

    private:
      void run ()
      {
	scheduler::instance ().bind (m_name);
	while (true)
	  {
	    scheduler::instance ().park (scheduler::IDLE);
	    std::function<void ()> command;
	    {
	      std::unique_lock<std::mutex> lock (m_mutex);
	      if (m_commands.empty () && !m_stop && scheduler::instance ().off ())
		{
		  // after uninstall () park () returns at once: wait here for a command or the end, not spin
		  m_cv.wait (lock, [this] { return m_stop || !m_commands.empty (); });
		}
	      if (m_stop && m_commands.empty ())
		{
		  m_done = true;
		  return;
		}
	      if (m_commands.empty ())
		{
		  continue;
		}
	      command = std::move (m_commands.front ());
	      m_commands.pop_front ();
	    }
	    command ();
	    {
	      std::lock_guard<std::mutex> lock (m_mutex);
	      m_finished++;
	    }
	    m_cv.notify_all ();
	  }
      }

      std::string m_name;
      std::mutex m_mutex;
      std::condition_variable m_cv;	// a command posted or finished, or the end, after uninstall ()
      std::deque<std::function<void ()>> m_commands;
      unsigned long m_posted = 0, m_finished = 0;
      bool m_stop = false;
      std::atomic<bool> m_done { false };
      std::thread m_thread;
  };

  // An item that runs into its ctest TIMEOUT is killed with no trace of where it stood: a process still running after
  // MODEL_PATH_STACKS_AFTER seconds (45, under the items' TIMEOUT of 60) prints the stacks of all its threads (gdb).
  inline const bool stacks_on_hang = []
  {
    // read before main: a getenv on this thread races a test body's setenv, which may move environ
    const char *after = getenv ("MODEL_PATH_STACKS_AFTER");
    const int seconds = after != NULL ? atoi (after) : 45;
    std::thread ([seconds]
    {
      std::this_thread::sleep_for (std::chrono::seconds (seconds));
      char pid[16];
      snprintf (pid, sizeof (pid), "%d", (int) getpid ());
      fprintf (stderr, "model_path: process %s still runs, the stacks of its threads:\n", pid);
      fflush (NULL);
      const pid_t child = fork ();
      if (child == 0)
	{
	  execlp ("gdb", "gdb", "-p", pid, "-batch", "-nx", "-ex", "set pagination off", "-ex", "thread apply all bt 30",
		  (char *) NULL);
	  _exit (127);
	}
      if (child > 0)
	{
	  (void) waitpid (child, NULL, 0);
	}
    }).detach ();
    return true;
  } ();
}

#endif /* _MODEL_PATH_HPP_ */
