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

// Statements of a driver session whose compile and execution run inside the server: the client
// half of the engine (parser, authorization, workspace, parameters, routines' callbacks) runs on
// the session's thread. Each case is one statement run by a small driver program, the tracer: it
// connects (one or several sessions at once), may run statements first, compiles, executes,
// prints the first value and commits. The tracer runs as a child process that exits without
// closing its sessions, unless the case ends them.

#include "fold_test_cci.hpp"

#include <mutex>
#include <thread>

using namespace fold_test;

namespace
{
  root &R ()
  {
    return server_environment::instance ();
  }

  std::string brokers (const root &r)
  {
    // a8's statement holds about 1.7G of parser blocks while it compiles: over the default hard limit (1G)
    return r.broker_section ("WIRE", 0, "MIN_NUM_APPL_SERVER=10\nMAX_NUM_APPL_SERVER=10\nSQL_LOG=ON\n"
			     "APPL_SERVER_MAX_SIZE_HARD_LIMIT=4G\n");
  }

  typedef std::map<std::string, std::string> options;

  struct wire_case
  {
    const char *name;		// <stage>_<what>: the ctest items select by stage
    std::string sql;
    std::string expect;		// the first value, as printed; "" when the outcome alone is judged
    options tracer;		// SESSIONS, END, BIND, and per session (or <name>_S<n>): USER, ISOLATION, PRE, SQL,
    // START_DELAY, REEXEC_DELAY
    std::string outcome;	// a pattern the tracer's lines must match; "" = "M0_TRACER: SUCCESS"
    std::string also;		// a pattern the lines, joined by a blank, must match too
    int count = 0;		// how many sessions must print the expected value
    std::string values;		// the first values of the sessions, blank separated, in any order
    std::string event;		// a line the server's event log must gain
    std::string csql;		// statements a csql session runs beside the tracer
    int hold = 0;		// seconds the server stays up after the tracer finished
  };

  std::string nested (const char *term, int times, const char *last)
  {
    std::string text;
    for (int i = 0; i < times; i++)
      {
	text += term;
      }
    return text + last;
  }

  wire_case make (const char *name, const std::string &sql, const std::string &expect = "", options tracer = {})
  {
    wire_case c;
    c.name = name;
    c.sql = sql;
    c.expect = expect;
    c.tracer = std::move (tracer);
    return c;
  }

  const std::string SYSTEM_CLASS_JOIN =
	  "SELECT COUNT(*) FROM _db_class a, _db_class b WHERE a.class_of = b.class_of AND a.is_system_class = 1";

