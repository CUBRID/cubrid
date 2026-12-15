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
 * test_class_lock_fp_paths.cpp - the fastpath of weak class locks driven along the paths of ClassLockFp
 *
 * The spec (tooling repository docs/tla/CBRD-27430-fp684, ClassLockFp.tla) and its refinement map (MAP.md) describe
 * how a weak class lock (IS, IX) stays in its transaction's hold list while the class's close count is 0, and how a
 * strong request, a release, a demotion and a reader of the holder list meet it. A path file is a TLC counterexample
 * of one cfg, or of a recorded run (ClassLockFpTrace: its steps are named by the logged event or Hidden, so the driver
 * takes each step's model action from the change of state). This test boots the server in-process on a database of its
 * own and runs each model transaction t<k> as an actor thread with a thread entry and a transaction of the server, in
 * the order of k, and the reader as actor k:
 *   Request is lock_object () on one class (conditional when the path ends the request by a timeout), a release
 *   (URead) is lock_unlock_all () for a commit, lock_unlock_object (force) for an early release that leaves a non2pl
 *   entry and lock_unlock_object_donot_move_to_non2pl () for a plain one, DLock is lock_demote_class_lock () and KStart
 *   is lock_class_has_other_writer (); GiveUp is a lock timeout the test sends (lock_force_thread_timeout_lock ()).
 *   Every other step lets the actor go on to the step site (LOCK_FP_STEP in
 *   lock_manager.c) where the code ends that step; a scan of the hold lists stops after the hold list of each model
 *   transaction. The allocation failures and the other thread of the transaction the model leaves open are the
 *   choices lockfp.fp_no_entry, lockfp.no_entry and lockfp.retry.
 * After every step the code's state is compared with the model's: fp, shg, shb, wm (and the waiters' order, wt), n2,
 * flag and cnt (less pdec, the counts the code drops inside the section that the model drops at GUnlock).
 *   - a witness path must be followed state by state;
 *   - a mutant path (the counterexample of the spec with a planted defect) must be left by the code before the end.
 *     The same test fails on a build with the defect planted (the mutant's patch).
 */

#include "model_path.hpp"

#include "boot_sr.h"
#include "critical_section.h"
#include "error_manager.h"
#include "lock_manager.h"
#include "log_impl.h"
#include "log_manager.h"
#include "message_catalog.h"
#include "oid.h"
#include "xserver_interface.h"
#include "system_parameter.h"
#include "thread_entry.hpp"
#include "thread_manager.hpp"
#include "tz_support.h"

#include "gtest/gtest.h"

#include <memory>
#include <set>

namespace
{
  std::string g_path_file;
  THREAD_ENTRY *g_boot_thread = nullptr;

  const char *database ()
  {
    const char *name = getenv ("LFP_PATHS_DB");
    return name != nullptr ? name : "lfppathsdb";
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
    // an error of a driven thread would dump its call stack through addr2line, longer than a step's wait (P25)
    prm_set_bool_value (PRM_ID_CALL_STACK_DUMP_ON_ERROR, false);
    prm_set_integer_list_value (PRM_ID_CALL_STACK_DUMP_ACTIVATION, NULL);
  }

  bool weak (const std::string &m)
  {
    return m == "IS" || m == "IX";
  }

  // lock_Conv as the model has it (SIX is X)
  std::string sup (const std::string &a, const std::string &b)
  {
    if (a == "none" || a == b)
      {
	return b;
      }
    if (b == "none")
      {
	return a;
      }
    return a == "IS" ? b : b == "IS" ? a : "X";
  }

  bool compat (const std::string &a, const std::string &b)
  {
    return a == "none" || b == "none" || (a == "IS" && b != "X") || (a == "IX" && (b == "IS" || b == "IX"))
	   || (a == "S" && (b == "IS" || b == "S"));
  }

  LOCK lock_of (const std::string &m)
  {
    return m == "IS" ? IS_LOCK : m == "IX" ? IX_LOCK : m == "S" ? S_LOCK : X_LOCK;
  }

  std::string mode_of (LOCK m)
  {
    switch (m)
      {
      case NULL_LOCK:
	return "none";
      case INCON_NON_TWO_PHASE_LOCK:
	return "incon";
      case IS_LOCK:
	return "IS";
      case IX_LOCK:
	return "IX";
      case S_LOCK:
	return "S";
      case SIX_LOCK:
      case X_LOCK:
	return "X";
      default:
	return "other(" + std::to_string ((int) m) + ")";
      }
  }

  std::string unquote (const std::string &s)
  {
    return s.size () >= 2 && s.front () == '"' ? s.substr (1, s.size () - 2) : s;
  }

  class class_lock_fp_driver
  {
    public:
      explicit class_lock_fp_driver (const model_path::path &p)
	: m_path (p)
	, m_mutant (unquote (p.constant ("Mutant")))
      {
	// "t<k>": the model names the transactions in the order of their indexes (a recorded run by its own indexes)
	for (int k = 1; k <= 9; k++)
	  {
	    const std::string t = "t" + std::to_string (k);
	    if (p.steps[0].state.count ("pc." + t) != 0)
	      {
		m_trans.push_back (t);
	      }
	  }
	// a class of the catalog (a lock timeout's message reads its name) whose close count is not the root class's:
	// the root's intention locks stay out of the model
	static const char *const classes[] = { "db_serial", "_db_index", "_db_attribute", "_db_domain", "db_user" };
	for (const char *name : classes)
	  {
	    OID oid;
	    if (xlocator_find_class_oid (g_boot_thread, name, &oid, NULL_LOCK) == LC_CLASSNAME_EXIST
		&& bridge_lock_fp_partition (&oid) != bridge_lock_fp_partition (oid_Root_class_oid))
	      {
		m_class = oid;
		break;
	      }
	  }
	std::vector<std::string> names = m_trans;
	names.push_back ("k");
	for (const std::string &name : names)
	  {
	    m_busy[name].reset (new std::atomic<bool> (false));
	    m_actor[name].reset (new model_path::actor (name));
	    m_actor[name]->post ([this, name]
	    {
	      TRAN_STATE state;
	      THREAD_ENTRY *e = claim ();
	      m_entry[name] = e;
	      m_tran[name] = logtb_assign_tran_index (e, NULL_TRANID, TRAN_ACTIVE, NULL, &state, TRAN_LOCK_INFINITE_WAIT,
						      TRAN_READ_COMMITTED);
	    });
	    m_site[name] = model_path::scheduler::IDLE;
	  }
	m_ok = !OID_ISNULL (&m_class);
	for (std::size_t k = 0; k < names.size (); k++)
	  {
	    // the code scans the hold lists in transaction order, the model in the order of the names t<k> (Idx)
	    m_ok = m_ok && m_tran[names[k]] != NULL_TRAN_INDEX && (k == 0 || m_tran[names[k]] > m_tran[names[k - 1]]);
	  }
	for (const std::string &t : m_trans)
	  {
	    m_scan_subject[bridge_lock_fp_tran_lock (m_tran[t])] = t;
	  }
	model_path::scheduler::instance ().set_choice ([this] (const std::string &choice, const void *subject, bool computed)
	{
	  return decide (choice, subject, computed);
	});
      }

      ~class_lock_fp_driver ()
      {
	model_path::scheduler::instance ().uninstall ();
	// a request the path left waiting for a lock, or that waits once its actor runs on, times out, so every actor's
	// command returns
	for (int round = 0; round < 500; round++)
	  {
	    bool busy = false;
	    for (auto &kv : m_busy)
	      {
		if (kv.second->load ())
		  {
		    busy = true;
		    if (m_entry[kv.first] != nullptr && m_entry[kv.first]->lockwait != NULL)
		      {
			lock_force_thread_timeout_lock (m_entry[kv.first]);
		      }
		  }
	      }
	    if (!busy)
	      {
		break;
	      }
	    std::this_thread::sleep_for (std::chrono::milliseconds (10));
	  }
	for (auto &a : m_actor)
	  {
	    a.second.reset ();
	  }
	for (auto &kv : m_entry)
	  {
	    end_tran (kv.second, m_tran[kv.first]);
	  }
      }

      // follows the path; returns the index of the first step the code did not follow, or steps.size ()
      std::size_t follow (std::string &why)
      {
	std::size_t i;
	if (!m_ok)
	  {
	    why = " no class of the catalog was found, the actors got no thread entry or no transaction, or their transactions"
		  " are not in the order of their names";
	    return 0;
	  }
	const bool trace = getenv ("MODEL_PATH_TRACE") != NULL;
	for (i = 1; i < m_path.steps.size (); i++)
	  {
	    if (trace)
	      {
		const std::pair<std::string, std::string> ap = action_of (i);
		std::cerr << "step " << m_path.steps[i].n << " " << m_path.steps[i].action << " = " << ap.first << " "
			  << ap.second << std::endl;
	      }
	    if (!take (i, why) || !compare (m_path.steps[i].state, why))
	      {
		if (trace)
		  {
		    std::cerr << model_path::scheduler::instance ().describe ();
		  }
		return i;
	      }
	  }
	return i;
      }

      // the claims the code's own state shows: C1 Compatible, C2 AllShared, C5 Non2plSeen
      bool invariants_hold (std::string &why)
      {
	read_code ();
	for (std::size_t a = 0; a < m_trans.size (); a++)
	  {
	    const code_tran &ca = m_code[m_trans[a]];
	    const std::string ga = ca.fp != "none" ? ca.fp : ca.shg;
	    for (std::size_t b = 0; b < m_trans.size (); b++)
	      {
		const code_tran &cb = m_code[m_trans[b]];
		const std::string gb = cb.fp != "none" ? cb.fp : cb.shg;
		if (a != b && !compat (ga, gb))
		  {
		    why = " " + m_trans[a] + " holds " + ga + " and " + m_trans[b] + " holds " + gb;
		    return false;
		  }
		if (a != b && ca.fp != "none" && cb.n2 != "none" && cb.n2 != "incon" && !compat (ca.fp, cb.n2))
		  {
		    why = " " + m_trans[a] + " holds " + ca.fp + " on the fastpath over the non2pl " + cb.n2 + " of " + m_trans[b];
		    return false;
		  }
	      }
	    if (ca.fp != "none" && ca.n2 != "none")
	      {
		why = " " + m_trans[a] + " holds a fastpath entry and a non2pl entry";
		return false;
	      }
	  }
	bool strong = false;
	for (const std::string &t : m_trans)
	  {
	    const code_tran &c = m_code[t];
	    const std::string *const modes[] = { &c.shg, &c.shb, &c.wm };
	    for (const std::string *m : modes)
	      {
		strong = strong || (*m != "none" && !weak (*m));
	      }
	  }
	for (const std::string &t : m_trans)
	  {
	    if (strong && m_code[t].fp != "none")
	      {
		why = " a strong mode is in the holder list while " + t + " holds " + m_code[t].fp + " on the fastpath";
		return false;
	      }
	  }
	return true;
      }

      // where the model deadlocks (C6), the code goes on: with no step site parking them, every actor's request
      // returns or waits for a lock (lock_suspend), and none hangs on a mutex
      bool goes_on ()
      {
	model_path::scheduler::instance ().uninstall ();
	for (int round = 0; round < 300; round++)
	  {
	    bool all = true;
	    for (auto &kv : m_busy)
	      {
		all = all && (!kv.second->load () || (m_entry[kv.first] != nullptr && m_entry[kv.first]->lockwait != NULL));
	      }
	    if (all)
	      {
		return true;
	      }
	    std::this_thread::sleep_for (std::chrono::milliseconds (10));
	  }
	return false;
      }

    private:
      struct code_tran
      {
	std::string fp, shg, shb, wm, n2;
	int wpos = 0;
	bool flag = false;
	int count = 0;
      };

      static THREAD_ENTRY *claim ()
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

      static void end_tran (THREAD_ENTRY *entry, int tran)
      {
	if (entry == nullptr || tran == NULL_TRAN_INDEX)
	  {
	    return;
	  }
	const int boot_tran = g_boot_thread->tran_index;
	g_boot_thread->tran_index = tran;
	(void) log_abort (g_boot_thread, tran);
	logtb_release_tran_index (g_boot_thread, tran);
	g_boot_thread->tran_index = boot_tran;
	entry->tran_index = NULL_TRAN_INDEX;
	entry->m_status = cubthread::entry::status::TS_DEAD;
      }

      // the choices of the code: which class and which hold lists the steps stop at, and the planted outcomes the
      // path's next step needs (each taken once)
      bool decide (const std::string &choice, const void *subject, bool computed)
      {
	if (choice == "lockfp.class")
	  {
	    return subject != nullptr && OID_EQ ((const OID *) subject, &m_class);
	  }
	if (choice == "lockfp.scan")
	  {
	    return m_scan_subject.count (subject) != 0;
	  }
	if (choice == "lockfp.fp_no_entry" || choice == "lockfp.no_entry" || choice == "lockfp.retry")
	  {
	    const std::string &who = model_path::scheduler::current ();
	    std::lock_guard<std::mutex> lock (m_planted_mutex);
	    auto it = m_planted.find (who + " " + choice);
	    if (it != m_planted.end () && subject != nullptr && OID_EQ ((const OID *) subject, &m_class))
	      {
		m_planted.erase (it);
		return true;
	      }
	    return computed;
	  }
	return computed;
      }

      void plant (const std::string &who, const std::string &choice)
      {
	std::lock_guard<std::mutex> lock (m_planted_mutex);
	m_planted.insert (who + " " + choice);
      }

      // lets the actor go on until it parks at target, passing the sites in pass; the actor at a site other than
      // target fails the step
      bool go (const std::string &who, const std::string &target, std::string &why,
	       const std::set<std::string> &pass = {}, std::function<void ()> command = nullptr)
      {
	std::string site;
	if (command)
	  {
	    std::atomic<bool> *busy = m_busy[who].get ();
	    busy->store (true);
	    site = m_actor[who]->post ([command, busy]
	    {
	      command ();
	      busy->store (false);
	    });
	  }
	else
	  {
	    site = model_path::scheduler::instance ().advance (who);
	  }
	while (pass.count (site) != 0)
	  {
	    site = model_path::scheduler::instance ().advance (who);
	  }
	m_site[who] = site;
	if (site != target)
	  {
	    why = " " + who + " stopped at " + (site.empty () ? "no site (it waits or runs)" : site) + ", not at " + target;
	    return false;
	  }
	return true;
      }

      // the request goes into the lock wait (lock_suspend) and parks nowhere
      bool suspend (const std::string &who, std::string &why)
      {
	const std::string site = model_path::scheduler::instance ().advance (who, std::chrono::milliseconds (200));
	if (!site.empty ())
	  {
	    m_site[who] = site;
	    why = " " + who + " stopped at " + site + ", not in the lock wait";
	    return false;
	  }
	for (int round = 0; round < 500; round++)
	  {
	    if (m_entry[who]->lockwait != NULL && m_entry[who]->resume_status == THREAD_LOCK_SUSPENDED)
	      {
		m_site[who] = "sleep";
		return true;
	      }
	    std::this_thread::sleep_for (std::chrono::milliseconds (10));
	  }
	why = " " + who + " is not in the lock wait";
	return false;
      }

      // a woken request runs to its next site by itself
      bool woken (const std::string &who, const std::string &target, std::string &why)
      {
	const std::string site = model_path::scheduler::instance ().site_of (who);
	m_site[who] = site;
	if (site != target)
	  {
	    why = " " + who + " woke to " + (site.empty () ? "no site" : site) + ", not to " + target;
	    return false;
	  }
	return true;
      }

      // the model action of step i and its process, from the change of state (a recorded run's path names its steps by
      // the logged event, or Hidden); "" for a step that changes nothing (a logged Ret)
      std::pair<std::string, std::string> action_of (std::size_t i) const
      {
	const std::map<std::string, std::string> &b = m_path.steps[i - 1].state;
	const std::map<std::string, std::string> &a = m_path.steps[i].state;
	for (const std::string &t : m_trans)
	  {
	    const std::string &from = b.at ("pc." + t);
	    const std::string &to = a.at ("pc." + t);
	    if (from == to)
	      {
		if (from == "r_scan" && b.at ("scan." + t) != a.at ("scan." + t))
		  {
		    return { "RScan", t };
		  }
		continue;
	      }
	    static const std::map<std::string, std::string> by_from =
	    {
	      { "f_lock", "FLock" }, { "f_read", "FRead" }, { "f_dec", "FDecide" }, { "s_cnt", "SCount" },
	      { "x_lock", "XLock" }, { "r_lock", "RLock" }, { "r_scan", "RScan" }, { "decide", "Decide" },
	      { "g_unl", "GUnlock" }, { "tmo", "GiveUpClean" }, { "end", "End" }, { "u_go", "UGo" },
	      { "ut_lock", "UTLock" }, { "ut_move", "UTMove" }, { "ur_lock", "URLock" }, { "ur_inc", "URInc" },
	      { "ur_dec", "URDec" }, { "ur_set", "USettle" }, { "u_fin", "UFin" }, { "d_dec", "DDec" }
	    };
	    if (from == "idle")
	      {
		return { to == "f_read" ? "Request" : to == "d_dec" ? "DLock" : "URead", t };
	      }
	    if (from == "sleep")
	      {
		return { to == "tmo" ? "GiveUp" : "Wake", t };
	      }
	    auto it = by_from.find (from);
	    return { it != by_from.end () ? it->second : "?" + from, t };
	  }
	const std::string &rfrom = b.at ("rpc");
	const std::string &rto = a.at ("rpc");
	if (rfrom != rto || b.at ("rscan") != a.at ("rscan"))
	  {
	    return { rfrom == "k_idle" ? "KStart" : rfrom == "k_lock" ? "KLock" : rfrom == "k_scan" ? "KScan"
		     : rfrom == "k_read" ? "KRead" : "KDec", "k" };
	  }
	if (b.at ("envCnt") != a.at ("envCnt"))
	  {
	    return { "Env", "" };
	  }
	return { "", "" };
      }

      std::string found (const std::map<std::string, std::string> &s, const std::string &t)
      {
	return s.at ("fp." + t) != "none" ? "fp" : s.at ("shg." + t) != "none" ? "sh" : "none";
      }

      bool fast_ok (const std::map<std::string, std::string> &s, const std::string &t)
      {
	const std::string &m = s.at ("req." + t);
	const bool zero = s.at ("sawZero." + t) == "TRUE" || m_mutant == "no_counter_check";
	const std::string o = found (s, t);
	return m_mutant != "always_slow" && weak (m)
	       && ((o == "none" && zero) || (o == "fp" && (sup (m, s.at ("fp." + t)) == s.at ("fp." + t) || zero)));
      }

      bool take (std::size_t i, std::string &why)
      {
	const model_path::step &st = m_path.steps[i];
	const std::map<std::string, std::string> &before = m_path.steps[i - 1].state;
	const std::map<std::string, std::string> &after = st.state;
	const std::pair<std::string, std::string> ap = action_of (i);
	const std::string &a = ap.first;
	const std::string &t = ap.second;
	const std::string IDLE = model_path::scheduler::IDLE;
	if (a.empty ())
	  {
	    return true;	// a logged event that changes no state (Ret, the Unlock of a request that gave up)
	  }
	auto pc = [&after, &t] ()
	{
	  return after.at ("pc." + t);
	};

	if (a == "Request")
	  {
	    const std::string m = after.at ("req." + t);
	    bool cond = false;
	    for (std::size_t j = i + 1; j < m_path.steps.size (); j++)
	      {
		const std::pair<std::string, std::string> n = action_of (j);
		if (n.second == t && n.first == "Request")
		  {
		    break;
		  }
		if (n.second == t && n.first == "Decide")
		  {
		    cond = m_path.steps[j].state.at ("ret." + t) == "timeout";
		    break;
		  }
	      }
	    THREAD_ENTRY *e = m_entry[t];
	    const OID *cls = &m_class;
	    return go (t, "lockfp.locked", why, {}, [e, cls, m, cond]
	    {
	      (void) lock_object (e, cls, oid_Root_class_oid, lock_of (m), cond ? LK_COND_LOCK : LK_UNCOND_LOCK);
	    });
	  }
	if (a == "FLock")
	  {
	    return go (t, "lockfp.locked", why);
	  }
	if (a == "FRead")
	  {
	    const std::string &m = before.at ("req." + t);
	    const std::string o = found (before, t);
	    if (pc () == "f_lock" || (weak (m) && (o == "none" || (o == "fp"
						   && sup (m, before.at ("fp." + t)) != before.at ("fp." + t)))))
	      {
		return go (t, "lockfp.read", why);
	      }
	    return true;	// no load: the code reads the count only for a weak request it may grant
	  }
	if (a == "FDecide")
	  {
	    const std::string o = found (before, t);
	    if ((pc () == "idle" || pc () == "end") && after.at ("ret." + t) == "granted")
	      {
		// on the fastpath, or the shared entry covers it with no res_mutex (LK_S_EXISTING_HOLDER's count)
		return o == "sh" ? go (t, IDLE, why, { "lockfp.refused" }) : go (t, IDLE, why);
	      }
	    if (fast_ok (before, t) && o == "none")
	      {
		plant (t, "lockfp.fp_no_entry");
	      }
	    return go (t, "lockfp.refused", why);
	  }
	if (a == "SCount")
	  {
	    return go (t, "lockfp.raised", why);
	  }
	if (a == "XLock")
	  {
	    return go (t, "lockfp.xres", why);
	  }
	if (a == "RLock")
	  {
	    return go (t, "lockfp.res", why);
	  }
	if (a == "RScan")
	  {
	    return before.at ("scan." + t).empty () ? true : go (t, "lockfp.scanned", why);
	  }
	if (a == "Decide")
	  {
	    const std::string &nxt = after.at ("nxt." + t);
	    const std::set<std::string> pass = pc () == "g_unl" ? std::set<std::string> { "lockfp.freed" } :
					       std::set<std::string> {};
	    if (nxt == "sleep")
	      {
		return suspend (t, why);
	      }
	    if (nxt == "f_lock")
	      {
		plant (t, "lockfp.retry");
		return go (t, "lockfp.retry", why);
	      }
	    if (after.at ("ret." + t) == "error")
	      {
		plant (t, "lockfp.no_entry");
	      }
	    return go (t, nxt == "end" ? "lockfp.ret" : IDLE, why, pass);
	  }
	if (a == "GUnlock")
	  {
	    // the code drops the counts inside the section, before the site of the next step; after a commit's removal
	    // of its non2pl entry the actor stands where that entry's free dropped its count
	    if (m_site[t] != "lockfp.freed")
	      {
		return true;
	      }
	    const std::string &nxt = after.at ("pc." + t);
	    return go (t, nxt == "end" ? "lockfp.ret" : IDLE, why);
	  }
	if (a == "GiveUp")
	  {
	    // a lock timeout, sent by the test's thread: the request releases its waiting entry
	    lock_force_thread_timeout_lock (m_entry[t]);
	    return woken (t, "lockfp.uread", why);
	  }
	if (a == "GiveUpClean")
	  {
	    const std::string &to = pc ();
	    const std::string &nxt = to == "g_unl" ? after.at ("nxt." + t) : to;
	    return go (t, nxt == "end" ? "lockfp.ret" : IDLE, why, { "lockfp.freed" });
	  }
	if (a == "Wake")
	  {
	    return woken (t, pc () == "end" ? "lockfp.ret" : IDLE, why);
	  }
	if (a == "End")
	  {
	    return go (t, IDLE, why);
	  }
	if (a == "URead")
	  {
	    const std::string kind = after.at ("kind." + t);
	    read_code ();
	    const int extra = std::max (0, m_code[t].count - 1);
	    const std::string held = m_code[t].fp != "none" ? m_code[t].fp : m_code[t].shg;
	    THREAD_ENTRY *e = m_entry[t];
	    const OID *cls = &m_class;
	    return go (t, "lockfp.uread", why, {}, [e, cls, kind, extra, held]
	    {
	      if (kind == "commit")
		{
		  lock_unlock_all (e);
		  return;
		}
	      // the requests before the last one only count the entry down
	      for (int k = 0; k <= extra; k++)
		{
		  if (kind == "non2pl")
		    {
		      lock_unlock_object (e, cls, oid_Root_class_oid, lock_of (held), true);
		    }
		  else
		    {
		      lock_unlock_object_donot_move_to_non2pl (e, cls, oid_Root_class_oid, lock_of (held));
		    }
		}
	    });
	  }
	if (a == "UGo")
	  {
	    return go (t, "lockfp.ugone", why);
	  }
	if (a == "URLock")
	  {
	    m_n2_pending.insert (t);
	    return go (t, "lockfp.unlinked", why);
	  }
	if (a == "URInc")
	  {
	    m_n2_pending.erase (t);
	    return after.at ("nxt." + t) == "new" ? go (t, "lockfp.n2counted", why) : true;
	  }
	if (a == "URDec")
	  {
	    return before.at ("flag." + t) == "TRUE" ? go (t, "lockfp.freed", why) : true;
	  }
	if (a == "USettle")
	  {
	    return go (t, IDLE, why);
	  }
	if (a == "UFin")
	  {
	    if (pc () == "g_unl")
	      {
		return go (t, "lockfp.freed", why);	// lock_remove_non2pl: the commit frees the non2pl entry
	      }
	    return m_site[t] == IDLE ? true : go (t, IDLE, why);
	  }
	if (a == "DLock")
	  {
	    const std::string to = before.at ("shg." + t) == "X" ? "IX" : "IS";
	    THREAD_ENTRY *e = m_entry[t];
	    const OID *cls = &m_class;
	    return go (t, "lockfp.lowered", why, {}, [e, cls, to]
	    {
	      LOCK ex;
	      (void) lock_demote_class_lock (e, cls, lock_of (to), &ex);
	    });
	  }
	if (a == "DDec")
	  {
	    return pc () == "ur_set" ? go (t, "lockfp.ddone", why) : go (t, IDLE, why, { "lockfp.ddone" });
	  }
	if (a == "KStart")
	  {
	    THREAD_ENTRY *e = m_entry["k"];
	    const OID *cls = &m_class;
	    return go ("k", "lockfp.kraised", why, {}, [e, cls]
	    {
	      (void) lock_class_has_other_writer (e, cls);
	    });
	  }
	if (a == "KLock")
	  {
	    return go ("k", "lockfp.kres", why);
	  }
	if (a == "KScan")
	  {
	    return before.at ("rscan").empty () ? true : go ("k", "lockfp.scanned", why);
	  }
	if (a == "KRead")
	  {
	    return go ("k", "lockfp.kread", why);
	  }
	if (a == "KDec")
	  {
	    return go ("k", IDLE, why);
	  }
	why = " the test does not drive " + a;
	return false;
      }

      void read_code ()
      {
	const int n = (int) m_trans.size ();
	std::vector<int> tran (n), wpos (n), count (n);
	std::vector<THREAD_ENTRY *> threads (n);
	std::vector<LOCK> fp (n), shg (n), shb (n), wm (n), n2 (n);
	bool flag[3] = { false, false, false };
	for (int k = 0; k < n; k++)
	  {
	    tran[k] = m_tran[m_trans[k]];
	    threads[k] = m_entry[m_trans[k]];
	  }
	bridge_lock_fp_state (&m_class, n, tran.data (), threads.data (), fp.data (), shg.data (), shb.data (), wm.data (),
			      wpos.data (),
			      n2.data (), flag, count.data (), &m_cnt);
	for (int k = 0; k < n; k++)
	  {
	    code_tran &c = m_code[m_trans[k]];
	    c.fp = mode_of (fp[k]);
	    c.shg = mode_of (shg[k]);
	    c.shb = mode_of (shb[k]);
	    c.wm = mode_of (wm[k]);
	    c.n2 = mode_of (n2[k]);
	    c.wpos = wpos[k];
	    c.flag = flag[k];
	    c.count = count[k];
	  }
      }

      bool compare (const std::map<std::string, std::string> &model, std::string &why)
      {
	read_code ();
	auto differs = [&why] (const std::string &name, const std::string &code, const std::string &want)
	{
	  if (code != want)
	    {
	      why = " " + name + " is " + code + " in the code, " + want + " in the model";
	      return true;
	    }
	  return false;
	};
	std::vector<std::pair<int, std::string>> code_queue, model_queue;
	for (const std::string &t : m_trans)
	  {
	    const code_tran &c = m_code[t];
	    const std::string &pc = model.at ("pc." + t);
	    // between the unlink of a released entry and its free: its non2pl entry is linked in URInc's code (the
	    // model sets n2 at URLock), its count is the freed entry's until URDec
	    const bool releasing = pc == "ur_inc" || pc == "ur_dec";
	    if (differs ("fp." + t, c.fp, model.at ("fp." + t)) || differs ("shg." + t, c.shg, model.at ("shg." + t))
		|| differs ("shb." + t, c.shb, model.at ("shb." + t)) || differs ("wm." + t, c.wm, model.at ("wm." + t))
		|| (m_n2_pending.count (t) == 0 && differs ("n2." + t, c.n2, model.at ("n2." + t)))
		|| (!releasing && differs ("flag." + t, c.flag ? "TRUE" : "FALSE", model.at ("flag." + t))))
	      {
		return false;
	      }
	    if (c.wpos != 0)
	      {
		code_queue.push_back ({ c.wpos, t });
	      }
	    if (model.at ("wt." + t) != "0")
	      {
		model_queue.push_back ({ std::stoi (model.at ("wt." + t)), t });
	      }
	  }
	std::sort (code_queue.begin (), code_queue.end ());
	std::sort (model_queue.begin (), model_queue.end ());
	for (std::size_t k = 0; k < code_queue.size () && k < model_queue.size (); k++)
	  {
	    if (differs ("the waiter at " + std::to_string (k + 1), code_queue[k].second, model_queue[k].second))
	      {
		return false;
	      }
	  }
	const int want = std::stoi (model.at ("cnt")) - std::stoi (model.at ("pdec"));
	return !differs ("cnt - pdec", std::to_string (m_cnt), std::to_string (want));
      }

      const model_path::path &m_path;
      const std::string m_mutant;
      std::vector<std::string> m_trans;
      OID m_class = OID_INITIALIZER;	// the class the transactions lock
      std::map<std::string, std::unique_ptr<std::atomic<bool>>> m_busy;	// a command of the actor runs
      std::map<std::string, std::unique_ptr<model_path::actor>> m_actor;
      std::map<std::string, THREAD_ENTRY *> m_entry;
      std::map<std::string, int> m_tran;
      std::map<std::string, std::string> m_site;	// where each actor is parked after its last step
      std::map<const void *, std::string> m_scan_subject;
      std::mutex m_planted_mutex;
      std::multiset<std::string> m_planted;
      std::map<std::string, code_tran> m_code;
      std::set<std::string> m_n2_pending;	// past URLock, before URInc
      int m_cnt = 0;
      bool m_ok = false;
  };
}

TEST (ClassLockFpPath, Follow)
{
  model_path::path p = model_path::load (g_path_file);
  ASSERT_FALSE (p.steps.empty ()) << g_path_file;
  ASSERT_NO_FATAL_FAILURE (boot ());
  model_path::scheduler::instance ().install ({ "lockfp." });

  std::string why;
  std::size_t followed;
  bool holds;
  {
    class_lock_fp_driver d (p);
    followed = d.follow (why);
    if (followed == p.steps.size () && p.expect.find ("deadlock") != std::string::npos)
      {
	if (!d.goes_on ())
	  {
	    // the actors hang on each other's mutexes: no teardown can end them
	    std::cout << p.cfg << ": the code deadlocks where the model does" << std::endl;
	    fflush (NULL);
	    _exit (1);
	  }
	followed = p.steps.size () - 1;
	why = " the code goes on where the model deadlocks";
      }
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
      std::cerr << "usage: test_class_lock_fp_paths <path file>" << std::endl;
      return 2;
    }
  g_path_file = argv[1];
  return RUN_ALL_TESTS ();
}
