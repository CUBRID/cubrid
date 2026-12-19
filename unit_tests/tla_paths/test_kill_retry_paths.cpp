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
 * test_kill_retry_paths.cpp - xlogtb_kill_tran_index retry loop driven along KillRetry paths
 */

#include "model_path.hpp"

#include "boot_sr.h"
#include "critical_section.h"
#include "error_manager.h"
#include "log_impl.h"
#include "log_manager.h"
#include "message_catalog.h"
#include "system_parameter.h"
#include "thread_entry.hpp"
#include "thread_manager.hpp"
#include "tz_support.h"

#include "gtest/gtest.h"

#include <atomic>
#include <chrono>
#include <memory>
#include <string>

namespace
{
  constexpr int SHARED_PID = 4242;
  constexpr const char *IDLE = model_path::scheduler::IDLE;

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

  void
  set_slot (int tran_index, bool active, int cid, TRANID trid, bool match)
  {
    LOG_TDES *tdes = LOG_FIND_TDES (tran_index);
    ASSERT_NE (tdes, nullptr);
    if (!active)
      {
	tdes->trid = NULL_TRANID;
	tdes->client_id = -1;
	tdes->client.process_id = -1;
	return;
      }
    tdes->trid = trid;
    tdes->client_id = cid;
    tdes->client.set_ids (DB_CLIENT_TYPE_DEFAULT, "", match ? "DBA" : "OTHER", "csql", "cubrid", "localhost",
			  "127.0.0.1", match ? SHARED_PID : (SHARED_PID + 1));
  }