  // "@csql:<statement>" as an expected value: what a csql session answers for that statement.
  std::vector<wire_case> all_cases ()
  {
    std::vector<wire_case> c;
    wire_case w;

    c.push_back (make ("s0_select_constant", "SELECT 1", "1"));
    c.push_back (make ("s0_count_classes", "SELECT COUNT(*) FROM db_class", "@csql:SELECT COUNT(*) FROM db_class"));
    c.push_back (make ("s0_join_catalog", "SELECT COUNT(*) FROM _db_class a, _db_class b WHERE a.class_of = b.class_of"));
    // A1: authorization resolves through the session's client context
    c.push_back (make ("a1_current_user", "SELECT CURRENT_USER", "'DBA'"));
    // A1: an attribute whose domain class was dropped reads as NULL (not -494)
    c.push_back (make ("a1_dropped_domain_class", "SELECT r IS NULL FROM a1t", "1"));
    c.push_back (make ("a1_object_path", "SELECT p.o.x FROM a1p p", "5"));
    c.push_back (make ("a1_object_comparison", "SELECT COUNT(*) FROM a1p p, a1o o WHERE p.o = o", "1"));
    // A2: the parser's state per thread
    c.push_back (make ("a2_hints", "SELECT /*+ ORDERED USE_NL(b) INDEX_SS(a) NO_MERGE */ COUNT(*) FROM _db_class a, "
		       "_db_class b WHERE a.class_of = b.class_of AND a.class_name IN (SELECT c.class_name FROM "
		       "_db_class c WHERE c.class_name = 'db_root')", "1"));
    c.push_back (make ("a2_orderby_num", "SELECT v FROM (SELECT ROWNUM AS v FROM db_class WHERE ROWNUM <= 3 ORDER BY 1 "
		       "DESC) t ORDER BY v FOR ORDERBY_NUM () = 2", "2"));
    c.push_back (make ("a2_string_escape", "SELECT 'it''s' || 'x'", "'it''sx'"));
    c.push_back (make ("a2_connect_by", "SELECT MAX(LEVEL) FROM (SELECT 1 AS id, NULL AS pid UNION ALL SELECT 2, 1 "
		       "UNION ALL SELECT 3, 2) t START WITH pid IS NULL CONNECT BY PRIOR id = pid", "3"));
    c.push_back (make ("a2_recursive_cte_null", "WITH RECURSIVE r (n, s) AS (SELECT 1, NULL UNION ALL SELECT n + 1, 'x' "
		       "FROM r WHERE n < 4) SELECT COUNT(*) FROM r", "4"));
    c.push_back (make ("a2_json_table", "SELECT COUNT(*) FROM JSON_TABLE ('[{\"a\":1},{\"a\":2}]', '$[*]' COLUMNS "
		       "(rid FOR ORDINALITY, a INT PATH '$.a')) AS jt", "2"));
    // A3: what the request boundary does for a session inside the server
    c.push_back (make ("a3_host_variables", "SELECT ? + ?", "42", {{"BIND", "30,12"}}));
    c.push_back (make ("a3_repeatable_read", "SELECT COUNT(*) FROM a1p", "1", {{"ISOLATION", "RR"}}));
    c.push_back (make ("a3_kill_unknown_query", "SELECT 1", "1", {{"PRE", "KILL QUERY 9999"}}));
    w = make ("a3_update_statistics_progress", "SELECT COUNT(*) FROM a3s", "0",
    {{"PRE", "CREATE TABLE a3s (x INT); UPDATE STATISTICS ON ALL CLASSES"}});
    w.event = "progress: statistics finished";
    c.push_back (w);
    c.push_back (make ("a3_create_drop_user", "SELECT COUNT(*) FROM db_user WHERE name = 'A3U'", "0",
    {{"PRE", "CREATE USER a3u; DROP USER a3u"}}));
    // A4: sessions at once, each with its own client context
    w = make ("a4_eight_sessions", SYSTEM_CLASS_JOIN, "@csql:" + SYSTEM_CLASS_JOIN, {{"SESSIONS", "8"}});
    w.count = 8;
    c.push_back (w);
    w = make ("a4_rollback_decaches", "SELECT x FROM a4r WHERE id = 1", "1",
    {{"SESSIONS", "4"}, {"PRE", "UPDATE a4r SET x = 3 WHERE id = 1; ROLLBACK"}});
    w.count = 4;
    c.push_back (w);
    w = make ("a4_sessions_end_themselves", "SELECT ? + ?", "42", {{"SESSIONS", "4"}, {"BIND", "30,12"}, {"END", "1"}});
    w.count = 4;
    c.push_back (w);
    w = make ("a4_repeatable_read_per_session", "SELECT COUNT(*) FROM a1p", "1", {{"SESSIONS", "4"}, {"ISOLATION", "RR"}});
    w.count = 4;
    c.push_back (w);
    // A4: a deadlock with a csql session; whichever is the victim, its client side aborts cleanly
    w = make ("a4_deadlock_with_csql", "SELECT 1", "",
    {{"PRE", "UPDATE a3d SET x = 3 WHERE id = 1; SELECT SLEEP (2); UPDATE a3d SET x = 3 WHERE id = 2"}});
    w.csql = "UPDATE a3d SET x = 2 WHERE id = 2; SELECT SLEEP (4); UPDATE a3d SET x = 2 WHERE id = 1; COMMIT;";
    w.outcome = "M0_TRACER: (SUCCESS|S1 FAIL pre statement err=-72 )";
    c.push_back (w);
    // A4: sessions nobody ends are expired by the server (3 seconds for this binary's server)
    w = make ("a4_expiry_of_left_sessions", "SELECT COUNT(*) FROM a4r", "2", {{"SESSIONS", "2"}});
    w.count = 2;
    w.hold = 6;
    c.push_back (w);
    // A5: parameters
    c.push_back (make ("a5_conf_client_parameter", "SELECT y FROM a5u WHERE id = 1", "5",
    {{"PRE", "UPDATE a5u SET x = 5, y = x WHERE id = 1"}}));
    c.push_back (make ("a5_session_client_parameter", "SELECT is_reuse_oid_class FROM db_class WHERE class_name = 'a5s'",
    "'NO'", {{"PRE", "SET SYSTEM PARAMETERS 'create_table_reuseoid=no'; CREATE TABLE a5s (x INT)"}}));
    w = make ("a5_compile_parameter_per_session", "SELECT \"id\" FROM a3d WHERE id = 1", "",
    {{"SESSIONS", "2"}, {"PRE_S1", "SET SYSTEM PARAMETERS 'ansi_quotes=no'"}, {"PRE_S2", "SELECT SLEEP (1)"}});
    w.values = "'id' 1";
    c.push_back (w);
    w = make ("a5_server_session_parameter_per_session", "SELECT LENGTH('a\\nb')", "",
    {{"SESSIONS", "2"}, {"PRE_S1", "SET SYSTEM PARAMETERS 'no_backslash_escapes=no'"}});
    w.values = "3 4";
    c.push_back (w);
    w = make ("a5_plan_cache_key_per_session", "SELECT TO_CHAR(DATETIMETZ '2026-11-07 10:00:00', 'TZH:TZM')", "",
    {
      {"SESSIONS", "2"}, {"PRE_S1", "SET SYSTEM PARAMETERS 'timezone=+09:00'"},
      {"PRE_S2", "SET SYSTEM PARAMETERS 'timezone=-05:00'; SELECT SLEEP (2)"}
    });
    w.values = "'+09:00' '-05:00'";
    c.push_back (w);
    w = make ("a5_server_parameter_needs_dba", "SELECT COUNT(*) FROM a3d", "",
    {{"USER", "A5N"}, {"PRE", "SET SYSTEM PARAMETERS 'group_concat_max_len=2048'"}});
    w.outcome = "S1 FAIL pre statement err=-140 msg=\\[.*DBA";
    c.push_back (w);
    c.push_back (make ("a5_dba_sets_server_parameter", "SELECT GROUP_CONCAT('abcdefgh')", "'abcd'",
    {{"PRE", "SET SYSTEM PARAMETERS 'group_concat_max_len=4'"}}));
    c.push_back (make ("a5_show_metadata_outlives_first_session", "SHOW HEAP HEADER OF a4r", "",
    {{"SESSIONS", "2"}, {"END", "1"}, {"START_DELAY_S2", "3"}}));
    w = make ("a5_teardown_frees_client_state", "SELECT 1", "1",
    {{"SESSIONS", "2"}, {"END", "1"}, {"PRE", "SAVEPOINT a5sp; SELECT COUNT(*) FROM db_class; SELECT COUNT(*) FROM a4r"}});
    w.count = 2;
    c.push_back (w);
    // A6: a REVOKE another session commits and the kept statement of the grantee
    w = make ("a6_revoke_invalidates_kept_plan", "SELECT COUNT(*) FROM dba.a6t", "2",
    {
      {"SESSIONS", "2"}, {"USER_S1", "A6U"}, {"REEXEC_DELAY_S1", "4"}, {"START_DELAY_S2", "2"},
      {"PRE_S2", "REVOKE SELECT ON a6t FROM a6u"}, {"SQL_S2", "SELECT 2"}
    });
    w.also = "S1 kept re-execute err=-(452|494).*S1 recompile failed err=-494";
    c.push_back (w);
    w = make ("a6_compile_waiting_for_revoke", "SELECT COUNT(*) FROM dba.a6o, dba.a6r", "",
    {
      {"SESSIONS", "2"}, {"USER_S1", "A6U"}, {"START_DELAY_S1", "2"}, {"REEXEC_DELAY_S1", "4"},
      {"PRE_S2", "REVOKE SELECT ON a6r FROM a6u; SELECT SLEEP (4)"}, {"SQL_S2", "SELECT 3"}
    });
    w.outcome = "M0_TRACER: (SUCCESS|S1 FAIL db_compile_statement err=-494 )";
    w.also = "S1 (FAIL db_compile_statement err=-494 |kept re-execute err=-452.*S1 recompile failed err=-494)";
    c.push_back (w);
    w = make ("a6_repeatable_read_snapshot_before_revoke", "SELECT COUNT(*) FROM dba.a6q", "",
    {
      {"SESSIONS", "2"}, {"USER_S1", "A6U"}, {"ISOLATION_S1", "RR"},
      {"PRE_S1", "SELECT COUNT(*) FROM dba.a6o; SELECT SLEEP (4)"}, {"REEXEC_DELAY_S1", "2"}, {"START_DELAY_S2", "1"},
      {"PRE_S2", "REVOKE SELECT ON a6q FROM a6u"}, {"SQL_S2", "SELECT 1"}
    });
    w.outcome = "M0_TRACER: (SUCCESS|S1 FAIL db_compile_statement err=-494 )";
    w.also = "S1 (FAIL db_compile_statement err=-494 |kept re-execute err=-452.*S1 recompile failed err=-494)";
    c.push_back (w);
    c.push_back (make ("a6_drop_indexed_class_with_grant", "SELECT COUNT(*) FROM db_class WHERE class_name = 'a6d'", "0",
    {{"PRE", "DROP TABLE a6d"}}));
    // A7: routines; their callbacks (prepare, execute, fetch, end of transaction) end on the session's thread
    c.push_back (make ("a7_function_with_static_sql", "SELECT a7f (2)", "2"));
    c.push_back (make ("a7_no_data_found_caught", "SELECT a7g (2)", "-1"));
    c.push_back (make ("a7_nested_routines", "SELECT a7h (3)", "3"));
    c.push_back (make ("a7_commit_in_cursor_loop", "SELECT COUNT(*) FROM a7l", "3", {{"PRE", "CALL a7c ()"}}));
    // refused at the depth limit, every level ending in the session (no level's callback is left unanswered)
    w = make ("a7_recursion_limit", "SELECT a7f (3)", "", {{"SQL_S1", "SELECT a7r (40)"}});
    w.outcome = "S1 FAIL db_execute_statement err=-[0-9]+ msg=\\[[\\s\\S]*Too many nested";
    c.push_back (w);
    c.push_back (make ("a7_builtin_method", "SELECT COUNT(*) FROM db_user WHERE name = 'A7X'", "1",
    {{"PRE", "CALL add_user ('A7X', '') ON CLASS db_root"}}));
    w = make ("a7_native_method_refused", "SELECT 1", "", {{"PRE", "CALL a7m_f () ON CLASS a7m"}});
    w.outcome = "S1 FAIL pre statement err=-237 ";
    c.push_back (w);
    w = make ("a7_routines_in_four_sessions", "SELECT a7f (3)", "3", {{"SESSIONS", "4"}, {"PRE", "CALL a7c ()"}});
    w.count = 4;
    c.push_back (w);
    c.push_back (make ("a7_callback_under_parallel_scan", "SELECT /*+ PARALLEL(4) */ COUNT(a7f (1)) FROM a7big", "4000"));
    // since CBRD-27579 a routine inside a query writes nothing
    w = make ("a7_dml_routine_inside_query", "SELECT SUM (v) FROM (SELECT (SELECT a7n (t.k) FROM dual) AS v FROM a7k t) s");
    w.outcome = "S1 FAIL db_execute_statement err=-889 msg=\\[.*Cannot perform a DML operation inside a query";
    c.push_back (w);
    c.push_back (make ("a7_parallel_enable_routine", "SELECT /*+ PARALLEL(4) */ SUM (a7p (id)) FROM a7big", "8006000"));
    // A8: the parser's nesting limit (16384) is a statement error, not a stack overflow
    w = make ("a8_expression_past_nesting_limit", "SELECT " + nested ("1+", 16385, "1"));
    w.outcome = "S1 FAIL db_compile_statement err=-[0-9]+ msg=\\[.*nested too deeply";
    c.push_back (w);
    c.push_back (make ("a8_expression_inside_nesting_limit", "SELECT " + nested ("1+", 16383, "1"), "16384"));
    c.push_back (make ("a8_long_and_chain", "SELECT COUNT(*) FROM a7t WHERE " + nested ("id > 0 AND ", 4999, "id > 0"),
		       "3"));
    return c;
  }

