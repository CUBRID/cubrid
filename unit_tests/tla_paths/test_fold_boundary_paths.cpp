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
 * test_fold_boundary_paths.cpp - a session thread's in-process calls driven along the paths of FoldBoundary
 *
 * The spec (tooling repository docs/tla/CBRD-27430-A3, FoldBoundary.tla) and its refinement map (MAP.md) describe
 * what enter_server () and exit_server () do around each call of a folded session's client half. A path file is a
 * TLC counterexample of one cfg. This test boots the server in-process on a database of its own and runs the
 * session as an actor thread S with a thread entry and a transaction of the server:
 *   StmtStart is db_invalidate_mvcc_snapshot_before_statement (); Enter and Exit of a read call are enter_server ()
 *   and exit_server () (through their bridges), Read is logtb_get_mvcc_snapshot (), LockWait a lock request against
 *   a lock the holder H keeps, OtherErr an er_set (); a call of another kind is the client function itself
 *   (tran_lock_rep_read (), locator_find_lockhint_class_oids (), thread_kill_or_interrupt_tran (),
 *   tran_server_commit ()) parked at its step sites: after its enter (Enter), after each kill (KillStep), after its
 *   server step (RRLock, CommitStep), and its return
 *   is Exit. Inside a lockhint call the lookup's lock wait and error are a lock request and an er_set () the test
 *   has the thread make at the site after its enter. NestedStmt is the statement start and an enter at depth 2,
 *   for a stored procedure's callback after the call's execution stack is pushed on the session's PL session.
 *   Victim is the deadlock detector's wake of the waiter (lock_wakeup_deadlock_victim_aborted () through its
 *   bridge), sent by the test's own thread. Done has no code and is a mark of the test.
 * After every step the code's state is compared with the model's: db_on_server (depth), the thread's error (er),
 * tm_Tran_invalidate_snapshot (tmInv), the validity of the transaction's snapshot and how many were built (snap,
 * snapCnt), the abort reason (reason), whether the transaction was rolled back (tran), the RR transaction lock
 * (rrHeld) and its client mirror (rrMirror), the deferred abort (deferred), and whether the thread waits (waiting).
 *   - a witness path must be followed state by state;
 *   - a mutant path (the counterexample of the spec with a planted defect) must be left by the code before the end.
 *     The same test fails on a build with the defect planted (the mutant's patch).
 */

#include "model_path.hpp"

#include "boot_sr.h"
#include "client_session_context.hpp"
#include "connection_sr.h"
#include "critical_section.h"
#include "db.h"
#include "error_manager.h"
#include "locator_cl.h"
#include "lock_manager.h"
#include "log_impl.h"
#include "log_manager.h"
#include "message_catalog.h"
#include "network_interface_cl.h"
#include "oid.h"
#include "pl_session.hpp"
#include "session.h"
#include "xserver_interface.h"
#include "system_parameter.h"
#include "thread_entry.hpp"
#include "thread_manager.hpp"
#include "transaction_cl.h"
#include "tz_support.h"

#include "gtest/gtest.h"

#include <memory>

// network_interface_cl.c, under CUBRID_UNIT_TEST_ENABLED
extern THREAD_ENTRY *bridge_enter_server (void);
extern void bridge_exit_server (THREAD_ENTRY *thread_p);
// memory_alloc.c: how deep the thread is in the server half
extern thread_local unsigned int db_on_server;

namespace
{
  std::string g_path_file;
  THREAD_ENTRY *g_boot_thread = nullptr;

  const char *database ()
  {
    const char *name = getenv ("A3_PATHS_DB");
    return name != nullptr ? name : "a3pathsdb";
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

  class fold_boundary_driver
  {
    public:
      explicit fold_boundary_driver (const model_path::path &p)
	: m_path (p)
	, m_rr (p.constant ("Iso") == "\"RR\"")
	, m_s (new model_path::actor ("s"))
	, m_h (new model_path::actor ("h"))
      {
	const bool inv = p.steps[0].state.at ("tmInv") == "TRUE";
	bool rr_wait = false;
	for (const model_path::step &st : p.steps)
	  {
	    rr_wait = rr_wait || st.state.at ("rrWait") == "TRUE";
	  }
	m_s->post ([this, inv]
	{
	  TRAN_STATE state;
	  const TRAN_ISOLATION iso = m_rr ? TRAN_REPEATABLE_READ : TRAN_READ_COMMITTED;
	  m_s_entry = claim ();
	  m_tran = logtb_assign_tran_index (m_s_entry, NULL_TRANID, TRAN_ACTIVE, NULL, &state, TRAN_LOCK_INFINITE_WAIT, iso);
	  m_s_entry->m_status = cubthread::entry::status::TS_FREE;	// no request runs on it yet
	  // as driver_session_run: the client half of a session thread runs under its session's client context, on a
	  // connection entry with no socket and with a session (which does not adopt the context: the thread keeps
	  // its bracket to its end, and the shutdown's retire of an adopted context would wait for it)
	  client_session_context *ctx = new client_session_context ();
	  csc_activate (ctx);
	  m_conn = css_make_conn (INVALID_SOCKET);
	  css_insert_into_active_conn_list (m_conn);
	  m_s_entry->conn_entry = m_conn;
	  m_conn->assign_tran_index (m_tran);
	  // the transaction is the connection's client's, as boot_register_client makes it
	  LOG_FIND_TDES (m_tran)->client_id = m_conn->client_id;
	  m_s_entry->client_id = m_conn->client_id;
	  SESSION_ID session_id;
	  char secret[SESSION_SECRET_SIZE];
	  m_session_error = xsession_create_new (m_s_entry, &session_id, secret);
	  db_on_server = 0;	// the client half
	  tm_Tran_isolation = iso;
	  tm_Tran_invalidate_snapshot = inv ? 1 : 0;	// the session's first requests may have consumed the flag
	  read_local ();
	});
	// the holder of the lock the session waits for: an object lock, or the RR transaction lock (ALTER's X)
	m_h->post ([this, rr_wait]
	{
	  TRAN_STATE state;
	  m_h_entry = claim ();
	  m_h_tran = logtb_assign_tran_index (m_h_entry, NULL_TRANID, TRAN_ACTIVE, NULL, &state, TRAN_LOCK_INFINITE_WAIT,
					      TRAN_READ_COMMITTED);
	  (void) lock_object (m_h_entry, &m_object, oid_Root_class_oid, X_LOCK, LK_UNCOND_LOCK);
	  if (rr_wait)
	    {
	      (void) lock_rep_read_tran (m_h_entry, X_LOCK, LK_UNCOND_LOCK);
	    }
	});
	if (m_tran != NULL_TRAN_INDEX)
	  {
	    m_trid = LOG_FIND_TDES (m_tran)->trid;
	  }
      }

      ~fold_boundary_driver ()
      {
	model_path::scheduler::instance ().uninstall ();
	m_h.reset ();
	// the holder's locks go first: a session thread the path left waiting gets its lock and returns
	end_tran (m_h_entry, m_h_tran);
	m_s.reset ();
	end_tran (m_s_entry, m_tran);
	for (THREAD_ENTRY *e :
	     {
		     m_s_entry, m_h_entry
	     })
	  {
	    if (e != nullptr)
	      {
		e->tran_index = NULL_TRAN_INDEX;
		e->m_status = cubthread::entry::status::TS_DEAD;
	      }
	  }
      }

      // follows the path; returns the index of the first step the code did not follow, or steps.size ()
      std::size_t follow (std::string &why)
      {
	std::size_t i;
	if (m_tran == NULL_TRAN_INDEX || m_h_tran == NULL_TRAN_INDEX || m_s_entry == nullptr || m_h_entry == nullptr
	    || m_session_error != NO_ERROR)
	  {
	    why = " the actors got no thread entry, no transaction or no session";
	    return 0;
	  }
	const bool trace = getenv ("MODEL_PATH_TRACE") != NULL;
	for (i = 1; i < m_path.steps.size (); i++)
	  {
	    if (trace)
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

      // C2 on the code's own state: a call that returned ER_LK_UNILATERALLY_ABORTED left no abort reason behind
      bool invariants_hold (std::string &why)
      {
	if (m_s_site == model_path::scheduler::IDLE && m_local.depth == 0 && m_local.er == ER_LK_UNILATERALLY_ABORTED
	    && LOG_FIND_TDES (m_tran)->tran_abort_reason != TRAN_NORMAL)
	  {
	    why = "a call returned ER_LK_UNILATERALLY_ABORTED and the transaction still has its abort reason";
	    return false;
	  }
	return true;
      }

    private:
      struct local_state
      {
	int er = NO_ERROR;
	int depth = 0;
	bool inv = false;
	bool mirror = false;
	bool rr_held = false;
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
	entry->in_process_request = false;
	g_boot_thread->tran_index = tran;
	(void) log_abort (g_boot_thread, tran);
	logtb_release_tran_index (g_boot_thread, tran);
	g_boot_thread->tran_index = boot_tran;
      }

      // in the session's thread: what only it can read
      void read_local ()
      {
	m_local.er = er_errid ();
	m_local.depth = db_on_server;
	m_local.inv = tm_Tran_invalidate_snapshot != 0;
	m_local.mirror = tm_Tran_rep_read_lock != NULL_LOCK;
	m_local.rr_held = lock_get_object_lock (oid_get_rep_read_tran_oid (), NULL) != NULL_LOCK;
      }

      bool waiting () const
      {
	return m_s_site == "suspend.wait";
      }

      // the session's thread does work where it is: as its next command, or at the site its call is parked at
      bool on_s (std::function<void ()> work, const char *what, std::string &why, const char *until = nullptr)
      {
	const std::string from = m_s_site;
	if (from == model_path::scheduler::IDLE)
	  {
	    m_s_site = m_s->post (std::move (work));
	  }
	else if (from.compare (0, 5, "call.") == 0)
	  {
	    m_s_site = model_path::scheduler::instance ().inject ("s", std::move (work));
	  }
	else
	  {
	    why = std::string (" s is at ") + (from.empty () ? "no site" : from) + ", not free to " + what;
	    return false;
	  }
	const std::string want = until != nullptr ? until : from;
	if (m_s_site != want)
	  {
	    why = std::string (" s went to ") + (m_s_site.empty () ? "no site" : m_s_site) + " to " + what + ", not to " + want;
	    return false;
	  }
	return true;
      }

      bool advance_s (const char *want, const char *what, std::string &why)
      {
	m_s_site = model_path::scheduler::instance ().advance ("s");
	if (m_s_site != want)
	  {
	    why = std::string (" s went to ") + (m_s_site.empty () ? "no site" : m_s_site) + " to " + what + ", not to " + want;
	    return false;
	  }
	return true;
      }

      static std::string level (const std::string &by_level, int depth)
      {
	std::vector<std::string> v = model_path::split (by_level, ':');
	return depth >= 1 && depth <= (int) v.size () ? v[depth - 1] : std::string ();
      }

      // the client half's reaction to a call that rolled the transaction back
      static void client_reaction ()
      {
	if (er_errid () == ER_LK_UNILATERALLY_ABORTED)
	  {
	    (void) tran_abort_only_client (false);
	  }
      }

      bool take (std::size_t i, std::string &why)
      {
	const std::string &action = m_path.steps[i].action;
	const std::map<std::string, std::string> &from = m_path.steps[i - 1].state;
	const std::map<std::string, std::string> &to = m_path.steps[i].state;
	const int depth = std::stoi (to.at ("depth"));

	if (action == "Done")
	  {
	    return true;
	  }
	if (action == "StmtStart")
	  {
	    return on_s ([] { db_invalidate_mvcc_snapshot_before_statement (); }, "start a statement", why);
	  }
	if (action == "NestedStmt")
	  {
	    // the statement of a stored procedure's callback: the call that raised it is open on this thread
	    const bool callback = to.at ("plNested") == "TRUE";
	    m_kind[depth] = "read";
	    return on_s ([this, callback]
	    {
	      if (callback)
		{
		  (void) cubpl::get_session ()->create_and_push_stack (m_s_entry);
		}
	      db_invalidate_mvcc_snapshot_before_statement ();
	      (void) bridge_enter_server ();
	    }, "start a nested statement", why);
	  }
	if (action == "Enter")
	  {
	    const std::string kind = level (to.at ("kind"), depth);
	    if (m_s_site != model_path::scheduler::IDLE)
	      {
		why = " s is at " + m_s_site + ", not free to enter";
		return false;
	      }
	    m_kind[depth] = kind;
	    if (kind == "read")
	      {
		return on_s ([] { (void) bridge_enter_server (); }, "enter", why);
	      }
	    if (kind == "rr")
	      {
		return on_s ([this] { m_call_error = tran_lock_rep_read (S_LOCK); client_reaction (); }, "enter", why,
			     "call.entered");
	      }
	    if (kind == "hint")
	      {
		// pt_class_pre_fetch passes the RR lock unless the mirror says it is held
		const LOCK lock = m_local.mirror ? NULL_LOCK : S_LOCK;
		return on_s ([this, lock]
		{
		  LC_LOCKHINT *lockhint = NULL;
		  LC_COPYAREA *copyarea = NULL;
		  (void) locator_find_lockhint_class_oids (0, NULL, NULL, NULL, NULL, NULL, NULL, 1, lock, &lockhint, &copyarea);
		  client_reaction ();
		}, "enter", why, "call.entered");
	      }
	    if (kind == "kill")
	      {
		// a refused target is the system transaction; any other is a transaction that is not there
		std::vector<int> targets;
		for (std::size_t k = i + 1; k < m_path.steps.size () && m_path.steps[k].action == "KillStep"; k++)
		  {
		    targets.push_back (m_path.steps[k].state.at ("killRes") == "notallowed" ? LOG_SYSTEM_TRAN_INDEX : m_gone_tran);
		  }
		while ((int) targets.size () < std::stoi (to.at ("killLeft")))
		  {
		    targets.push_back (m_gone_tran);
		  }
		return on_s ([this, targets] () mutable
		{
		  int killed = 0;
		  m_call_error = thread_kill_or_interrupt_tran (targets.data (), (int) targets.size (), false, false, &killed);
		}, "enter", why, "call.entered");
	      }
	    if (kind == "commit")
	      {
		return on_s ([] { (void) tran_server_commit (false); }, "enter", why, "call.entered");
	      }
	    why = " no driver step for a call of kind " + kind;
	    return false;
	  }
	if (action == "Read")
	  {
	    const bool was_valid = LOG_FIND_TDES (m_tran)->mvccinfo.snapshot.valid;
	    if (!on_s ([this] { (void) logtb_get_mvcc_snapshot (m_s_entry); }, "read", why))
	      {
		return false;
	      }
	    m_snapshots += !was_valid && LOG_FIND_TDES (m_tran)->mvccinfo.snapshot.valid ? 1 : 0;
	    return true;
	  }
	if (action == "LockWait")
	  {
	    if (!on_s ([this]
	    {
	      m_lock_result = lock_object (m_s_entry, &m_object, oid_Root_class_oid, S_LOCK, LK_UNCOND_LOCK);
		m_lock_error = er_errid ();
	      }, "ask for a lock", why, "suspend.wait"))
	    {
	      why += " (the lock request returned " + std::to_string (m_lock_result) + " with error " + std::to_string (
		      m_lock_error) + ")";
	      return false;
	    }
	    return true;
	  }
	if (action == "OtherErr")
	  {
	    return on_s ([] { er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0); }, "fail", why);
	  }
	if (action == "Victim")
	  {
	    if (!waiting ())
	      {
		why = " s does not wait for a lock";
		return false;
	      }
	    if (!bridge_lock_wakeup_deadlock_victim_aborted (m_tran))
	      {
		why = " the detector found no waiter to wake";
		return false;
	      }
	    // the wait ends, then the lock request returns: to the command's end, to the site of the call the lookup's
	    // wait was made at, or (the RR lock's wait) to the end of the call's server step
	    // (a lockhint call whose RR lock failed then sets an error of its own: the model's OtherErr, which the
	    // code always takes before its exit)
	    const std::string back = from.at ("rrWait") != "TRUE" ? (m_kind[depth] == "hint" ? "call.entered" :
				     model_path::scheduler::IDLE)
				     : m_kind[depth] == "hint" ? "call.lock_failed" : "call.stepped";
	    if (!advance_s ("suspend.woken", "wake", why))
	      {
		return false;
	      }
	    // a victim then waits, in short sleeps, for the other threads of its transaction to finish: there are none
	    for (int k = 0; k < 16; k++)
	      {
		m_s_site = model_path::scheduler::instance ().advance ("s");
		if (m_s_site.compare (0, 8, "suspend.") != 0)
		  {
		    break;
		  }
	      }
	    if (m_s_site != back)
	      {
		why = " s went to " + (m_s_site.empty () ? std::string ("no site") : m_s_site) + " from its wait, not to " + back;
		return false;
	      }
	    return true;
	  }
	if (action == "RRLock")
	  {
	    if (m_s_site != "call.entered")
	      {
		why = " s is at " + m_s_site + ", not before its server step";
		return false;
	      }
	    return advance_s (to.at ("waiting") == "TRUE" ? "suspend.wait" : "call.stepped", "take the RR lock", why);
	  }
	if (action == "CommitStep")
	  {
	    if (m_s_site != "call.entered")
	      {
		why = " s is at " + m_s_site + ", not before its server step";
		return false;
	      }
	    if (!advance_s ("call.stepped", "commit", why))
	      {
		return false;
	      }
	    m_trid = LOG_FIND_TDES (m_tran)->trid;	// a commit, too, gives the index a new transaction
	    return true;
	  }
	if (action == "KillStep")
	  {
	    if (m_s_site != "call.entered" && m_s_site != "call.killed")
	      {
		why = " s is at " + m_s_site + ", not in its kill loop";
		return false;
	      }
	    if (to.at ("killRes") == "notallowed")
	      {
		return advance_s ("call.stepped", "be refused", why);
	      }
	    // after the last target the loop is over
	    return advance_s ("call.killed", "kill", why)
		   && (to.at ("killRes") == "running" || advance_s ("call.stepped", "end its loop", why));
	  }
	if (action == "Exit")
	  {
	    const std::string kind = m_kind[depth + 1];
	    if (kind == "read")
	      {
		// the client half reacts to the error of its outermost call
		const bool outermost = depth == 0;
		return on_s ([this, outermost]
		{
		  bridge_exit_server (m_s_entry);
		  if (outermost)
		    {
		      client_reaction ();
		    }
		}, "leave", why);
	      }
	    if (m_s_site == "call.lock_failed" && !advance_s ("call.stepped", "set its error", why))
	      {
		return false;
	      }
	    if (m_s_site != "call.stepped")
	      {
		why = " s is at " + m_s_site + ", not at the end of its call";
		return false;
	      }
	    return advance_s (model_path::scheduler::IDLE, "leave", why);
	  }
	why = " no driver step for action " + action;
	return false;
      }

      // ER_CSS_CONN_SHUTDOWN and the error of a target that is gone are the errors of a kill's victims
      static std::string error_class (int er)
      {
	return er == NO_ERROR ? "none" : er == ER_LK_UNILATERALLY_ABORTED ? "unilat"
	       : er == ER_KILL_TR_NOT_ALLOWED ? "notallowed" : "other";
      }

      bool compare (const std::map<std::string, std::string> &model, std::string &why)
      {
	LOG_TDES *tdes = LOG_FIND_TDES (m_tran);
	std::map<std::string, std::string> code;
	std::string scratch;

	code["waiting"] = waiting () ? "TRUE" : "FALSE";
	code["snapCnt"] = std::to_string (m_snapshots);
	code["reason"] = tdes->tran_abort_reason != TRAN_NORMAL ? "victim" : "normal";
	code["deferred"] = logtb_is_abort_deferred (m_tran) ? "TRUE" : "FALSE";
	if (!waiting () && m_s_site != "suspend.woken")
	  {
	    if (!on_s ([this] { read_local (); }, "show its state", scratch))
	      {
		why = scratch;
		return false;
	      }
	    code["depth"] = std::to_string (m_local.depth);
	    code["tmInv"] = m_local.inv ? "TRUE" : "FALSE";
	    code["rrHeld"] = m_local.rr_held ? "TRUE" : "FALSE";
	    // the client half's rollback clears the mirror only in a restarted client, which this thread is not
	    m_mirror_unknown = m_mirror_unknown || (m_local.depth == 0 && m_local.er == ER_LK_UNILATERALLY_ABORTED);
	    if (!m_mirror_unknown)
	      {
		code["rrMirror"] = m_local.mirror ? "TRUE" : "FALSE";
	      }
	    const std::string er = error_class (m_local.er);
	    const std::string &want = model.at ("er");
	    if (er != (want == "shutdown" || want == "unknown" ? "other" : want))
	      {
		why = " the thread's error is " + std::to_string (m_local.er) + " in the code, er=" + want + " in the model";
		return false;
	      }
	  }
	for (const auto &kv : code)
	  {
	    if (model.at (kv.first) != kv.second)
	      {
		why = " " + kv.first + " is " + kv.second + " in the code, " + model.at (kv.first) + " in the model";
		return false;
	      }
	  }
	if (tdes->mvccinfo.snapshot.valid != (model.at ("snap") != "0"))
	  {
	    why = std::string (" the snapshot is ") + (tdes->mvccinfo.snapshot.valid ? "valid" : "invalid") + " in the code, snap="
		  + model.at ("snap") + " in the model";
	    return false;
	  }
	// a rollback gives the transaction index a new transaction
	const bool aborted = model.at ("tran") == "aborted";
	if (!aborted && m_was_aborted)
	  {
	    m_trid = tdes->trid;
	  }
	m_was_aborted = aborted;
	if ((tdes->trid != m_trid) != aborted)
	  {
	    why = std::string (" the transaction was ") + (aborted ? "not " : "") + "rolled back in the code, tran=" +
		  model.at ("tran")
		  + " in the model";
	    return false;
	  }
	return true;
      }

      const model_path::path &m_path;
      const bool m_rr;
      std::unique_ptr<model_path::actor> m_s, m_h;
      THREAD_ENTRY *m_s_entry = nullptr, *m_h_entry = nullptr;
      int m_tran = NULL_TRAN_INDEX, m_h_tran = NULL_TRAN_INDEX;
      const int m_gone_tran = 900;	// no transaction has this index
      OID m_object = { 1000, 1, 0 };	// the object the holder keeps locked
      TRANID m_trid = NULL_TRANID;
      bool m_was_aborted = false;
      bool m_mirror_unknown = false;
      int m_snapshots = 0;	// the snapshots the transaction built
      int m_call_error = NO_ERROR;
      CSS_CONN_ENTRY *m_conn = nullptr;
      int m_session_error = NO_ERROR;
      int m_lock_result = 0, m_lock_error = NO_ERROR;	// of a lock request that did not wait
      local_state m_local;
      std::map<int, std::string> m_kind;	// the kind of the call at each depth
      std::string m_s_site = model_path::scheduler::IDLE;	// where S is parked after its last step
  };
}

TEST (FoldBoundaryPath, Follow)
{
  model_path::path p = model_path::load (g_path_file);
  ASSERT_FALSE (p.steps.empty ()) << g_path_file;
  ASSERT_NO_FATAL_FAILURE (boot ());
  model_path::scheduler::instance ().install ({ "call.", "suspend." });

  std::string why;
  std::size_t followed;
  bool holds;
  {
    fold_boundary_driver d (p);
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
      std::cerr << "usage: test_fold_boundary_paths <path file>" << std::endl;
      return 2;
    }
  g_path_file = argv[1];
  return RUN_ALL_TESTS ();
}