  bool
  run_path (const model_path::path &p, std::string &why)
  {
    const int tran_index = 1;
    LOG_TDES *tdes = LOG_FIND_TDES (tran_index);
    if (tdes == nullptr)
      {
	why = "slot 1 unavailable";
	return false;
      }

    const std::string saved_user = tdes->client.get_db_user () ? tdes->client.get_db_user () : "";
    const std::string saved_host = tdes->client.get_host_name () ? tdes->client.get_host_name () : "";
    const int saved_pid = tdes->client.process_id;
    const int saved_cid = tdes->client_id;
    const TRANID saved_trid = tdes->trid;

    auto restore_slot = [&]
    {
      tdes->trid = saved_trid;
      tdes->client_id = saved_cid;
      if (saved_trid == NULL_TRANID)
	{
	  tdes->client.reset ();
	}
      else
	{
	  tdes->client.set_ids (DB_CLIENT_TYPE_UNKNOWN, "", saved_user.c_str (), "", "", saved_host.c_str (), "",
				saved_pid);
	}
    };

    const auto &init = p.steps[0].state;
    set_slot (tran_index, init.at ("active") == "TRUE", std::atoi (init.at ("slotCid").c_str ()),
	      std::atoi (init.at ("slotTrid").c_str ()), init.at ("slotMatch") == "TRUE");

    auto &sched = model_path::scheduler::instance ();
    sched.install ({ "killtran." });
    sched.set_choice ([] (const std::string &name, const void *, bool computed)
    {
      return name == "killtran.no_sleep" ? true : computed;
    });

    std::unique_ptr<model_path::actor> k (new model_path::actor ("k"));
    THREAD_ENTRY *k_entry = nullptr;
    bool k_started = false;
    std::atomic<int> k_rc { 0 };
    std::string k_site = IDLE;

    auto finish_k = [&]
    {
      sched.uninstall ();
      k.reset ();
      if (k_entry != nullptr)
	{
	  k_entry->tran_index = NULL_TRAN_INDEX;
	  k_entry->m_status = cubthread::entry::status::TS_DEAD;
	}
      restore_slot ();
    };

    for (std::size_t i = 1; i < p.steps.size (); i++)
      {
	const auto &from = p.steps[i - 1].state;
	const auto &to = p.steps[i].state;
	const std::string &a = p.steps[i].action;

	if (a == "ClientExit" || a == "ClientReuse" || a == "ClientNewTran")
	  {
	    set_slot (tran_index, to.at ("active") == "TRUE", std::atoi (to.at ("slotCid").c_str ()),
		      std::atoi (to.at ("slotTrid").c_str ()), to.at ("slotMatch") == "TRUE");
	  }
	else if (a == "KRead")
	  {
	    if (!k_started)
	      {
		k_started = true;
		k_site = k->post ([&]
		{
		  THREAD_ENTRY *te = cubthread::get_manager ()->claim_entry ();
		  te->register_id ();
		  te->type = TT_SERVER;
		  te->tran_index = NULL_TRAN_INDEX;
		  te->m_status = cubthread::entry::status::TS_RUN;
		  te->shutdown = false;
		  te->get_error_context ().register_thread_local ();
		  k_entry = te;
		  char user[] = "DBA";
		  char host[] = "localhost";
		  k_rc.store (xlogtb_kill_tran_index (te, tran_index, user, host, SHARED_PID));
		  te->get_error_context ().deregister_thread_local ();
		}, std::chrono::seconds (5));
	      }
	    else
	      {
		k_site = sched.advance ("k", std::chrono::seconds (5));
	      }
	    if (k_site != "killtran.snap")
	      {
		finish_k ();
		why = "step " + std::to_string (i + 1) + ": expected killtran.snap, got " + k_site;
		return false;
	      }
	  }
	else if (a == "KAct")
	  {
	    const bool exp_slammed = (std::atoi (to.at ("slams").c_str ()) > std::atoi (from.at ("slams").c_str ()));
	    const std::string exp_outcome = to.at ("outcome");
	    k_site = sched.advance ("k", std::chrono::seconds (5));

	    if (exp_slammed)
	      {
		if (k_site != "killtran.slam")
		  {
		    finish_k ();
		    why = "step " + std::to_string (i + 1) + ": expected killtran.slam, got " + k_site;
		    return false;
		  }
		k_site = sched.advance ("k", std::chrono::seconds (5));
		if (exp_outcome == "none" && k_site != "killtran.sleep")
		  {
		    finish_k ();
		    why = "step " + std::to_string (i + 1) + ": expected killtran.sleep, got " + k_site;
		    return false;
		  }
		if (exp_outcome != "none")
		  {
		    if (exp_outcome == "exhausted" && k_site == "killtran.sleep")
		      {
			/* Engine retries up to LOGTB_RETRY_SLAM_MAX_TIMES (10) vs model MaxRetry = 2. */
			for (int step = 0; step < 20 && k_site == "killtran.sleep"; step++)
			  {
			    k_site = sched.advance ("k", std::chrono::seconds (5));
			    if (k_site == "killtran.snap")
			      {
				k_site = sched.advance ("k", std::chrono::seconds (5));
			      }
			    if (k_site == "killtran.slam")
			      {
				k_site = sched.advance ("k", std::chrono::seconds (5));
			      }
			  }
		      }
		    if (k_site != "killtran.done")
		      {
			finish_k ();
			why = "step " + std::to_string (i + 1) + ": expected killtran.done, got " + k_site;
			return false;
		      }
		    k_site = sched.advance ("k", std::chrono::seconds (5));
		    if (exp_outcome == "exhausted" && k_rc.load () != ER_FAILED)
		      {
			finish_k ();
			why = "step " + std::to_string (i + 1) + ": rc=" + std::to_string (k_rc.load ())
			      + " expected=" + std::to_string (ER_FAILED);
			return false;
		      }
		  }
	      }
	    else
	      {
		if (k_site != "killtran.done")
		  {
		    finish_k ();
		    why = "step " + std::to_string (i + 1) + ": expected killtran.done, got " + k_site;
		    return false;
		  }
		k_site = sched.advance ("k", std::chrono::seconds (5));
		const int rc = k_rc.load ();
		const int exp_rc = (exp_outcome == "killed") ? NO_ERROR
				   : (exp_outcome == "not_found") ? ER_CSS_KILL_UNKNOWN_TRANSACTION
				   : ER_CSS_KILL_DOES_NOTMATCH;
		if (rc != exp_rc)
		  {
		    finish_k ();
		    why = "step " + std::to_string (i + 1) + ": rc=" + std::to_string (rc)
			  + " expected=" + std::to_string (exp_rc);
		    return false;
		  }
	      }
	  }
	else if (a == "KSleep")
	  {
	    /* sleep skipped via killtran.no_sleep choice */
	  }
	else
	  {
	    finish_k ();
	    why = "step " + std::to_string (i + 1) + ": unknown action " + a;
	    return false;
	  }
      }

    finish_k ();
    return true;
  }

  TEST (KillRetryPaths, FollowsPath)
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
  const int rc = RUN_ALL_TESTS ();
  (void) xboot_shutdown_server (g_boot_thread, ER_THREAD_FINAL);
  return rc;
}