  // ---- the tracer (runs in a forked child) ----

  class tracer
  {
    public:
      tracer (const wire_case &c, const std::string &out_file)
	: m_case (c), m_out (fopen (out_file.c_str (), "w"))
      {
      }

      int run ()
      {
	const int sessions = m_case.tracer.count ("SESSIONS") ? std::stoi (m_case.tracer.at ("SESSIONS")) : 1;
	std::vector<char> ok ((size_t) sessions, 0);
	std::vector<std::thread> threads;
	for (int sid = 1; sid <= sessions; sid++)
	  {
	    threads.emplace_back ([this, sid, &ok] { ok[ (size_t) sid - 1] = session (sid); });
	  }
	bool all = true;
	for (int i = 0; i < sessions; i++)
	  {
	    threads[ (size_t) i].join ();
	    all = all && ok[ (size_t) i];
	  }
	log (all ? "M0_TRACER: SUCCESS" : "M0_TRACER: FAIL");
	return all ? 0 : 1;
      }

    private:
      const wire_case &m_case;
      FILE *m_out;
      std::mutex m_mutex;

      void log (const std::string &line)
      {
	std::lock_guard<std::mutex> guard (m_mutex);
	fprintf (m_out, "%s\n", line.c_str ());
	fflush (m_out);
      }

