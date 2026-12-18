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
 * test_csc_params_paths.cpp - sessions' system parameters and client state driven along the paths of CscParams
 *
 * The spec (tooling repository docs/tla/CBRD-27430-A5, CscParams.tla) extends CscSessions with the work a session's
 * client half does in its bracket; its refinement map is MAP.md. The life of the sessions is driven by the driver of
 * CscSessions (csc_sessions_driver.hpp); this test adds the steps of CscParams, each run by the session's thread
 * inside its bracket. Session 1 is a DBA, the others the user A5N. One parameter stands for each class of the model:
 *   ss  no_backslash_escapes (a session parameter of client and server),
 *   co  multi_range_opt_limit (a client-only session parameter the plan cache key prints),
 *   cc  cost_seq_page (a client-compile parameter),
 *   cost  the cost function of index scans (SET OPTIMIZATION COST),
 *   sv  group_concat_max_len (a server parameter, a DBA's to set).
 * TSet is db_set_system_parameters () (qo_plan_set_cost_fn () for cost); TRead the three read paths: the getters,
 * the escape-character validator (which reads ss) and the plan dump's tuned-cost check (which reads cc); TCompile a
 * prepare of one statement, a hit when the plan it gets is one an earlier TCompile got; TShow a SHOW statement;
 * TAlloc a statement that leaves a savepoint behind.
 * After every step the code's state is compared with the model's: the process value of every class (gv, read by the
 * test's own thread, which has no session) and the values the client half of each session in its bracket reads (sv).
 * What the model keeps as a ghost of a defect (a read of another value than the session set, a plan of another key,
 * a SHOW of freed metadata) is compared with what the code did at that step.
 *   - a witness path, or a recorded run's path, must be followed state by state;
 *   - a mutant path (the counterexample of the spec with a planted defect) and a reject path must be left by the
 *     code before the end. The same test fails on a build with the defect planted (the mutant's patch).
 */

#include "csc_sessions_driver.hpp"

#include "db_session.h"
#include "dbi.h"
#include "optimizer.h"
#include "parse_tree.h"
#include "xasl.h"

#include <regex>
#include <set>

// query_planner.c, under CUBRID_UNIT_TEST_ENABLED
extern void bridge_qo_plan_dump_cost_params (FILE *output);

namespace
{
  std::string g_path_file;
  THREAD_ENTRY *g_boot_thread = nullptr;

  const char *database ()
  {
    const char *name = getenv ("A5_PATHS_DB");
    return name != nullptr ? name : "a5pathsdb";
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

  // one statement, compiled and run to its end by the calling session thread
  int run_sql (const char *sql)
  {
    DB_SESSION *session = db_open_buffer (sql);
    if (session == NULL)
      {
	return er_errid ();
      }
    int error = NO_ERROR;
    const int stmt = db_compile_statement (session);
    if (stmt < 0)
      {
	error = stmt;
      }
    else
      {
	DB_QUERY_RESULT *result = NULL;
	const int rc = db_execute_statement (session, stmt, &result);
	if (rc < 0)
	  {
	    error = rc;
	  }
	else if (result != NULL)
	  {
	    (void) db_query_end (result);
	  }
      }
    db_close_session (session);
    return error;
  }

  using csc_paths::thread_of_model;

  const char *const CLASSES[] = { "ss", "co", "cc", "cost", "sv" };
  const char *const COST_PLAN = "iscan";

  // the values of the classes as one thread reads them through the getters: 0 the value of the boot, 1 the value a
  // TSet gives
  struct values
  {
    std::map<std::string, int> of;

    void read ()
    {
      // the boot's no_backslash_escapes is the conf's; a TSet gives the other value
      of["ss"] = prm_get_bool_value (PRM_ID_NO_BACKSLASH_ESCAPES) != boot_ss ? 1 : 0;
      // 0 is the value the conf file of the test gives, 1 any other (a TSet's, or the built-in default)
      of["co"] = prm_get_integer_value (PRM_ID_MULTI_RANGE_OPT_LIMIT) == CONF_CO ? 0 : 1;
      of["cc"] = prm_get_float_value (PRM_ID_COST_SEQ_PAGE) == conf_cc ? 0 : 1;
      of["cost"] = qo_plan_get_cost_fn (COST_PLAN) == 'i' ? 1 : 0;
      of["sv"] = prm_get_bigint_value (PRM_ID_GROUP_CONCAT_MAX_LEN) == SET_SV ? 1 : 0;
    }

    static constexpr int CONF_CO = 55;
    static constexpr float CONF_CC = 1.5f;
    // cost_seq_page is in the conf only for the paths of the conf load (the plan dump's check is of the built-in
    // default, which a conf value hides); elsewhere the conf's value is that default
    static inline bool conf_has_cc = false;
    static inline float conf_cc = 0;
    static constexpr int SET_CO = 77;
    static constexpr float SET_CC = 2.5f;
    static constexpr UINT64 SET_SV = 2048;
    static inline bool boot_ss = false;
  };

  class csc_params_driver : public csc_paths::csc_sessions_driver
  {
    public:
      csc_params_driver (const model_path::path &p, const char *database)
	: csc_sessions_driver (p, database)
      {
	values::boot_ss = prm_get_bool_value (PRM_ID_NO_BACKSLASH_ESCAPES);
	values::conf_cc = values::conf_has_cc ? values::CONF_CC : prm_get_float_value (PRM_ID_COST_SEQ_PAGE);
	// the model's session 2 is no DBA; that shows only when it sets the server parameter. Otherwise it is the
	// same user as session 1, since a plan of the XASL cache is its user's
	for (std::size_t i = 1; i < m_path.steps.size (); i++)
	  {
	    const std::string &action = m_path.steps[i].action;
	    if (action == "TSet" || action == "Set")
	      {
		const int t = thread_of (i);
		m_other_user = m_other_user || (t > 1 && t <= m_n && set_class (i, t) == "sv");
	      }
	  }
	const std::string mutant = m_path.constant ("Mutant");
	// the model's OnProcess: where a mutant keeps a class of the client half
	m_on_process["sv"] = true;
	m_on_process["co"] = mutant == "\"no_readthrough\"";
	m_on_process["cc"] = mutant == "\"cc_process\"" || mutant == "\"cas_restore\"";
	m_on_process["cost"] = mutant == "\"shared_cost\"";
      }

    protected:
      const char *user_of (int t) override
      {
	return t == 1 || !m_other_user ? "DBA" : "A5N";
      }

      // the value of class c in a record of the model the path prints as {'sv': 0, 'ss': 1, ...}, for session s
      static std::string in_record (const std::map<std::string, std::string> &state, const char *name, int s,
				    const std::string &c)
      {
	static const std::regex record ("\\{[^}]*\\}");
	const std::string &all = state.at (name);
	auto it = std::sregex_iterator (all.begin (), all.end (), record);
	std::advance (it, s - 1);
	const std::string one = it->str ();
	std::smatch m;
	const std::regex field ("'" + c + "': (\\d+)");
	return std::regex_search (one, m, field) ? m[1].str () : std::string ();
      }

      // the class a TSet of session s is of, told by what the step changed
      std::string set_class (std::size_t i, int s) const
      {
	const std::map<std::string, std::string> &from = m_path.steps[i - 1].state;
	const std::map<std::string, std::string> &to = m_path.steps[i].state;
	if (from.at ("wantG") != to.at ("wantG") || from.at ("refusedNonDba") != to.at ("refusedNonDba")
	    || from.at ("authBad") != to.at ("authBad"))
	  {
	    return "sv";
	  }
	if (from.at ("parityBad") != to.at ("parityBad"))
	  {
	    return "cc";
	  }
	for (const char *c : CLASSES)
	  {
	    if (in_record (from, "want", s, c) != in_record (to, "want", s, c))
	      {
		return c;
	      }
	  }
	// a step that changed nothing: a second refusal of a user who is no DBA, or a value set again
	if (s != 1)
	  {
	    return "sv";
	  }
	for (const char *c : CLASSES)
	  {
	    if (std::string (c) != "sv" && in_record (to, "want", s, c) == "1")
	      {
		return c;
	      }
	  }
	return "sv";
      }

      bool take_work (std::size_t i, int t, const std::string &event, std::string &why) override
      {
	static const char *IDLE = model_path::scheduler::IDLE;
	const std::string action = event == "Set" ? "TSet" : event;
	const std::map<std::string, std::string> &from = m_path.steps[i - 1].state;
	const std::map<std::string, std::string> &to = m_path.steps[i].state;
	if (t < 1 || t > m_n)
	  {
	    why = " no session for action " + action;
	    return false;
	  }
	thread_of_model &th = m_thread[t];

	if (action == "TSet")
	  {
	    const std::string c = set_class (i, t);
	    const bool parity = from.at ("parityBad") != to.at ("parityBad");
	    if (!post (th, [&th, c, parity]
	    {
	      er_clear ();
		if (c == "cost")
		  {
		    th.error = qo_plan_set_cost_fn (COST_PLAN, 'i') != NULL ? NO_ERROR : ER_FAILED;
		  }
		else
		  {
		    char assignment[64];
		    if (parity)
		      {
			// the model's SET that the server's rules refuse and the client's apply: of a client parameter
			// that is no session parameter
			snprintf (assignment, sizeof (assignment), "auto_restart_server=no");
		      }
		    else if (c == "ss")
		      {
			snprintf (assignment, sizeof (assignment), "no_backslash_escapes=%s", values::boot_ss ? "no" : "yes");
		      }
		    else if (c == "co")
		      {
			snprintf (assignment, sizeof (assignment), "multi_range_optimization_limit=%d", values::SET_CO);
		      }
		    else if (c == "cc")
		      {
			snprintf (assignment, sizeof (assignment), "cost_seq_page=%g", (double) values::SET_CC);
		      }
		    else
		      {
			snprintf (assignment, sizeof (assignment), "group_concat_max_len=%d", (int) values::SET_SV);
		      }
		    th.error = db_set_system_parameters (assignment);
		  }
	      }, IDLE, "set a parameter", why))
	    {
	      return false;
	    }
	    // refused: a server parameter set by a user who is no DBA
	    const bool refused = th.error != NO_ERROR;
	    const bool model_refused = (c == "sv" && t != 1 && to.at ("refusedNonDba") == "TRUE"
					&& from.at ("wantG") == to.at ("wantG") && from.at ("authBad") == to.at ("authBad"))
				       || from.at ("parityBad") != to.at ("parityBad");
	    if (refused != model_refused)
	      {
		why = std::string (" the SET of ") + c + " by session " + th.name + " was " + (refused ? "refused (" : "applied (")
		      + std::to_string (th.error) + ") in the code, " + (model_refused ? "refused" : "applied") + " in the model";
		return false;
	      }
	    return true;
	  }
	if (action == "TRead")
	  {
	    // the getters are read after every step (compare_work); here the two other read paths, against them
	    bool validator_ss = false, dump_cc = false;
	    values got;
	    if (!post (th, [&]
	    {
	      got.read ();
		// setting require_like_escape_character is refused when no_backslash_escapes reads yes
		SYSPRM_ASSIGN_VALUE *assignments = NULL;
		const bool reads_yes = sysprm_validate_change_parameters ("require_like_escape_character=yes", false,
		    &assignments) == PRM_ERR_CANNOT_CHANGE;
		validator_ss = reads_yes != values::boot_ss;
		if (assignments != NULL)
		  {
		    sysprm_free_assign_values (&assignments);
		  }
		// the plan dump reads the cost parameters
		char *text = NULL;
		size_t size = 0;
		FILE *out = open_memstream (&text, &size);
		bridge_qo_plan_dump_cost_params (out);
		fclose (out);
		// it prints the parameters when its check reads one that is not the built-in default
		double seq_page = 0;
		const bool printed = text != NULL && sscanf (text, "\nCost parameters: cost_seq_page %lg", &seq_page) == 1;
		dump_cc = values::conf_has_cc ? !printed || (float) seq_page != values::conf_cc : printed;
		free (text);
		er_clear ();
	      }, IDLE, "read its parameters", why))
	    {
	      return false;
	    }
	    // prmBad of the model: a read that is not what the session set (or, for sv, what a DBA set)
	    bool bad = false;
	    std::string which;
	    for (const char *c : CLASSES)
	      {
		const std::string want = std::string (c) == "sv" ? from.at ("wantG") : in_record (from, "want", t, c);
		if (std::to_string (got.of[c]) != want)
		  {
		    bad = true;
		    which += std::string (" getter ") + c;
		  }
	      }
	    if ((validator_ss ? "1" : "0") != in_record (from, "want", t, "ss"))
	      {
		bad = true;
		which += " validator ss";
	      }
	    if ((dump_cc ? "1" : "0") != in_record (from, "want", t, "cc"))
	      {
		bad = true;
		which += " plandump cc";
	      }
	    if (bad != (to.at ("prmBad") == "TRUE"))
	      {
		why = std::string (" the reads of session ") + th.name + (bad ? " missed what was set:" + which : " were its own")
		      + ", prmBad=" + to.at ("prmBad") + " in the model";
		return false;
	      }
	    return true;
	  }
	if (action == "TCompile")
	  {
	    XASL_ID xid;
	    int co = 0;
	    XASL_ID_SET_NULL (&xid);
	    if (!post (th, [&th, &xid, &co]
	    {
	      er_clear ();
		co = prm_get_integer_value (PRM_ID_MULTI_RANGE_OPT_LIMIT);
		DB_SESSION *session = db_open_buffer ("SELECT charset FROM db_root WHERE charset >= 0");
		th.error = session == NULL ? er_errid () : NO_ERROR;
		if (session != NULL)
		  {
		    const int stmt = db_compile_statement (session);
		    DB_QUERY_RESULT *result = NULL;
		    const int rc = stmt < 0 ? stmt : db_execute_and_keep_statement (session, stmt, &result);
		    if (rc < 0)
		      {
			th.error = rc;
		      }
		    else
		      {
			if (session->statements[0]->xasl_id != NULL)
			  {
			    xid = *session->statements[0]->xasl_id;
			  }
			if (result != NULL)
			  {
			    (void) db_query_end (result);
			  }
		      }
		    db_close_session (session);
		  }
	      }, IDLE, "compile", why))
	    {
	      return false;
	    }
	    if (th.error != NO_ERROR || XASL_ID_IS_NULL (&xid))
	      {
		why = " the compile of session " + th.name + " got no plan: " + std::to_string (th.error);
		return false;
	      }
	    const std::string id = std::string ((const char *) &xid.sha1, sizeof (xid.sha1)) + ":"
				   + std::to_string (xid.time_stored.sec) + "." + std::to_string (xid.time_stored.usec);
	    const auto seen = m_plans.find (id);
	    const bool hit = seen != m_plans.end ();
	    const bool bad = hit && seen->second != co;	// a plan compiled under another value of the key's parameter
	    if (!hit)
	      {
		m_plans[id] = co;
	      }
	    const bool model_hit = from.at ("cache.0") == to.at ("cache.0") && from.at ("cache.1") == to.at ("cache.1");
	    if (hit != model_hit || bad != (to.at ("planBad") != from.at ("planBad")))
	      {
		why = std::string (" the compile of session ") + th.name + (hit ? " hit a plan" : " made a plan")
		      + (bad ? " of another parameter value" : "") + "; the model " + (model_hit ? "hit" : "missed")
		      + ", planBad=" + to.at ("planBad");
		return false;
	      }
	    return true;
	  }
	if (action == "TShow")
	  {
	    if (!post (th, [&th] { er_clear (); th.error = run_sql ("SHOW CRITICAL SECTIONS"); er_clear (); }, IDLE, "show",
		       why))
	      {
		return false;
	      }
	    // the statement read the SHOW metadata (a refusal of a user who is no DBA comes after it)
	    if (to.at ("showUaf") == "TRUE")
	      {
		why = " the SHOW of session " + th.name + " read live metadata; the model read freed metadata";
		return false;
	      }
	    return true;
	  }
	if (action == "TAlloc")
	  {
	    return post (th, [&th] { er_clear (); th.error = run_sql ("SAVEPOINT a5_left"); }, IDLE, "leave client state", why)
		   && (th.error == NO_ERROR || (why = " the savepoint failed: " + std::to_string (th.error), false));
	  }
	why = " no driver step for action " + action;
	return false;
      }

      bool compare_work (const std::map<std::string, std::string> &model, std::string &why) override
      {
	// the server's boot made the shared areas before any session (the model's ServerInit)
	if (bridge_ws_area_is_live () != (model.at ("areaLive") == "TRUE"))
	  {
	    why = std::string (" the shared areas ") + (bridge_ws_area_is_live () ? "exist" : "do not exist")
		  + " in the code, areaLive=" + model.at ("areaLive") + " in the model";
	    return false;
	  }
	// the process values: the test's own thread has no session
	values process;
	process.read ();
	for (const char *c : CLASSES)
	  {
	    if (std::to_string (process.of[c]) != model.at (std::string ("gv.") + c))
	      {
		why = std::string (" the process value of ") + c + " is " + std::to_string (process.of[c]) + " in the code, "
		      + model.at (std::string ("gv.") + c) + " in the model";
		return false;
	      }
	  }
	// what the client half of a session reads, while its thread is in its bracket with a registered client
	for (int s = 1; s <= m_n; s++)
	  {
	    thread_of_model &th = m_thread[s];
	    const std::string pc = at (model, "pc", s);
	    if (th.site != model_path::scheduler::IDLE || pc != "work" || at (model, "sst", s) != "live")
	      {
		continue;
	      }
	    values session;
	    (void) th.actor->post ([&session] { session.read (); });
	    for (const char *c : CLASSES)
	      {
		// the model's Val: the session's copy, or the process value (a server parameter; a mutant's class)
		const std::string want = m_on_process[c] ? model.at (std::string ("gv.") + c) : in_record (model, "sv", s, c);
		if (std::to_string (session.of[c]) != want)
		  {
		    why = std::string (" session ") + th.name + " reads " + c + " = " + std::to_string (session.of[c])
			  + " in the code, " + want + " in the model";
		    return false;
		  }
	      }
	  }
	// a teardown left client state: the savepoints of a context that was torn down and still exists
	bool left = false;
	for (int c = 1; c <= m_n; c++)
	  {
	    const std::string &site = m_thread[c].site;
	    if (at (model, "torn", c) != "0" && at (model, "cst", c) == "live" && m_session[c].ctx != nullptr
		&& (site == "csc.deact" || site == "csc.unlocked"))
	      {
		left = left || m_session[c].ctx->tm.user_savepoint_list != NULL;
	      }
	  }
	if (left != (model.at ("leak") == "TRUE"))
	  {
	    why = std::string (" a torn-down context ") + (left ? "kept" : "kept none of") + " its savepoints in the code, leak="
		  + model.at ("leak") + " in the model";
	    return false;
	  }
	// a teardown that reads freed memory aborts the process: the code did none
	if (model.at ("tearUaf") == "TRUE")
	  {
	    why = " the model's teardown read freed memory; the code's did not";
	    return false;
	  }
	return true;
      }

    private:
      std::map<std::string, int> m_plans;	// the plans the compiles got, and the key parameter's value of the first
      std::map<std::string, bool> m_on_process;
      bool m_other_user = false;	// session 2 registers as the user who is no DBA
  };
}

TEST (CscParamsPath, Follow)
{
  model_path::path p = model_path::load (g_path_file);
  ASSERT_FALSE (p.steps.empty ()) << g_path_file;
  // the control daemon's rounds are the test's; a session without a connection expires after a second
  setenv ("CUBRID_UNIT_TEST_SESSION_STATE_TIMEOUT", "1", 1);
  setenv ("CUBRID_UNIT_TEST_SESSION_CONTROL_PERIOD", "3600", 1);
  // the conf of the installation, and the two client parameters the model's conf sets
  const std::string conf = std::string (getenv ("CUBRID_DATABASES")) + "/" + database () + ".conf";
  {
    std::ifstream installed (std::string (getenv ("CUBRID")) + "/conf/cubrid.conf");
    std::ofstream own (conf);
    own << installed.rdbuf () << "\n[common]\nmulti_range_optimization_limit=" << values::CONF_CO << "\n";
    values::conf_has_cc = p.constant ("Mutant") == "\"no_conf_load\"";
    if (values::conf_has_cc)
      {
	own << "cost_seq_page=" << values::CONF_CC << "\n";
      }
  }
  setenv ("CUBRID_CONF_FILE", conf.c_str (), 1);
  ASSERT_NO_FATAL_FAILURE (boot ());
  model_path::scheduler::instance ().install ({ "csc.", "session." });

  std::string why;
  std::size_t followed;
  {
    csc_params_driver d (p, database ());
    followed = d.follow (why);
  }
  (void) xboot_shutdown_server (g_boot_thread, ER_THREAD_FINAL);

  if (p.is_mutant () || p.expect.compare (0, 6, "reject") == 0)
    {
      // the defect's path must be left before its last state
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
      std::cerr << "usage: test_csc_params_paths <path file>" << std::endl;
      return 2;
    }
  g_path_file = argv[1];
  return RUN_ALL_TESTS ();
}
