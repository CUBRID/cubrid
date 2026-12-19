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
 * test_slot_lend_paths.cpp - the concurrency slot pool driven along the paths of the SlotLend spec
 *
 * The spec (tooling repository docs/tla/CBRD-27430-slot, SlotLend.tla) and its refinement map (MAP.md) describe one
 * core's slot pool, the sessions that enter and leave requests on it, the slot daemon, and one lock. A path file is a
 * TLC counterexample of one cfg. This test runs every session and the daemon as an actor thread, lets each model step
 * happen at the code sites MAP.md names (UNIT_TEST_STEP in concurrency_slot.cpp and thread_entry.cpp), and after every
 * step compares the pool and the thread entries with the model's state:
 *   - a witness path, or the path of a pass cfg, must be followed state by state;
 *   - a mutant path (the counterexample of a spec with a planted defect) must be left by the code before the end:
 *     the original code takes a different step at the defect, and the code's state there keeps every invariant.
 *     The same test fails on a build with the defect planted (the mutant's patch), which follows the path to the end.
 */

#include "model_path.hpp"

#include "concurrency_slot.hpp"
#include "thread_entry.hpp"

#include "gtest/gtest.h"

#include <algorithm>
#include <deque>
#include <memory>
#include <set>

namespace
{
  std::string g_path_file;

  using cubthread::concurrency_slot;
  using cubthread::concurrency_slot_pool;

  struct session
  {
    std::string name;
    std::unique_ptr<cubthread::entry> entry;
    std::unique_ptr<model_path::actor> thread;
    cubthread::entry::status ext_status = cubthread::entry::status::TS_RUN;	// thread_slot_wait_begin's out values
    void *ext_holder = nullptr;
    bool ext_remote = false;	// thread_slot_remote_wait_begin (the PL server's receive)
  };

  // a slot that left the pool's lists: carried by an actor between two lock sections (MAP.md fly, poke, hand)
  struct carried
  {
    std::string actor;
    bool local;		// the slot is in the actor's local; false: a wake left it in the pool (poke)
  };

  class slot_lend_driver
  {
    public:
      explicit slot_lend_driver (const model_path::path &p)
	: m_path (p)
	, m_slots (std::stoul (p.constant ("Slots")))
	, m_pool (nullptr, m_core_mutex)
      {
	m_pool.initialize (nullptr, m_slots);
	for (const std::string &name : model_path::split (strip_braces (p.constant ("Sessions")), ','))
	  {
	    add_session (trim (name));
	  }
	m_daemon_entry.reset (new cubthread::entry ());
	m_daemon_entry->m_status = cubthread::entry::status::TS_RUN;
	m_daemon.reset (new model_path::actor ("daemon"));
	model_path::scheduler::instance ().set_choice ([this] (const std::string &choice, const void *subject, bool computed)
	{
	  return decide (choice, subject, computed);
	});
      }

      ~slot_lend_driver ()
      {
	model_path::scheduler::instance ().uninstall ();
	for (session &s : m_sessions)
	  {
	    // a thread left in a wait by a failed path: wake it so that it can end
	    thread_wakeup (s.entry.get (), THREAD_RESUME_DUE_TO_INTERRUPT);
	  }
	m_daemon.reset ();
	for (session &s : m_sessions)
	  {
	    s.thread.reset ();
	    s.entry->m_slot = nullptr;
	    s.entry->m_status = cubthread::entry::status::TS_DEAD;
	  }
	m_daemon_entry->m_status = cubthread::entry::status::TS_DEAD;
      }

      // follows the path; returns the index of the first step the code did not follow, or steps.size ()
      std::size_t follow (std::string &why)
      {
	std::size_t i;
	// a reject path keeps the states of the run it dropped an event from: only whether the code can take the
	// remaining steps counts
	const bool states = m_path.expect.compare (0, 6, "reject") != 0;
	if (states && !compare (m_path.steps[0].state, why))
	  {
	    return 0;
	  }
	const bool trace = getenv ("MODEL_PATH_TRACE") != NULL;
	for (i = 1; i < m_path.steps.size (); i++)
	  {
	    if (trace)
	      {
		std::cerr << "step " << m_path.steps[i].n << " " << m_path.steps[i].action << " " << m_path.steps[i].who ()
			  << std::endl;
	      }
	    if (!take (m_path.steps[i - 1], m_path.steps[i], why) || (states && !compare (m_path.steps[i].state, why)))
	      {
		return i;
	      }
	  }
	return i;
      }

      // A liveness counterexample that ends in stuttering claims that no weakly fair action can move from its last
      // state. The code is given the fair actions the test drives itself: time passes for every waiting request,
      // the daemon copies the request list, takes every slot it may and releases what it took, and adds a stall
      // slot while a request waits and the model allows one more. Returns whether the code's state moved.
      bool probe_fair_actions (std::string &note)
      {
	std::map<std::string, std::string> before = code_state ();
	std::string why;
	for (session &s : m_sessions)
	  {
	    m_aged.insert (s.name);
	  }
	static const std::set<std::string> rel = { "rel.popped", "rel.gave", "rel.missed" };
	if (!drain_to_idle ("daemon", why))
	  {
	    note = why;
	    return false;
	  }
	std::string site = post ("daemon", [this] { m_snap = m_pool.get_request_entries (); });
	run_to ("daemon", site, none_sites (), { model_path::scheduler::IDLE }, why);
	for (cubthread::entry *e : std::vector<cubthread::entry *> (m_snap))
	  {
	    site = post ("daemon", [this, e]
	    {
	      std::unique_ptr<concurrency_slot> slot = concurrency_slot_pool::bridge_steal (e);
	      if (slot)
		{
		  m_stolen.push_back (std::move (slot));
		}
	    });
	    run_to ("daemon", site, none_sites (), { model_path::scheduler::IDLE }, why);
	  }
	while (!m_stolen.empty ())
	  {
	    concurrency_slot *raw = m_stolen.back ().release ();
	    m_stolen.pop_back ();
	    site = post ("daemon", [this, raw] { m_pool.release_slot (std::unique_ptr<concurrency_slot> (raw)); });
	    run_to ("daemon", site, rel, { model_path::scheduler::IDLE }, why);
	  }
	concurrency_slot_pool::slot_pool_state st;
	m_pool.bridge_state (st);
	if (st.has_waiter && st.available == 0
	    && st.target_count - m_slots < std::stoul (m_path.constant ("MaxStall")))
	  {
	    std::size_t target = st.target_count + 1;
	    site = post ("daemon", [this, target] { m_pool.adjust_concurrency (target); });
	    run_to ("daemon", site, rel, { model_path::scheduler::IDLE }, why);
	  }
	std::map<std::string, std::string> after = code_state ();
	for (const auto &kv : after)
	  {
	    if (before[kv.first] != kv.second)
	      {
		note += " " + kv.first + ": " + before[kv.first] + " -> " + kv.second + ";";
	      }
	  }
	return !note.empty ();
      }

      static const std::set<std::string> &none_sites ()
      {
	static const std::set<std::string> none;
	return none;
      }

      // the invariants of the spec that the code's own state can show (Conserved, CapOK, RegOK for idle sessions)
      bool invariants_hold (std::string &why)
      {
	concurrency_slot_pool::slot_pool_state st;
	m_pool.bridge_state (st);
	std::size_t holders = 0;
	for (session &s : m_sessions)
	  {
	    holders += s.entry->m_slot ? 1 : 0;
	  }
	std::size_t in_hand = carried_slots ();
	if (st.available + holders + in_hand != st.slot_count)
	  {
	    why = "Conserved: available " + std::to_string (st.available) + " + holders " + std::to_string (holders)
		  + " + carried " + std::to_string (in_hand) + " != slot count " + std::to_string (st.slot_count);
	    return false;
	  }
	if (holders > st.slot_count)
	  {
	    why = "CapOK: holders " + std::to_string (holders) + " > slot count " + std::to_string (st.slot_count);
	    return false;
	  }
	return true;
      }

    private:
      static std::string trim (std::string s)
      {
	s.erase (0, s.find_first_not_of (' '));
	s.erase (s.find_last_not_of (' ') + 1);
	return s;
      }
      static std::string strip_braces (std::string s)
      {
	s.erase (std::remove_if (s.begin (), s.end (), [] (char c)
	{
	  return c == '{' || c == '}' || c == '"';
	}), s.end ());
	return s;
      }

      void add_session (const std::string &name)
      {
	session s;
	s.name = name;
	s.entry.reset (new cubthread::entry ());
	s.entry->m_status = cubthread::entry::status::TS_RUN;
	s.thread.reset (new model_path::actor (name));
	m_sessions.push_back (std::move (s));
      }

      session &sess (const std::string &name)
      {
	for (session &s : m_sessions)
	  {
	    if (s.name == name)
	      {
		return s;
	      }
	  }
	throw std::runtime_error ("no session " + name);
      }

      const std::string *name_of (const void *entry_p)
      {
	for (session &s : m_sessions)
	  {
	    if (s.entry.get () == entry_p)
	      {
		return &s.name;
	      }
	  }
	return nullptr;
      }

      // the model leaves time open: a request is young until Age, a lock wait expires when the daemon steals
      bool decide (const std::string &choice, const void *subject, bool computed)
      {
	const std::string *name = name_of (subject);
	if (name == nullptr)
	  {
	    return computed;
	  }
	if (choice == "slot.young")
	  {
	    bool young = m_aged.count (*name) == 0;
	    m_young[model_path::scheduler::current ()] = young;
	    return young;
	  }
	if (choice == "slot.wait_expired")
	  {
	    return true;	// the daemon steals only along a path step Steal(s)
	  }
	return computed;
      }

      // moves an actor until it parks at one of `finals`, through the sites in `passes`
      bool run_to (const std::string &actor, const std::string &first, const std::set<std::string> &passes,
		   const std::set<std::string> &finals, std::string &why)
      {
	std::string site = first;
	for (int hops = 0; hops < 8; hops++)
	  {
	    if (site.empty ())
	      {
		why = actor + " did not reach a step site (blocked in the code)";
		return false;
	      }
	    observe (actor, site);
	    if (finals.count (site))
	      {
		m_site[actor] = site;
		return true;
	      }
	    if (!passes.count (site))
	      {
		why = actor + " stopped at " + site;
		return false;
	      }
	    site = model_path::scheduler::instance ().advance (actor);
	  }
	why = actor + " did not settle";
	return false;
      }

      // what the actor carries in its locals at the site it parked at: a popped waiter's slot unless the release only
      // wakes it (a young request), kept by a give that found the waiter gone, gone with a give or at the call's end
      void observe (const std::string &actor, const std::string &site)
      {
	if (site == "rel.popped")
	  {
	    auto it = m_young.find (actor);
	    m_carry[actor] = it == m_young.end () || !it->second;
	    m_young.erase (actor);
	  }
	else if (site != "rel.missed")
	  {
	    m_carry[actor] = false;
	  }
      }

      std::size_t carried_slots ()
      {
	std::size_t n = m_stolen.size ();
	for (const auto &c : m_carry)
	  {
	    n += c.second ? 1 : 0;
	  }
	return n;
      }

      // an actor whose model step is done may still be at a site after which only its call returns (no state change)
      bool drain_to_idle (const std::string &actor, std::string &why)
      {
	static const std::set<std::string> silent = { "rel.gave", "enter.done", "leave.done", "suspend.done" };
	std::string site = m_site.count (actor) ? m_site[actor] : model_path::scheduler::IDLE;
	if (site == model_path::scheduler::IDLE)
	  {
	    return true;
	  }
	if (!silent.count (site))
	  {
	    // a slot it released is still on its way (rel.popped, rel.missed): the model step that delivers it comes first
	    why = actor + " is asked for its next step while parked at " + site;
	    return false;
	  }
	return run_to (actor, model_path::scheduler::instance ().advance (actor), silent,
	{ model_path::scheduler::IDLE }, why);
      }

      std::string post (const std::string &actor, std::function<void ()> command)
      {
	model_path::actor *a = actor == "daemon" ? m_daemon.get () : sess (actor).thread.get ();
	return a->post (std::move (command));
      }

      static std::set<std::string> tokens (const std::map<std::string, std::string> &st, const std::string &var)
      {
	std::set<std::string> out;
	auto it = st.find (var);
	if (it != st.end ())
	  {
	    for (const std::string &t : model_path::split (it->second, ','))
	      {
		out.insert (t);
	      }
	  }
	return out;
      }

      // book the slots an actor's step put in flight (popped waiters) or took out of flight
      void book (const model_path::step &from, const model_path::step &to, const std::string &actor)
      {
	for (const char *var :
	     { "fly", "poke"
	     })
	  {
	    std::set<std::string> a = tokens (from.state, var), b = tokens (to.state, var);
	    for (const std::string &t : b)
	      {
		if (!a.count (t))
		  {
		    m_flight[std::string (var) + ":" + t] = actor;
		  }
	      }
	    for (const std::string &t : a)
	      {
		if (!b.count (t))
		  {
		    m_flight.erase (std::string (var) + ":" + t);
		  }
	      }
	  }
      }

      std::string carrier_of (const model_path::step &from, const model_path::step &to, const char *var)
      {
	std::set<std::string> a = tokens (from.state, var), b = tokens (to.state, var);
	for (const std::string &t : a)
	  {
	    if (!b.count (t))
	      {
		auto it = m_flight.find (std::string (var) + ":" + t);
		return it == m_flight.end () ? std::string () : it->second;
	      }
	  }
	return std::string ();
      }

      static int num (const std::map<std::string, std::string> &st, const std::string &key)
      {
	auto it = st.find (key);
	return it == st.end () ? 0 : std::stoi (it->second);
      }

      // a step of the trace spec that the build does not log (Hidden: SlotLendTrace.tla), named by what it changed
      static std::string hidden_action (const model_path::step &from, const model_path::step &to, std::string &who)
      {
	auto changed = [&] (const std::string &key)
	{
	  auto f = from.state.find (key), t = to.state.find (key);
	  return f != from.state.end () && t != to.state.end () && f->second != t->second;
	};
	if (changed ("snap"))
	  {
	    return "Snap";
	  }
	for (const std::string &k : to.keys)
	  {
	    who = k;
	    if (changed ("aged." + k))
	      {
		return "Age";
	      }
	    if (changed ("rs." + k))
	      {
		return "Interrupt";
	      }
	    if (changed ("lres." + k) && to.state.at ("lres." + k) != "granted")
	      {
		return "LockTimeout";
	      }
	    if (changed ("left." + k) && num (to.state, "left." + k) > num (from.state, "left." + k))
	      {
		return "Renew";
	      }
	  }
	who = to.keys.empty () ? std::string () : to.keys[0];
	if (changed ("owner"))
	  {
	    return from.state.at ("owner") == "none" ? "LockFree" : "Unlock";
	  }
	return "Plain";
      }

      // the model step `to` taken in the code
      bool take (const model_path::step &from, const model_path::step &to, std::string &why)
      {
	std::string s = to.who ();
	std::string a = to.action;
	// the handoff age the model has reached for each waiting request before this step (Age sets it, a wake clears it)
	m_aged.clear ();
	for (session &x : m_sessions)
	  {
	    auto it = from.state.find ("aged." + x.name);
	    if (it != from.state.end () && it->second == "TRUE")
	      {
		m_aged.insert (x.name);
	      }
	  }
	if (a == "Hidden")
	  {
	    a = hidden_action (from, to, s);
	  }
	else if (a == "Acq")
	  {
	    a = "WakeLock";	// the lock wait's end that takes the slot back (SlotLendTrace.tla)
	  }
	static const std::set<std::string> none;
	static const std::set<std::string> woken = { "slot.woken", "suspend.woken" };
	static const std::set<std::string> ends = { "enter.done", "suspend.done", "slot.wait", "rel.popped",
						    model_path::scheduler::IDLE
						  };

	if (a == "Enter")
	  {
	    cubthread::entry *e = sess (s).entry.get ();
	    if (!drain_to_idle (s, why))
	      {
		return false;
	      }
	    std::string site = post (s, [this, e] { m_pool.enter_request (e); });
	    if (!run_to (s, site, none, { "enter.done", "slot.wait" }, why))
	      {
		return false;
	      }
	  }
	else if (a == "WakeGiven" || a == "WakeRetry" || a == "WakeIntr")
	  {
	    std::string site = model_path::scheduler::instance ().advance (s);
	    if (!run_to (s, site, woken, ends, why))
	      {
		return false;
	      }
	  }
	else if (a == "Plain" || a == "LockFree" || a == "Sleep" || a == "Age" || a == "Terminating" || a == "Renew")
	  {
	  }
	else if (a == "LockWait")
	  {
	    cubthread::entry *e = sess (s).entry.get ();
	    if (!drain_to_idle (s, why))
	      {
		return false;
	      }
	    std::string site = post (s, [e] ()
	    {
	      thread_lock_entry (e);
	      thread_suspend_wakeup_and_unlock_entry (e, THREAD_LOCK_SUSPENDED);
	    });
	    if (!run_to (s, site, none, { "suspend.wait" }, why))
	      {
		return false;
	      }
	  }
	else if (a == "Unlock")
	  {
	    // the lock manager grants the lock to the waiter the model names
	    for (session &w : m_sessions)
	      {
		auto f = from.state.find ("lres." + w.name), t = to.state.find ("lres." + w.name);
		if (f != from.state.end () && t != to.state.end () && f->second == "wait" && t->second == "granted")
		  {
		    thread_wakeup (w.entry.get (), THREAD_LOCK_RESUMED);
		  }
	      }
	  }
	else if (a == "LockTimeout")
	  {
	    auto t = to.state.find ("lres." + s);
	    thread_wakeup (sess (s).entry.get (),
			   t != to.state.end () && t->second == "timeout" ? THREAD_RESUME_DUE_TO_INTERRUPT : THREAD_LOCK_RESUMED);
	  }
	else if (a == "WakeLock")
	  {
	    std::string site = model_path::scheduler::instance ().advance (s);
	    if (!run_to (s, site, woken, { "suspend.done", "slot.wait", "rel.popped" }, why))
	      {
		return false;
	      }
	  }
	else if (a == "ExtWait")
	  {
	    session &x = sess (s);
	    if (!drain_to_idle (s, why))
	      {
		return false;
	      }
	    auto it = to.state.find ("pc." + s);
	    x.ext_remote = it != to.state.end () && it->second == "remotewait";
	    std::string site = post (s, [&x]
	    {
	      if (x.ext_remote)
		{
		  thread_slot_remote_wait_begin (x.entry.get (), x.ext_holder);
		}
	      else
		{
		  thread_slot_wait_begin (x.entry.get (), x.ext_status, x.ext_holder);
		}
	    });
	    if (!run_to (s, site, none, { model_path::scheduler::IDLE }, why))
	      {
		return false;
	      }
	  }
	else if (a == "ExtEnd")
	  {
	    session &x = sess (s);
	    std::string site = post (s, [&x]
	    {
	      if (x.ext_remote)
		{
		  thread_slot_remote_wait_end (x.entry.get (), x.ext_holder);
		}
	      else
		{
		  thread_slot_wait_end (x.entry.get (), x.ext_status, x.ext_holder);
		}
	    });
	    if (!run_to (s, site, none, { "slot.wait", model_path::scheduler::IDLE }, why))
	      {
		return false;
	      }
	  }
	else if (a == "Interrupt")
	  {
	    thread_wakeup (sess (s).entry.get (), THREAD_RESUME_DUE_TO_INTERRUPT);
	  }
	else if (a == "LeaveTake")
	  {
	    cubthread::entry *e = sess (s).entry.get ();
	    if (!drain_to_idle (s, why))
	      {
		return false;
	      }
	    std::string site = post (s, [this, e] { m_pool.leave_request (e); });
	    if (!run_to (s, site, none, { "leave.took" }, why))
	      {
		return false;
	      }
	  }
	else if (a == "LeaveRel")
	  {
	    std::string site = model_path::scheduler::instance ().advance (s);
	    if (!run_to (s, site, none, { "leave.done", "rel.popped" }, why))
	      {
		return false;
	      }
	  }
	else if (a == "Give" || a == "Poke")
	  {
	    std::string actor = carrier_of (from, to, a == "Give" ? "fly" : "poke");
	    if (actor.empty ())
	      {
		why = a + ": no actor carries the slot";
		return false;
	      }
	    std::string site = model_path::scheduler::instance ().advance (actor);
	    if (!run_to (actor, site, none, { "rel.gave", "rel.missed" }, why))
	      {
		return false;
	      }
	    if (num (to.state, "hand") > num (from.state, "hand"))
	      {
		// the waiter was gone: a give keeps the slot in its local, a wake left it in the pool
		m_carried.push_back (carried { actor, a == "Give" });
	      }
	    book (from, to, actor);
	    return true;
	  }
	else if (a == "PopHand")
	  {
	    if (!m_carried.empty ())
	      {
		carried c = m_carried.front ();
		m_carried.pop_front ();
		std::string site = model_path::scheduler::instance ().advance (c.actor);
		static const std::set<std::string> after = { "rel.popped", "enter.done", "leave.done", "suspend.done",
							     model_path::scheduler::IDLE
							   };
		if (!run_to (c.actor, site, none, after, why))
		  {
		    return false;
		  }
		book (from, to, c.actor);
		return true;
	      }
	    if (m_stolen.empty ())
	      {
		why = "PopHand: no slot in hand";
		return false;
	      }
	    std::unique_ptr<concurrency_slot> slot = std::move (m_stolen.back ());
	    m_stolen.pop_back ();
	    concurrency_slot *raw = slot.release ();
	    std::string site = post ("daemon", [this, raw] { m_pool.release_slot (std::unique_ptr<concurrency_slot> (raw)); });
	    if (!run_to ("daemon", site, none, { "rel.popped", model_path::scheduler::IDLE }, why))
	      {
		return false;
	      }
	    book (from, to, "daemon");
	    return true;
	  }
	else if (a == "Snap")
	  {
	    if (!drain_to_idle ("daemon", why))
	      {
		return false;
	      }
	    std::string site = post ("daemon", [this] { m_snap = m_pool.get_request_entries (); });
	    if (!run_to ("daemon", site, none, { model_path::scheduler::IDLE }, why))
	      {
		return false;
	      }
	  }
	else if (a == "Steal")
	  {
	    cubthread::entry *e = sess (s).entry.get ();
	    if (std::find (m_snap.begin (), m_snap.end (), e) == m_snap.end () || !drain_to_idle ("daemon", why))
	      {
		why = why.empty () ? "Steal: " + s + " is not in the daemon's copy of the request entries" : why;
		return false;
	      }
	    std::string site = post ("daemon", [this, e]
	    {
	      std::unique_ptr<concurrency_slot> slot = concurrency_slot_pool::bridge_steal (e);
	      if (slot)
		{
		  m_stolen.push_back (std::move (slot));
		}
	    });
	    if (!run_to ("daemon", site, none, { model_path::scheduler::IDLE }, why))
	      {
		return false;
	      }
	  }
	else if (a == "Expand" || a == "Shrink")
	  {
	    if (!drain_to_idle ("daemon", why))
	      {
		return false;
	      }
	    concurrency_slot_pool::slot_pool_state st;
	    m_pool.bridge_state (st);
	    if (a == "Expand" && (!st.has_waiter || st.available != 0))
	      {
		// el try_expand_for_queued_task adds a stall slot only for waiting work (has_waiting_work ()) while no
		// slot is free
		why = st.has_waiter ? "Expand: a slot is free in the code" : "Expand: no waiting work in the code";
		return false;
	      }
	    std::size_t target = m_slots + num (to.state, "stall");
	    std::string site = post ("daemon", [this, target] { m_pool.adjust_concurrency (target); });
	    if (!run_to ("daemon", site, none, { "rel.popped", model_path::scheduler::IDLE }, why))
	      {
		return false;
	      }
	    book (from, to, "daemon");
	    return true;
	  }
	else
	  {
	    why = "no code step for the action " + a;
	    return false;
	  }
	book (from, to, s);
	return true;
      }

      // the code's state in the model's terms, compared with the path's state after a step
      bool compare (const std::map<std::string, std::string> &model, std::string &why)
      {
	std::map<std::string, std::string> code = code_state ();
	std::string model_inflight = std::to_string (num (model, "avail") + num (model, "hand")
				     + (int) tokens (model, "fly").size ());
	why.clear ();
	for (const auto &kv : code)
	  {
	    std::string want;
	    if (kv.first == "avail+inflight")
	      {
		want = model_inflight;
	      }
	    else
	      {
		auto it = model.find (kv.first);
		if (it == model.end ())
		  {
		    continue;
		  }
		want = it->second;
	      }
	    if (kv.second != want)
	      {
		why += " " + kv.first + ": code " + kv.second + ", model " + want + ";";
	      }
	  }
	return why.empty ();
      }

      std::map<std::string, std::string> code_state ()
      {
	concurrency_slot_pool::slot_pool_state st;
	m_pool.bridge_state (st);
	std::map<std::string, std::string> code;
	auto count_in = [] (const std::vector<cubthread::entry *> &v, cubthread::entry *e)
	{
	  return std::to_string (std::count (v.begin (), v.end (), e));
	};
	std::vector<std::string> reg;
	std::size_t holders = 0;
	for (session &s : m_sessions)
	  {
	    cubthread::entry *e = s.entry.get ();
	    code["has." + s.name] = e->m_slot ? "TRUE" : "FALSE";
	    code["wflag." + s.name] = concurrency_slot_pool::bridge_slot_waiting (e) ? "TRUE" : "FALSE";
	    code["rq." + s.name] = count_in (st.request_wait_queue, e);
	    code["wq." + s.name] = count_in (st.wait_queue, e);
	    switch (e->resume_status)
	      {
	      case THREAD_CONCURRENCY_SLOT_SUSPENDED:
		code["rs." + s.name] = "susp";
		break;
	      case THREAD_CONCURRENCY_SLOT_RESUMED:
		code["rs." + s.name] = e->m_slot ? "resumed" : "retry";
		break;
	      case THREAD_RESUME_DUE_TO_INTERRUPT:
		// an interrupt of a lock wait is the lock's timeout (lres), not a slot wait's resume status
		code["rs." + s.name] = m_site[s.name] == "slot.wait" ? "intr" : "none";
		break;
	      default:
		code["rs." + s.name] = "none";
		break;
	      }
	    if (std::find (st.request_entries.begin (), st.request_entries.end (), e) != st.request_entries.end ())
	      {
		reg.push_back (s.name);
	      }
	    holders += e->m_slot ? 1 : 0;
	  }
	std::sort (reg.begin (), reg.end ());
	std::string regs;
	for (const std::string &r : reg)
	  {
	    regs += (regs.empty () ? "" : ",") + r;
	  }
	code["reg"] = regs;
	code["total"] = std::to_string (st.slot_count);
	code["stall"] = std::to_string (st.target_count - m_slots);
	code["avail+inflight"] = std::to_string (st.available + carried_slots ());
	return code;
      }

      const model_path::path &m_path;
      std::size_t m_slots;
      std::mutex m_core_mutex;
      concurrency_slot_pool m_pool;
      std::vector<session> m_sessions;
      std::unique_ptr<cubthread::entry> m_daemon_entry;
      std::unique_ptr<model_path::actor> m_daemon;
      std::map<std::string, std::string> m_site;		// the site each actor is parked at after its last step
      std::map<std::string, std::string> m_flight;	// "fly:s2:1" / "poke:s2:1" -> the actor that carries it
      std::deque<carried> m_carried;			// hand: slots a releaser carries to its next loop round
      std::vector<std::unique_ptr<concurrency_slot>> m_stolen;	// hand: slots the daemon took
      std::vector<cubthread::entry *> m_snap;
      std::set<std::string> m_aged;
      std::map<std::string, bool> m_young;		// the last "slot.young" choice of a releasing actor
      std::map<std::string, bool> m_carry;		// the actor holds a slot in its locals
  };
}

TEST (SlotLendPath, Follow)
{
  bool stutters;
  model_path::path p = model_path::load (g_path_file);
  ASSERT_FALSE (p.steps.empty ()) << g_path_file;
  model_path::scheduler::instance ().install ();

  std::string why;
  std::size_t followed;
  bool holds;
  {
    slot_lend_driver d (p);
    followed = d.follow (why);
    // a lasso that ends in stuttering and was followed to its end: do the fair actions move the code?
    stutters = p.loop_to > 0 && p.lasso_end == p.steps.size () && followed == p.steps.size ();
    if (stutters)
      {
	std::string moved;
	if (d.probe_fair_actions (moved))
	  {
	    followed = p.steps.size () - 1;	// the code leaves the last state: not the starving run
	    why = " after the last state the fair actions moved the code:" + moved;
	  }
      }
    std::string inv;
    holds = d.invariants_hold (inv);
    if (!holds)
      {
	why += " | invariant: " + inv;
      }
  }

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
      std::cerr << "usage: test_slot_lend_paths <path file>" << std::endl;
      return 2;
    }
  g_path_file = argv[1];
  return RUN_ALL_TESTS ();
}