      bool has (const std::string &name, int sid) const
      {
	return m_case.tracer.count (name + "_S" + std::to_string (sid)) || m_case.tracer.count (name);
      }

      std::string option (const std::string &name, int sid) const
      {
	const auto own = m_case.tracer.find (name + "_S" + std::to_string (sid));
	return own != m_case.tracer.end () ? own->second : m_case.tracer.at (name);
      }

      static std::string message (const T_CCI_ERROR &error)
      {
	std::string text = error.err_msg;
	for (auto &ch : text)
	  {
	    if (ch == '\n')
	      {
		ch = ' ';
	      }
	  }
	return text;
      }

      static int code (int rc, const T_CCI_ERROR &error)
      {
	return error.err_code != 0 ? error.err_code : rc;
      }

      // The first value of the result as the tracer prints it: numbers bare, the rest quoted.
      bool first_value (int request, std::string &shown, T_CCI_ERROR &error, int &rc)
      {
	T_CCI_CUBRID_STMT command;
	int columns = 0;
	T_CCI_COL_INFO *info = cci_get_result_info (request, &command, &columns);
	if (info == nullptr || columns < 1)
	  {
	    rc = 0;
	    return false;
	  }
	if ((rc = cci_cursor (request, 1, CCI_CURSOR_FIRST, &error)) < 0 || (rc = cci_fetch (request, &error)) < 0)
	  {
	    return false;
	  }
	char *value = nullptr;
	int indicator = 0;
	if ((rc = cci_get_data (request, 1, CCI_A_TYPE_STR, &value, &indicator)) < 0)
	  {
	    return false;
	  }
	if (indicator < 0 || value == nullptr)
	  {
	    shown = "NULL";
	    return true;
	  }
	const int type = CCI_GET_RESULT_INFO_TYPE (info, 1);
	const bool number = type == CCI_U_TYPE_INT || type == CCI_U_TYPE_SHORT || type == CCI_U_TYPE_BIGINT
			    || type == CCI_U_TYPE_NUMERIC || type == CCI_U_TYPE_FLOAT || type == CCI_U_TYPE_DOUBLE
			    || type == CCI_U_TYPE_MONETARY;
	std::string text (value, (size_t) indicator);
	if (number)
	  {
	    shown = text;
	  }
	else
	  {
	    shown = "'";
	    for (char ch : text)
	      {
		shown += ch;
		if (ch == '\'')
		  {
		    shown += '\'';
		  }
	      }
	    shown += "'";
	  }
	return true;
      }

