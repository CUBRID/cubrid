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
 * test_kill_wake_paths.cpp - a session thread, a kill and the shutdown's count driven along the paths of KillWake
 *
 * The spec (tooling repository docs/tla/CBRD-27430-kill, KillWake.tla) and its refinement map (MAP.md) describe a
 * fold session thread, KILL TRANSACTION against it, and the count the shutdown's abort takes. A path file is a TLC
 * counterexample of one cfg. This test boots the server in-process on a database of its own and runs the model's
 * processes as actor threads with thread entries of the server:
 *   S, the session thread: Enter and Leave are the outermost enter_server () / exit_server () (through their
 *      bridges), Sleep is db_sleep (), which the suspend's own step site parks, Woken and SleepOver are the end of
 *      that wait, Check is the interrupt the thread takes (in db_sleep () after a wait, logtb_is_interrupted ()
 *      otherwise);
 *   K, the killer: KIntr, KWake, KCount and KWake2 are css_wake_session_of_tran (), parked at its step sites;
 *   A, the aborter: ACount is css_count_transaction_worker_threads ();
 *   XIntr is logtb_set_tran_index_interrupt () called by the test's own thread, as adoption::stop () calls it.
 * The steps of the driver's socket and of the CAS layer have no code here and are marks of the test: Send, Read,
 * Eof and the shutdown half of KShut (the socket), AAct (the aborter's decision), and Reply, of which the test runs
 * only the engine call (the interrupt cleared by the session's own thread).
 * After every step the code's state is compared with the model's: in_process_request (inreq), the transaction's
 * interrupt (intr), the session thread suspended in SLEEP (spc = "susp") and its resume status (resumed), where
 * the killer is (kpc, by the site it is parked at), and the aborter's count (acnt).
 *   - a witness path, or a recorded run's path, must be followed state by state;
 *   - a mutant path (the counterexample of the spec with a planted defect) and a reject path must be left by the
 *     code before the end. The same test fails on a build with the defect planted (the mutant's patch).
 */

#include "model_path.hpp"

#include "arithmetic.h"
#include "boot_sr.h"
#include "client_session_context.hpp"
#include "connection_sr.h"
#include "critical_section.h"
#include "dbtype.h"
#include "error_manager.h"
#include "log_impl.h"
#include "log_manager.h"
#include "message_catalog.h"
#include "server_support.h"
#include "system_parameter.h"
#include "thread_entry.hpp"
#include "thread_manager.hpp"
#include "tz_support.h"

#include "gtest/gtest.h"

#include <atomic>
#include <memory>
#include <set>

// network_interface_cl.c, under CUBRID_UNIT_TEST_ENABLED
extern THREAD_ENTRY *bridge_enter_server (void);
extern void bridge_exit_server (THREAD_ENTRY *thread_p);

namespace
{
  std::string g_path_file;
  THREAD_ENTRY *g_boot_thread = nullptr;

  const char *database ()
  {
    const char *name = getenv ("KILL_PATHS_DB");
    return name != nullptr ? name : "killpathsdb";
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

  class kill_wake_driver
  {
    public:
      explicit kill_wake_driver (const model_path::path &p)
	: m_path (p)
	, m_s (new model_path::actor ("s"))
	, m_k (new model_path::actor ("k"))
	, m_a (new model_path::actor ("a"))
      {
	// every actor takes a thread entry of the server; the session thread also a transaction
	m_s->post ([this]
	{
	  TRAN_STATE state;
	  m_s_entry = claim ();
	  m_tran = logtb_assign_tran_index (m_s_entry, NULL_TRANID, TRAN_ACTIVE, NULL, &state, TRAN_LOCK_INFINITE_WAIT,
					    TRAN_READ_COMMITTED);
	  m_s_entry->m_status = cubthread::entry::status::TS_FREE;	// no request runs on it yet
	  // the client half of a session thread runs under its session's client context
	  m_csc = new client_session_context ();
	  csc_activate (m_csc);
	});
	m_k->post ([this] { m_k_entry = claim (); });
	m_a->post ([this] { m_a_entry = claim (); });
      }

      ~kill_wake_driver ()
      {
	model_path::scheduler::instance ().uninstall ();
	// a thread left in SLEEP by a path that ends there: its transaction's interrupt ends the wait
	if (m_tran != NULL_TRAN_INDEX)
	  {
	    (void) logtb_set_tran_index_interrupt (NULL, m_tran, true);
	  }
	m_k.reset ();
	m_a.reset ();
	m_s.reset ();	// runs what is left of its commands: db_sleep () returns
	// the session's transaction ends on the boot thread, which owns nothing else
	if (m_tran != NULL_TRAN_INDEX)
	  {
	    const int boot_tran = g_boot_thread->tran_index;
	    if (m_s_entry->in_process_request)
	      {
		m_s_entry->in_process_request = false;
	      }
	    g_boot_thread->tran_index = m_tran;
	    (void) log_abort (g_boot_thread, m_tran);
	    logtb_release_tran_index (g_boot_thread, m_tran);
	    g_boot_thread->tran_index = boot_tran;
	  }
	for (THREAD_ENTRY *e :
	     {
		     m_s_entry, m_k_entry, m_a_entry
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
	// a reject path keeps the states of the run it dropped an event from: only whether the code can take the
	// remaining steps counts
	const bool states = m_path.expect.compare (0, 6, "reject") != 0;
	if (m_tran == NULL_TRAN_INDEX || m_s_entry == nullptr || m_k_entry == nullptr || m_a_entry == nullptr)
	  {
	    why = " the actors got no thread entry or no transaction";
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

      // C1 and C2 on the code's own state: once the kill has returned, a request the session thread is inside has
      // the interrupt before it unless it took it, and the thread is not suspended in SLEEP without a wake
      bool invariants_hold (std::string &why)
      {
	if (!m_kill_started || m_k_site != model_path::scheduler::IDLE || !m_victim || m_took)
	  {
	    return true;
	  }
	if (m_s_entry->in_process_request && !interrupt ())
	  {
	    why = "the kill has returned, the session thread is inside its request and no interrupt is up";
	    return false;
	  }
	if (asleep () && !resumed ())
	  {
	    why = "the kill has returned and the session thread is suspended in SLEEP with no wake";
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

      bool interrupt () const
      {
	return LOG_FIND_TDES (m_tran)->interrupt != 0;
      }

      bool asleep () const
      {
	return m_s_site == "suspend.wait";
      }

      bool resumed () const
      {
	return asleep () && m_s_entry->resume_status == THREAD_RESUME_DUE_TO_INTERRUPT;
      }

      // the wait of db_sleep () has ended and the function has not gone on: the next step of S decides how it does
      bool in_sleep_after_wait () const
      {
	return m_s_site == "suspend.woken";
      }

      // lets db_sleep () go on from the end of its wait to its return or to its next wait
      bool leave_wait (std::string &why)
      {
	m_s_site = model_path::scheduler::instance ().advance ("s");
	if (m_s_site.empty ())
	  {
	    why = " s did not come back from the end of its wait";
	    return false;
	  }
	return true;
      }

      bool s_idle (const char *what, std::string &why)
      {
	if (m_s_site != model_path::scheduler::IDLE)
	  {
	    why = std::string (" s is at ") + (m_s_site.empty () ? "no site" : m_s_site) + ", not free to " + what;
	    return false;
	  }
	return true;
      }

      bool take (std::size_t i, std::string &why)
      {
	const std::string &action = m_path.steps[i].action;
	const std::map<std::string, std::string> &to = m_path.steps[i].state;

	if (action == "Send" || action == "Hidden" || action == "Eof" || action == "AAct" || action == "Term"
	    || action == "Idle")
	  {
	    return true;	// the driver's socket, the aborter's decision: marks
	  }
	if (action == "Read")
	  {
	    m_took = false;
	    return true;
	  }
	if (action == "Check" && in_sleep_after_wait ())
	  {
	    // SLEEP reads the interrupt when its wait ends, and returns with it
	    if (!leave_wait (why))
	      {
		return false;
	      }
	    if (m_s_site != model_path::scheduler::IDLE || m_sleep_error != ER_INTERRUPTED)
	      {
		why = " SLEEP did not end with the interrupt after its wait";
		return false;
	      }
	    m_took = true;
	    return true;
	  }
	if (action == "Sleep" && in_sleep_after_wait ())
	  {
	    // woken with no interrupt and its time not over: SLEEP waits again
	    if (!leave_wait (why))
	      {
		return false;
	      }
	    if (m_s_site != "suspend.wait")
	      {
		why = " SLEEP did not wait again";
		return false;
	      }
	    return true;
	  }
	if ((action == "Leave" || action == "Check" || action == "Sleep" || action == "Enter" || action == "Reply")
	    && in_sleep_after_wait ())
	  {
	    // the sleep's time is over: SLEEP returns, then the step
	    if (!leave_wait (why))
	      {
		return false;
	      }
	  }

	if (action == "Enter")
	  {
	    if (!s_idle ("enter", why))
	      {
		return false;
	      }
	    m_s_site = m_s->post ([] { (void) bridge_enter_server (); });
	    return s_idle ("have entered", why);
	  }
	if (action == "Leave")
	  {
	    if (!s_idle ("leave", why))
	      {
		return false;
	      }
	    // the error of an interrupted statement goes to the client before the request ends
	    m_s_site = m_s->post ([this] { er_clear (); bridge_exit_server (m_s_entry); });
	    return s_idle ("have left", why);
	  }
	if (action == "Sleep")
	  {
	    if (!s_idle ("sleep", why))
	      {
		return false;
	      }
	    // a sleep the path ends by its own time is a short one; any other waits for its wake
	    const double seconds = next_wake_is_time (i) ? 0.2 : 30.0;
	    m_s_site = m_s->post ([this, seconds]
	    {
	      DB_VALUE result, value;
	      db_make_double (&value, seconds);
	      m_sleep_error = db_sleep (&result, &value);
	    });
	    if (m_s_site != "suspend.wait")
	      {
		why = " SLEEP did not suspend (the interrupt was up, or it stopped at " + m_s_site + ")";
		return false;
	      }
	    return true;
	  }
	if (action == "Woken" || action == "SleepOver")
	  {
	    if (!asleep ())
	      {
		why = " s is not suspended in SLEEP";
		return false;
	      }
	    if (action == "SleepOver")
	      {
		usleep (300 * 1000);	// past the short sleep's deadline
	      }
	    else if (m_s_entry->resume_status != THREAD_RESUME_DUE_TO_INTERRUPT)
	      {
		why = " no wake was sent to the suspended thread";
		return false;
	      }
	    m_s_site = model_path::scheduler::instance ().advance ("s");
	    if (m_s_site != "suspend.woken")
	      {
		why = " the wait of SLEEP did not end";
		return false;
	      }
	    return true;
	  }
	if (action == "Check")
	  {
	    if (!s_idle ("read the interrupt", why))
	      {
		return false;
	      }
	    m_s_site = m_s->post ([this]
	    {
	      bool continue_checking = true;
	      m_checked = logtb_is_interrupted (m_s_entry, true, &continue_checking);
	    });
	    if (!s_idle ("have read the interrupt", why) || !m_checked)
	      {
		why += " no interrupt was up for the statement to take";
		return false;
	      }
	    m_took = true;
	    return true;
	  }
	if (action == "Reply")
	  {
	    if (!s_idle ("reply", why))
	      {
		return false;
	      }
	    // registry_request_end (): the end of the driver's request clears what is left of an interrupt
	    m_s_site = m_s->post ([this] { (void) logtb_set_tran_index_interrupt (m_s_entry, m_tran, false); });
	    return s_idle ("have replied", why);
	  }

	if (action == "KShut")
	  {
	    // the shutdown of the socket is the test's mark; the kill goes on to wake the session
	    m_kill_started = true;
	    m_victim = at (i - 1, "spc") == "got" || at (i - 1, "spc") == "run" || at (i - 1, "spc") == "susp";
	    m_k_site = m_k->post ([this] { bridge_css_wake_session_of_tran (m_tran, 0); });
	    return k_at (to, why);
	  }
	if (action == "KIntr" || action == "KWake" || action == "KCount" || action == "KWake2")
	  {
	    if (!m_kill_started || m_k_site == model_path::scheduler::IDLE)
	      {
		why = " the kill has returned";
		return false;
	      }
	    m_k_site = model_path::scheduler::instance ().advance ("k");
	    return k_at (to, why);
	  }
	if (action == "XIntr")
	  {
	    (void) logtb_set_tran_index_interrupt (NULL, m_tran, true);
	    return true;
	  }
	if (action == "ACount")
	  {
	    std::string site = m_a->post ([this]
	    {
	      m_acnt = css_count_transaction_worker_threads (m_a_entry, m_tran, 0) > 0 ? 1 : 0;
	    });
	    if (site != model_path::scheduler::IDLE)
	      {
		why = " the aborter's count did not return";
		return false;
	      }
	    return true;
	  }
	why = " no driver step for action " + action;
	return false;
      }

      // where the model says the killer is, against the site it is parked at
      bool k_at (const std::map<std::string, std::string> &to, std::string &why)
      {
	static const std::map<std::string, std::string> site_of =
	{
	  { "intr", "kill.shut" }, { "wake", "interrupt.raised" }, { "count", "kill.woke" },
	  { "wake2", "wakeup.counted" }, { "done", model_path::scheduler::IDLE }
	};
	const std::string kpc = to.at ("kpc");
	auto it = site_of.find (kpc);
	if (it == site_of.end () || it->second != m_k_site)
	  {
	    why = " the killer is at " + (m_k_site.empty () ? std::string ("no site") : m_k_site) + ", the model at kpc=" + kpc;
	    return false;
	  }
	return true;
      }

      const std::string &at (std::size_t i, const std::string &name) const
      {
	return m_path.steps[i].state.at (name);
      }

      // is the wait that starts at step i ended by its own time (SleepOver) before any wake?
      bool next_wake_is_time (std::size_t i) const
      {
	for (std::size_t k = i + 1; k < m_path.steps.size (); k++)
	  {
	    if (m_path.steps[k].action == "SleepOver")
	      {
		return true;
	      }
	    if (m_path.steps[k].action == "Woken")
	      {
		return false;
	      }
	  }
	return false;
      }

      bool compare (const std::map<std::string, std::string> &model, std::string &why)
      {
	std::map<std::string, std::string> code;
	code["inreq"] = m_s_entry->in_process_request ? "TRUE" : "FALSE";
	code["intr"] = interrupt () ? "TRUE" : "FALSE";
	code["resumed"] = resumed () ? "TRUE" : "FALSE";
	code["acnt"] = std::to_string (m_acnt);
	for (const auto &kv : code)
	  {
	    auto it = model.find (kv.first);
	    if (it != model.end () && it->second != kv.second)
	      {
		why = " " + kv.first + " is " + kv.second + " in the code, " + it->second + " in the model";
		return false;
	      }
	  }
	if ((model.at ("spc") == "susp") != asleep ())
	  {
	    why = std::string (" the session thread is ") + (asleep () ? "" : "not ") + "suspended in SLEEP, the model at spc="
		  + model.at ("spc");
	    return false;
	  }
	return true;
      }

      const model_path::path &m_path;
      std::unique_ptr<model_path::actor> m_s, m_k, m_a;
      THREAD_ENTRY *m_s_entry = nullptr, *m_k_entry = nullptr, *m_a_entry = nullptr;
      int m_tran = NULL_TRAN_INDEX;
      client_session_context *m_csc = nullptr;
      std::string m_s_site = model_path::scheduler::IDLE;	// where S is parked after its last step
      std::string m_k_site;
      std::atomic<int> m_sleep_error { NO_ERROR };
      std::atomic<bool> m_checked { false };
      std::atomic<int> m_acnt { 0 };
      bool m_kill_started = false;
      bool m_victim = false;	// the kill met a request of the session
      bool m_took = false;	// that request took the interrupt
  };
}

TEST (KillWakePath, Follow)
{
  model_path::path p = model_path::load (g_path_file);
  ASSERT_FALSE (p.steps.empty ()) << g_path_file;
  ASSERT_NO_FATAL_FAILURE (boot ());
  model_path::scheduler::instance ().install ({ "kill.", "suspend.", "interrupt.", "wakeup." });

  std::string why;
  std::size_t followed;
  bool holds;
  {
    kill_wake_driver d (p);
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
      std::cerr << "usage: test_kill_wake_paths <path file>" << std::endl;
      return 2;
    }
  g_path_file = argv[1];
  return RUN_ALL_TESTS ();
}
