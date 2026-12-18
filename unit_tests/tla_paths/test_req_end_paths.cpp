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
 * test_req_end_paths.cpp - a session thread's requests and a parallel task driven along the paths of ReqEnd
 *
 * The spec (tooling repository docs/tla/CBRD-27430-reqend, ReqEnd.tla) and its refinement map (MAP.md) describe the
 * request boundary of a fold session and the deferred wake of the waiters on its transaction's self-lock. A path
 * file is a TLC counterexample of one cfg. This test boots the server in-process on a database of its own and runs
 * the model's processes as actor threads with thread entries of the server:
 *   S, the session thread: ReqBegin and NestBegin are enter_server (), EndX, EndSend, EndRestore and EndReset are
 *      exit_server () parked at its step sites (both through their bridges); Undo is lock_deferred_wake_mark (),
 *      RecWait lock_recheck_add_waited () (through its bridge), WriteRead and WriteCas are
 *      lock_deferred_wake_on_row_write () parked between its two atomics, TxnEnd is lock_deferred_wake_clear ();
 *   P, a pool thread of the same transaction: PWriteRead and PWriteCas as S's, PEndX and PEndHand are
 *      lock_end_parallel_task () parked between its exchange and its hand-off.
 * PoolStart (which request a task belongs to), WaiterSleep (a writer of another transaction) and Done have no code
 * of the transaction's own threads and are marks of the test.
 * After every step the code's state is compared with the model's: the two threads' epoch_seen (seen, pseen), the
 * transaction's due and last epoch (due, last), whether the session thread's recheck record is empty (rec), and
 * where each thread is (pc, ppc, by the site it is parked at). The code's epochs go on from what the transaction
 * table's entry had counted before the path, so they are compared as the distance from that count.
 *   - a witness path must be followed state by state;
 *   - a mutant path (the counterexample of the spec with a planted defect) must be left by the code before the end.
 *     The same test fails on a build with the defect planted (the mutant's patch).
 */

#include "model_path.hpp"

#include "boot_sr.h"
#include "client_session_context.hpp"
#include "critical_section.h"
#include "error_manager.h"
#include "lock_manager.h"
#include "log_impl.h"
#include "log_manager.h"
#include "message_catalog.h"
#include "system_parameter.h"
#include "thread_entry.hpp"
#include "thread_manager.hpp"
#include "tz_support.h"

#include "gtest/gtest.h"

#include <memory>

// network_interface_cl.c, under CUBRID_UNIT_TEST_ENABLED
extern THREAD_ENTRY *bridge_enter_server (void);
extern void bridge_exit_server (THREAD_ENTRY *thread_p);

namespace
{
  std::string g_path_file;
  THREAD_ENTRY *g_boot_thread = nullptr;

  const char *database ()
  {
    const char *name = getenv ("REQEND_PATHS_DB");
    return name != nullptr ? name : "reqendpathsdb";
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

  class req_end_driver
  {
    public:
      explicit req_end_driver (const model_path::path &p)
	: m_path (p)
	, m_s (new model_path::actor ("s"))
	, m_p (new model_path::actor ("p"))
      {
	m_s->post ([this]
	{
	  TRAN_STATE state;
	  m_s_entry = claim ();
	  m_tran = logtb_assign_tran_index (m_s_entry, NULL_TRANID, TRAN_ACTIVE, NULL, &state, TRAN_LOCK_INFINITE_WAIT,
					    TRAN_READ_COMMITTED);
	  m_s_entry->m_status = cubthread::entry::status::TS_FREE;	// no request runs on it yet
	  // an undo marks a wake only for a transaction that has written (it has an MVCCID)
	  m_mvccid = logtb_get_current_mvccid (m_s_entry);
	  // the client half of a session thread runs under its session's client context
	  csc_activate (new client_session_context ());
	});
	// a pool thread works for the transaction of the thread that reserved its pool
	m_p->post ([this] { m_p_entry = claim (); m_p_entry->tran_index = m_tran; });
	if (m_tran != NULL_TRAN_INDEX)
	  {
	    UINT64 due;
	    bridge_lock_deferred_wake_epochs (m_tran, &due, &m_base);
	  }
      }

      ~req_end_driver ()
      {
	model_path::scheduler::instance ().uninstall ();
	m_p.reset ();
	m_s.reset ();	// runs what is left of its command: exit_server () returns
	// the session's transaction ends on the boot thread, which owns nothing else
	if (m_tran != NULL_TRAN_INDEX)
	  {
	    const int boot_tran = g_boot_thread->tran_index;
	    m_s_entry->in_process_request = false;
	    g_boot_thread->tran_index = m_tran;
	    (void) log_abort (g_boot_thread, m_tran);
	    logtb_release_tran_index (g_boot_thread, m_tran);
	    g_boot_thread->tran_index = boot_tran;
	  }
	for (THREAD_ENTRY *e :
	     {
		     m_s_entry, m_p_entry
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
	if (m_tran == NULL_TRAN_INDEX || m_s_entry == nullptr || m_p_entry == nullptr || m_mvccid == MVCCID_NULL)
	  {
	    why = " the actors got no thread entry, no transaction or no MVCCID";
	    return 0;
	  }
	const bool trace = getenv ("MODEL_PATH_TRACE") != NULL;
	// a reject path keeps the states of the run it dropped an event from: only whether the code can take the
	// remaining steps counts
	const bool states = m_path.expect.compare (0, 6, "reject") != 0;
	for (i = 1; i < m_path.steps.size (); i++)
	  {
	    const std::string action = action_of (i);
	    if (trace)
	      {
		std::cerr << "step " << m_path.steps[i].n << " " << action << std::endl;
	      }
	    if (!take (action, m_path.steps[i].state, why) || (states && !compare (m_path.steps[i].state, why)))
	      {
		return i;
	      }
	  }
	return i;
      }

      // C1 on the code's own state: between two outermost requests the session thread holds no epoch
      bool invariants_hold (std::string &why)
      {
	if (m_depth == 0 && m_s_site == model_path::scheduler::IDLE && seen (m_s_entry) != 0)
	  {
	    why = "no request runs on the session thread and it holds an epoch";
	    return false;
	  }
	return true;
      }

    private:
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

      static UINT64 seen (THREAD_ENTRY *e)
      {
	return __atomic_load_n (&e->deferred_wake.request.epoch_seen, __ATOMIC_SEQ_CST);
      }

      // the code's epoch under the model's numbering
      std::string epoch (UINT64 e) const
      {
	return std::to_string (e == 0 ? 0 : e - m_base);
      }

      // a recorded run names its steps by its events: Send is the wake of a request's end, and a step the run did
      // not log (Hidden) is told by where it takes the session thread
      std::string action_of (std::size_t i) const
      {
	const std::string &action = m_path.steps[i].action;
	if (action == "Send")
	  {
	    return "EndSend";
	  }
	if (action != "Hidden")
	  {
	    return action;
	  }
	const std::string &from = m_path.steps[i - 1].state.at ("pc");
	const std::string &to = m_path.steps[i].state.at ("pc");
	return from == to ? "WaiterSleep" : from == "e_send" ? "EndSend" : to == "w_cas" ? "WriteRead" : "Hidden";
      }

      bool idle (const std::string &site, const char *who, const char *what, std::string &why)
      {
	if (site != model_path::scheduler::IDLE)
	  {
	    why = std::string (" ") + who + " is at " + (site.empty () ? "no site" : site) + ", not free to " + what;
	    return false;
	  }
	return true;
      }

      bool at (const std::string &site, const char *want, const char *who, std::string &why)
      {
	if (site != want)
	  {
	    why = std::string (" ") + who + " is at " + (site.empty () ? "no site" : site) + ", not at " + want;
	    return false;
	  }
	return true;
      }

      bool take (const std::string &action, const std::map<std::string, std::string> &to, std::string &why)
      {
	model_path::scheduler &sched = model_path::scheduler::instance ();

	if (action == "PoolStart" || action == "WaiterSleep" || action == "Done")
	  {
	    return true;	// a ghost, another transaction's writer, the end: marks
	  }
	if (action == "ReqBegin" || action == "NestBegin")
	  {
	    if (!idle (m_s_site, "s", "enter", why))
	      {
		return false;
	      }
	    m_s_site = m_s->post ([] { (void) bridge_enter_server (); });
	    m_depth++;
	    return idle (m_s_site, "s", "have entered", why);
	  }
	if (action == "Undo")
	  {
	    if (!idle (m_s_site, "s", "undo", why))
	      {
		return false;
	      }
	    m_s_site = m_s->post ([this] { lock_deferred_wake_mark (m_s_entry, m_tran); });
	    return idle (m_s_site, "s", "have marked", why);
	  }
	if (action == "RecWait")
	  {
	    if (!idle (m_s_site, "s", "wait", why))
	      {
		return false;
	      }
	    m_s_site = m_s->post ([this] { bridge_lock_recheck_add_waited (m_s_entry, m_mvccid); });
	    return idle (m_s_site, "s", "have waited", why);
	  }
	if (action == "TxnEnd")
	  {
	    if (!idle (m_s_site, "s", "end the transaction", why))
	      {
		return false;
	      }
	    m_s_site = m_s->post ([this] { lock_deferred_wake_clear (m_s_entry, m_tran); });
	    return idle (m_s_site, "s", "have ended the transaction", why);
	  }
	if (action == "WriteRead")
	  {
	    if (!idle (m_s_site, "s", "write a row", why))
	      {
		return false;
	      }
	    m_s_site = m_s->post ([this] { lock_deferred_wake_on_row_write (m_s_entry); });
	    return at (m_s_site, "reqend.write.read", "s", why);
	  }
	if (action == "WriteCas")
	  {
	    if (!at (m_s_site, "reqend.write.read", "s", why))
	      {
		return false;
	      }
	    m_s_site = sched.advance ("s");
	    return idle (m_s_site, "s", "have written", why);
	  }
	if (action == "PWriteRead")
	  {
	    if (!idle (m_p_site, "p", "write a row", why))
	      {
		return false;
	      }
	    m_p_site = m_p->post ([this] { lock_deferred_wake_on_row_write (m_p_entry); });
	    return at (m_p_site, "reqend.write.read", "p", why);
	  }
	if (action == "PWriteCas")
	  {
	    if (!at (m_p_site, "reqend.write.read", "p", why))
	      {
		return false;
	      }
	    m_p_site = sched.advance ("p");
	    return idle (m_p_site, "p", "have written", why);
	  }
	if (action == "PEndX")
	  {
	    if (!idle (m_p_site, "p", "end its task", why))
	      {
		return false;
	      }
	    // a task that saw no epoch has nothing to exchange: lock_end_parallel_task () returns at once
	    m_p_site = m_p->post ([this] { lock_end_parallel_task (m_p_entry, m_s_entry); });
	    if (m_p_site != model_path::scheduler::IDLE && m_p_site != "reqend.task.exchanged")
	      {
		return at (m_p_site, "reqend.task.exchanged", "p", why);
	      }
	    return true;
	  }
	if (action == "PEndHand")
	  {
	    if (m_p_site == "reqend.task.exchanged")
	      {
		m_p_site = sched.advance ("p");
	      }
	    return idle (m_p_site, "p", "have ended its task", why);
	  }
	if (action == "EndX")
	  {
	    if (!idle (m_s_site, "s", "leave", why))
	      {
		return false;
	      }
	    // the exchange of the epoch is the step; the model's variants without it are at the end of the send already
	    m_s_site = m_s->post ([this] { er_clear (); bridge_exit_server (m_s_entry); });
	    return at (m_s_site, to.at ("pc") == "e_send" ? "reqend.end.exchanged" : "reqend.end.sent", "s", why);
	  }
	if (action == "EndSend")
	  {
	    if (!at (m_s_site, "reqend.end.exchanged", "s", why))
	      {
		return false;
	      }
	    m_s_site = sched.advance ("s");
	    return at (m_s_site, "reqend.end.sent", "s", why);
	  }
	if (action == "EndRestore" || action == "EndReset")
	  {
	    if (!at (m_s_site, "reqend.end.sent", "s", why))
	      {
		return false;
	      }
	    m_s_site = sched.advance ("s");
	    m_depth--;
	    return idle (m_s_site, "s", "have left", why);
	  }
	why = " no driver step for action " + action;
	return false;
      }

      bool compare (const std::map<std::string, std::string> &model, std::string &why)
      {
	static const std::map<std::string, std::string> s_site_of =
	{
	  { "idle", model_path::scheduler::IDLE }, { "run", model_path::scheduler::IDLE },
	  { "w_cas", "reqend.write.read" }, { "e_send", "reqend.end.exchanged" },
	  { "e_restore", "reqend.end.sent" }, { "e_reset", "reqend.end.sent" }
	};
	UINT64 due, last;
	std::map<std::string, std::string> code;

	bridge_lock_deferred_wake_epochs (m_tran, &due, &last);
	code["seen"] = epoch (seen (m_s_entry));
	code["pseen"] = epoch (seen (m_p_entry));
	code["due"] = epoch (due);
	code["last"] = epoch (last);
	for (const auto &kv : code)
	  {
	    if (model.at (kv.first) != kv.second)
	      {
		why = " " + kv.first + " is " + kv.second + " in the code, " + model.at (kv.first) + " in the model";
		return false;
	      }
	  }
	// the record is the thread's own: read while the thread is parked
	const bool has_rec = m_s_entry->deferred_wake.request.recheck.mvccid != 0;
	if (has_rec != (model.at ("rec") != "0"))
	  {
	    why = std::string (" the recheck record is ") + (has_rec ? "held" : "empty") + " in the code, rec=" + model.at ("rec")
		  + " in the model";
	    return false;
	  }
	auto it = s_site_of.find (model.at ("pc"));
	if (it == s_site_of.end () || it->second != m_s_site)
	  {
	    why = " s is at " + (m_s_site.empty () ? std::string ("no site") : m_s_site) + ", the model at pc=" + model.at ("pc");
	    return false;
	  }
	// a task that saw no epoch is through lock_end_parallel_task () at its first step
	const std::string &ppc = model.at ("ppc");
	const std::string p_want = ppc == "w_cas" ? "reqend.write.read"
				   : ppc == "end" && model.at ("ploc") != "0" ? "reqend.task.exchanged" : model_path::scheduler::IDLE;
	if (m_p_site != p_want)
	  {
	    why = " p is at " + (m_p_site.empty () ? std::string ("no site") : m_p_site) + ", the model at ppc=" + ppc;
	    return false;
	  }
	return true;
      }

      const model_path::path &m_path;
      std::unique_ptr<model_path::actor> m_s, m_p;
      THREAD_ENTRY *m_s_entry = nullptr, *m_p_entry = nullptr;
      int m_tran = NULL_TRAN_INDEX;
      MVCCID m_mvccid = MVCCID_NULL;
      UINT64 m_base = 0;	// the epochs the transaction table's entry had counted before the path
      int m_depth = 0;	// the requests the session thread is inside
      std::string m_s_site = model_path::scheduler::IDLE;	// where each thread is parked after its last step
      std::string m_p_site = model_path::scheduler::IDLE;
  };
}

TEST (ReqEndPath, Follow)
{
  model_path::path p = model_path::load (g_path_file);
  ASSERT_FALSE (p.steps.empty ()) << g_path_file;
  ASSERT_NO_FATAL_FAILURE (boot ());
  model_path::scheduler::instance ().install ({ "reqend." });

  std::string why;
  std::size_t followed;
  bool holds;
  {
    req_end_driver d (p);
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
      std::cerr << "usage: test_req_end_paths <path file>" << std::endl;
      return 2;
    }
  g_path_file = argv[1];
  return RUN_ALL_TESTS ();
}