      bool session (int sid)
      {
	const std::string s = "M0_TRACER: S" + std::to_string (sid) + " ";
	T_CCI_ERROR error = {};
	int rc;
	if (has ("START_DELAY", sid))
	  {
	    sleep ((unsigned) std::stoi (option ("START_DELAY", sid)));
	  }
	std::string url = "cci:cubrid:127.0.0.1:" + std::to_string (R ().broker_port) + ":" + R ().db
			  + ":::?login_timeout=90000";
	std::string user = has ("USER", sid) ? option ("USER", sid) : "DBA", password;
	const int con = cci_connect_with_url_ex (url.data (), user.data (), password.data (), &error);
	if (con < 0)
	  {
	    log (s + "FAIL db_restart_ex err=" + std::to_string (code (con, error)) + " msg=[" + message (error) + "]");
	    return false;
	  }
	cci_set_autocommit (con, CCI_AUTOCOMMIT_FALSE);
	log (s + "wire client connected");
	if (has ("ISOLATION", sid))
	  {
	    int level = TRAN_REPEATABLE_READ;
	    if (option ("ISOLATION", sid) != "RR"
		|| (rc = cci_set_db_parameter (con, CCI_PARAM_ISOLATION_LEVEL, &level, &error)) < 0)
	      {
		log (s + "FAIL isolation [" + option ("ISOLATION", sid) + "] msg=[" + message (error) + "]");
		return false;
	      }
	    log (s + "isolation set to REPEATABLE READ");
	  }
	if (has ("PRE", sid))
	  {
	    int n = 0;
	    std::istringstream statements (option ("PRE", sid));
	    for (std::string one; std::getline (statements, one, ';');)
	      {
		if (one.find_first_not_of (" \t") == std::string::npos)
		  {
		    continue;
		  }
		n++;
		const int request = cci_prepare (con, one.c_str (), 0, &error);
		rc = request < 0 ? request : cci_execute (request, 0, 0, &error);
		if (request >= 0)
		  {
		    cci_close_req_handle (request);
		  }
		if (rc < 0)
		  {
		    log (s + "FAIL pre statement err=" + std::to_string (code (rc, error)) + " msg=[" + message (error) + "]");
		    return false;
		  }
		log (s + "pre statement " + std::to_string (n) + " executed");
	      }
	  }
	const std::string sql = has ("SQL", sid) ? option ("SQL", sid) : m_case.sql;
	const int request = cci_prepare (con, sql.c_str (), 0, &error);
	if (request < 0)
	  {
	    log (s + "FAIL db_compile_statement err=" + std::to_string (code (request, error)) + " msg=["
		 + message (error) + "]");
	    return false;
	  }
	log (s + "compiled through the wire");
	std::vector<int> binds;
	if (m_case.tracer.count ("BIND"))
	  {
	    std::istringstream values (m_case.tracer.at ("BIND"));
	    for (std::string v; std::getline (values, v, ',');)
	      {
		binds.push_back (std::stoi (v));
	      }
	    for (size_t i = 0; i < binds.size (); i++)
	      {
		cci_bind_param (request, (int) i + 1, CCI_A_TYPE_INT, &binds[i], CCI_U_TYPE_INT, 0);
	      }
	    log (s + "bound " + std::to_string (binds.size ()) + " host variable(s)");
	  }
	if ((rc = cci_execute (request, 0, 0, &error)) < 0)
	  {
	    log (s + "FAIL db_execute_statement err=" + std::to_string (code (rc, error)) + " msg=[" + message (error)
		 + "]");
	    return false;
	  }
	log (s + "executed");
	std::string shown;
	if (!first_value (request, shown, error, rc))
	  {
	    log (s + "FAIL db_query_first_tuple err=" + std::to_string (rc < 0 ? code (rc, error) : 0) + " msg=["
		 + (rc < 0 ? message (error) : "no row") + "]");
	    return false;
	  }
	log ("M0_TRACER: first value = " + shown);
	if ((rc = cci_end_tran (con, CCI_TRAN_COMMIT, &error)) < 0)
	  {
	    log (s + "FAIL db_commit_transaction err=" + std::to_string (code (rc, error)) + " msg=[" + message (error)
		 + "]");
	    return false;
	  }
	// the kept statement runs again in a new transaction; when that fails it is compiled once more
	if (has ("REEXEC_DELAY", sid))
	  {
	    sleep ((unsigned) std::stoi (option ("REEXEC_DELAY", sid)));
	    if ((rc = cci_execute (request, 0, 0, &error)) >= 0)
	      {
		log (first_value (request, shown, error, rc) ? s + "kept re-execute value = " + shown
		     : s + "kept re-execute succeeded");
	      }
	    else
	      {
		log (s + "kept re-execute err=" + std::to_string (code (rc, error)));
		const int again = cci_prepare (con, sql.c_str (), 0, &error);
		if (again >= 0)
		  {
		    cci_close_req_handle (again);
		    log (s + "recompile succeeded err=0");
		  }
		else
		  {
		    log (s + "recompile failed err=" + std::to_string (code (again, error)));
		  }
	      }
	    cci_end_tran (con, CCI_TRAN_COMMIT, &error);
	  }
	if (m_case.tracer.count ("END"))
	  {
	    cci_close_req_handle (request);
	    if ((rc = cci_disconnect (con, &error)) < 0)
	      {
		log (s + "FAIL db_end_session err=" + std::to_string (code (rc, error)) + " msg=[" + message (error) + "]");
		return false;
	      }
	    log (s + "session ended");
	  }
	return true;
      }
  };

