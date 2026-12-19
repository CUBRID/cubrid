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
 * test_detach_2pc_paths.cpp - driver_session.cpp XA / SQL 2PC detach & retire predicates
 */

#include "model_path.hpp"

#include "boot_sr.h"
#include "client_session_context.hpp"
#include "critical_section.h"
#include "error_manager.h"
#include "log_impl.h"
#include "message_catalog.h"
#include "system_parameter.h"
#include "thread_entry.hpp"
#include "thread_manager.hpp"
#include "tz_support.h"

#include "gtest/gtest.h"

#include <map>
#include <string>
#include <vector>

namespace cubconn
{
  namespace adoption
  {
    extern void bridge_driver_session_check_detach_2pc (int tran_index, bool xa, bool *out_detachable,
	bool *out_retire_rollback);
  }
}

namespace
{
  std::string g_path_file;
  THREAD_ENTRY *g_boot_thread = nullptr;

  const char *
  database ()
  {
    const char *name = getenv ("KILL_PATHS_DB");
    return name != nullptr ? name : "killpathsdb";
  }

  void
  boot ()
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
    prm_set_bool_value (PRM_ID_CALL_STACK_DUMP_ON_ERROR, false);
    prm_set_integer_list_value (PRM_ID_CALL_STACK_DUMP_ACTIVATION, NULL);
  }

  std::string
  at_idx (const std::map<std::string, std::string> &st, const std::string &var, int idx)
  {
    auto it = st.find (var);
    if (it == st.end ())
      {
	return "";
      }
    std::vector<std::string> parts = model_path::split (it->second, ':');
    if (idx < 1 || (std::size_t) idx > parts.size ())
      {
	return "";
      }
    return parts[idx - 1];
  }

  int
  find_session (const std::map<std::string, std::string> &from, const std::map<std::string, std::string> &to, int ns)
  {
    for (int s = 1; s <= ns; s++)
      {
	if (at_idx (from, "pc", s) != at_idx (to, "pc", s) || at_idx (from, "prep", s) != at_idx (to, "prep", s))
	  {
	    return s;
	  }
      }
    return 1;
  }

  bool
  run_path (const model_path::path &p, std::string &why)
  {
    const int ns = std::atoi (p.constant ("NS").c_str ());
    const int tran_index = 1;
    LOG_TDES *tdes = LOG_FIND_TDES (tran_index);
    if (tdes == nullptr)
      {
	why = "slot 1 unavailable";
	return false;
      }
    const TRAN_STATE saved_state = tdes->state;

    std::vector<std::string> prep (ns + 1, "none");
    std::vector<std::string> st (ns + 1, "busy");
    auto eval = [&] (int s, bool &detachable, bool &retire_rb)
    {
      if (prep[s] == "sql2pc")
	{
	  tdes->state = TRAN_UNACTIVE_2PC_PREPARE;
	  cubconn::adoption::bridge_driver_session_check_detach_2pc (tran_index, false, &detachable, &retire_rb);
	}
      else if (prep[s] == "xa")
	{
	  tdes->state = TRAN_ACTIVE;
	  cubconn::adoption::bridge_driver_session_check_detach_2pc (tran_index, true, &detachable, &retire_rb);
	}
      else
	{
	  tdes->state = TRAN_ACTIVE;
	  cubconn::adoption::bridge_driver_session_check_detach_2pc (NULL_TRAN_INDEX, false, &detachable, &retire_rb);
	}
      tdes->state = saved_state;
    };

    for (std::size_t i = 1; i < p.steps.size (); i++)
      {
	const auto &from = p.steps[i - 1].state;
	const auto &to = p.steps[i].state;
	const std::string &a = p.steps[i].action;
	const int s = find_session (from, to, ns);

	if (a == "FinishReq")
	  {
	    prep[s] = at_idx (to, "prep", s);
	  }
	else if (a == "CheckDetach")
	  {
	    bool detachable = false, retire_rb = false;
	    eval (s, detachable, retire_rb);
	    const bool exp_idle = (at_idx (to, "st", s) == "idle");
	    if (detachable != exp_idle)
	      {
		why = "step " + std::to_string (i + 1) + ": detachable=" + std::to_string (detachable)
		      + " expected=" + std::to_string (exp_idle);
		return false;
	      }
	    st[s] = detachable ? "idle" : "busy";
	  }
	else if (a == "Yield")
	  {
	    st[s] = "yielded";
	  }
	else if (a == "ClientClose")
	  {
	    /* jumps to retire: */
	  }
	else if (a == "Retire")
	  {
	    bool detachable = false, retire_rb = false;
	    eval (s, detachable, retire_rb);
	    const bool yielded = (st[s] == "yielded");
	    const bool actual_rb = !yielded && retire_rb;
	    const bool exp_rb = (at_idx (to, "rolledBack", s) == "TRUE");
	    if (actual_rb != exp_rb)
	      {
		why = "step " + std::to_string (i + 1) + ": retire_rb=" + std::to_string (actual_rb)
		      + " expected=" + std::to_string (exp_rb);
		return false;
	      }
	    st[s] = "closing";
	  }
	else
	  {
	    why = "step " + std::to_string (i + 1) + ": unknown action " + a;
	    return false;
	  }
      }
    return true;
  }

  TEST (Detach2PCPaths, FollowsPath)
  {
    const model_path::path p = model_path::load (g_path_file);
    std::string why;
    const bool followed = run_path (p, why);
    if (p.is_mutant ())
      {
	EXPECT_FALSE (followed) << p.cfg << ": code followed mutant path to the end";
      }
    else
      {
	EXPECT_TRUE (followed) << p.cfg << ": " << why;
      }
  }
}

int
main (int argc, char **argv)
{
  ::testing::InitGoogleTest (&argc, argv);
  if (argc != 2)
    {
      fprintf (stderr, "usage: %s <path file>\n", argv[0]);
      return 2;
    }
  g_path_file = argv[1];
  boot ();
  client_session_context *csc = new client_session_context ();
  csc_activate (csc);
  const int rc = RUN_ALL_TESTS ();
  csc_deactivate ();
  csc_retire_and_delete (csc);
  (void) xboot_shutdown_server (g_boot_thread, ER_THREAD_FINAL);
  return rc;
}
