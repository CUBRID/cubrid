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
 * test_csc_sessions_paths.cpp - sessions' client contexts driven along the paths of CscSessions
 *
 * The spec (tooling repository docs/tla/CBRD-27430-A4, CscSessions.tla) and its refinement map (MAP.md) describe the
 * life of a session's client context: its bracket, its adoption by the session, the session's end from inside it
 * (the orphan), the expiry daemon's retire, and a second thread on the same session. A path file is a TLC
 * counterexample of one cfg. This test boots the server in-process on a database of its own and runs the model's
 * threads as actors with thread entries of the server:
 *   1, 2, the session threads, which do what a session thread does (driver_session_run, internal_session_run), one
 *      model step at a time: TNew a new context, TAct its bracket and a connection entry with no socket, TReg the
 *      client's boot (db_restart_ex, which registers the client and creates its session), TBootFail a boot whose
 *      workspace gets no memory for its table after the shared areas are there (a choice of ws_init), TAdopt session_adopt_client_context (), TStmt, TEnter1,
 *      TEnter2, TRR, TFetch and TRollback the client half's work, TEnd1 and TEnd2 db_end_session () parked under the
 *      state mutex, TUnreg boot_unregister_client () and css_free_conn (), TDeact, TUnlock and TDel
 *      csc_deactivate () parked before and after its unlock, TNotAdopted, TRAct and TRTear csc_retire_and_delete ();
 *   A, a second thread on a session: ARef session_check_session (), ARead the context of the session, AAct and the
 *      steps after it as a session thread's, AUnref css_free_conn ();
 *   D, the session control daemon: one round of session_remove_expired_sessions () (through its bridge), parked
 *      under the state mutex of an expired session (DScan), before and inside the bracket of its context (DUninit,
 *      DAct), after the teardown (DTear), after the delete (DDel) and after the erase (DErase).
 * TBootLock, TAreaCheck and TAreaMake have no code since the server's boot creates the shared areas (the model's
 * ServerInit), TDoneWork and Finished never had any: marks of the test.
 * After every step the code's state is compared with the model's: who holds each context's bracket (owner), its
 * orphan mark (orphan), how many contexts exist (cst), each session's reference count, adopted context and state
 * mutex (ref, cscp, smx), whether the shared areas exist (areaLive), each session's snapshot flag and RR mirror
 * (inv, rrMir), and where each thread is (pc, by the site it is parked at). A free into a foreign heap (badFree)
 * aborts the process, so a path that has one is left there.
 *   - a witness path must be followed state by state;
 *   - a mutant path (the counterexample of the spec with a planted defect) must be left by the code before the end.
 *     The same test fails on a build with the defect planted (the mutant's patch).
 */

#include "csc_sessions_driver.hpp"

namespace
{
  std::string g_path_file;
  THREAD_ENTRY *g_boot_thread = nullptr;

  const char *database ()
  {
    const char *name = getenv ("A4_PATHS_DB");
    return name != nullptr ? name : "a4pathsdb";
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

  using csc_paths::csc_sessions_driver;
}

TEST (CscSessionsPath, Follow)
{
  model_path::path p = model_path::load (g_path_file);
  ASSERT_FALSE (p.steps.empty ()) << g_path_file;
  // the control daemon's rounds are the test's; a session without a connection expires after a second
  setenv ("CUBRID_UNIT_TEST_SESSION_STATE_TIMEOUT", "1", 1);
  setenv ("CUBRID_UNIT_TEST_SESSION_CONTROL_PERIOD", "3600", 1);
  ASSERT_NO_FATAL_FAILURE (boot ());
  model_path::scheduler::instance ().install ({ "csc.", "session." });

  std::string why;
  std::size_t followed;
  bool holds;
  {
    csc_sessions_driver d (p, database ());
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
      std::cerr << "usage: test_csc_sessions_paths <path file>" << std::endl;
      return 2;
    }
  g_path_file = argv[1];
  return RUN_ALL_TESTS ();
}