  std::string csql_value (const std::string &statement)
  {
    const auto r = R ().csql ({"-l", "-c", statement}, "");
    const std::regex value (".*: ([0-9]+)\\s*");
    for (const auto &line : lines (r.output))
      {
	std::smatch m;
	if (std::regex_match (line, m, value))
	  {
	    return m[1];
	  }
      }
    ADD_FAILURE () << "no value from csql: " << r.output;
    return "";
  }

  std::string event_log ()
  {
    std::string text;
    const auto dir = R ().dir / "log" / "server";
    if (fs::exists (dir))
      {
	for (const auto &entry : fs::directory_iterator (dir))
	  {
	    if (entry.path ().extension () == ".event")
	      {
		text += read_file (entry.path ());
	      }
	  }
      }
    return text;
  }

  bool fixture_made = false;

  void make_fixture ()
  {
    if (fixture_made)
      {
	return;
      }
    const char *tables =
	    "create table a7t (id int primary key, v int); insert into a7t values (1, 10), (2, 20), (3, 30);"
	    "create table a7e (id int); create table a7l (id int);"
	    "create table a7k (k int); insert into a7k values (1), (1), (1); create table a7cnt (x int);"
	    "create table a7big (id int, c char(2000)); insert into a7big select rownum, 'x' from db_class a, db_class b limit 4000;"
	    "create class a7m (x int) method class a7m_f () int function a7m_func file '/nonexistent/a7m.o';"
	    "create table a6t (x int); insert into a6t values (1), (2); create table a6o (x int); insert into a6o values (1);"
	    "create table a6r (x int); insert into a6r values (1), (2), (3); create table a6q (x int); insert into a6q values (4);"
	    "create table a6d (x int primary key, y int unique); insert into a6d values (1, 1);"
	    "create table a5u (id int primary key, x int, y int); insert into a5u values (1, 1, 0);"
	    "create table a3d (id int primary key, x int); insert into a3d values (1, 1), (2, 2);"
	    "create table a4r (id int primary key, x int); insert into a4r values (1, 1), (2, 2);"
	    "create table a1ref (x int) dont_reuse_oid; create table a1t (id int, r a1ref);"
	    "insert into a1ref values (7); insert into a1t select 1, a1ref from a1ref; drop table a1ref;"
	    "create table a1o (x int) dont_reuse_oid; create table a1p (id int, o a1o);"
	    "insert into a1o values (5); insert into a1p select 1, a1o from a1o;"
	    "create user a6u; grant select on a6t to a6u; grant select on a6o to a6u; grant select on a6r to a6u;"
	    "grant select on a6q to a6u; grant select on a6d to a6u;"
	    "create user a5n; grant select on a3d to a5n;";
    auto made = R ().csql ({"-c", tables}, "");
    ASSERT_EQ (made.status, 0) << made.output;
    ASSERT_EQ (made.output.find ("ERROR"), std::string::npos) << made.output;
    made = R ().csql ({"-i", (fs::path (env_or ("FOLD_TEST_SOURCE_DIR", "")) / "sql" / "wire_routines.sql").string ()}, "");
    ASSERT_EQ (made.status, 0) << made.output;
    ASSERT_EQ (made.output.find ("ERROR"), std::string::npos) << made.output;
    fixture_made = true;
  }
}

class FoldWire : public ::testing::TestWithParam<wire_case>
{
};

TEST_P (FoldWire, Statement)
{
  ASSERT_NO_FATAL_FAILURE (make_fixture ());
  wire_case c = GetParam ();
  if (c.expect.rfind ("@csql:", 0) == 0)
    {
      c.expect = csql_value (c.expect.substr (6));
    }
  const std::string out = (R ().dir / "tmp" / (std::string ("tracer-") + c.name + ".out")).string ();
  const size_t events_before = event_log ().size ();

  fflush (nullptr);
  const pid_t child = fork ();
  ASSERT_GE (child, 0);
  if (child == 0)
    {
      alarm (55);
      tracer t (c, out);
      _exit (t.run ());		// the sessions the case did not end are left open
    }
  pid_t beside = 0;
  std::string beside_out;
  if (!c.csql.empty ())
    {
      beside = R ().spawn ({"csql", "-u", "dba", "--no-auto-commit", "-c", c.csql, R ().db}, beside_out);
    }
  root::wait (child);
  if (beside > 0)
    {
      root::wait (beside);
    }
  if (c.hold > 0)
    {
      sleep ((unsigned) c.hold);
    }

  const std::string output = read_file (out);
  const auto all = lines (output);
  std::string joined;
  for (const auto &line : all)
    {
      joined += line + " ";
    }
  EXPECT_TRUE (std::regex_search (output, std::regex (c.outcome.empty () ? "M0_TRACER: SUCCESS" : c.outcome))) << output;
  if (!c.also.empty ())
    {
      EXPECT_TRUE (std::regex_search (joined, std::regex (c.also))) << output;
    }
  const std::string first = "M0_TRACER: first value = ";
  std::vector<std::string> values;
  for (const auto &line : all)
    {
      if (line.rfind (first, 0) == 0)
	{
	  values.push_back (line.substr (first.size ()));
	}
    }
  if (!c.expect.empty ())
    {
      EXPECT_EQ (std::count (values.begin (), values.end (), c.expect), c.count > 0 ? c.count : (long) values.size ())
	  << output;
      EXPECT_GE (std::count (values.begin (), values.end (), c.expect), 1) << output;
    }
  if (!c.values.empty ())
    {
      std::vector<std::string> wanted;
      std::istringstream stream (c.values);
      for (std::string v; stream >> v;)
	{
	  wanted.push_back (v);
	}
      std::sort (wanted.begin (), wanted.end ());
      std::sort (values.begin (), values.end ());
      EXPECT_EQ (values, wanted) << output;
    }
  if (!c.event.empty ())
    {
      EXPECT_NE (event_log ().find (c.event, events_before), std::string::npos) << c.event;
    }
  EXPECT_GT (R ().server_pid (), 0) << "the server is gone";
}

INSTANTIATE_TEST_SUITE_P (Cases, FoldWire, ::testing::ValuesIn (all_cases ()),
			  [] (const ::testing::TestParamInfo<wire_case> &info)
{
  return std::string (info.param.name);
});

int
main (int argc, char **argv)
{
  server_environment::instance ().server_extra = {{"CUBRID_UNIT_TEST_SESSION_STATE_TIMEOUT", "3"},
    {"CUBRID_UNIT_TEST_SESSION_CONTROL_PERIOD", "1"}
  };
  return fold_test::run_all (argc, argv, new server_environment ("fwire", std::string (root::SESSION_PARAMETERS)
			     + "stored_procedure=yes\n", brokers));
}
