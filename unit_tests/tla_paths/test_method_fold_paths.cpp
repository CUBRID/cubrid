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
 * test_method_fold_paths.cpp - a routine's callbacks in a folded session driven along the paths of MethodFold
 *
 * The spec (tooling repository docs/tla/CBRD-27430-A7, MethodFold.tla) extends CscSessions with the callbacks a
 * stored routine raises while a statement of the session runs; its refinement map is MAP.md. The paths are those of
 * MethodFoldPaths (the same model with one op per dispatch and cached nested plans, what the code can do) and of the
 * recorded runs. The life of the sessions is driven by the driver of CscSessions (csc_sessions_driver.hpp). There is
 * no PL server in this process: the session's thread plays the PL executor and the outer query's executor, with the
 * calls they make:
 *   TStart   the outer executor's state when it evaluates the routine: the server hat, a frame of the error stack, a
 *            fixed page, the outer query's unpack info on the thread and in its query entry;
 *   TCall    cubpl::get_session () and xs_callback_send () of one packed request, parked inside method_dispatch (),
 *            or at its end when the depth is refused; a nested call is made where the query of the dispatch above is
 *            parked;
 *   TQuery1, TQuery2  the execution of a prepared statement by callback_handler::execute (), parked at the start and
 *            the end of qmgr_process_query (); the statement was prepared by a dispatch of its own, which the driver
 *            makes right before (the model's TQuery1 is the routine's prepare and execute);
 *   TErr     a prepare that fails; TCommit an end-transaction request;
 *   TDone, TExit  the end of method_dispatch_internal () and the return of the dispatch; an error status is a
 *            callback of a routine whose owner does not exist, whose error answer fails to pack;
 *   TNext, TResume  no code of their own (the next callback is the next TCall; what the executor finds when it
 *            resumes is compared);  TEnd  the outer executor's state released;
 *   PClone   the unpack info a parallel scan worker of the outer query would clone from (the function clone_xasl ()
 *            takes it from), read by the test's own thread.
 * After every step the code's state is compared with the model's: the session's dispatch depth (dep), its hat, the
 * depth of its error stack above the statement's start (el), its current error (cur), the thread's unpack info (uxi),
 * the outer executor's fix (fix), and the handles its callback handler holds and has deferred (hq, hd).
 *   - a witness path, or a recorded run's path, must be followed state by state;
 *   - a mutant path (the counterexample of the spec with a planted defect) and a reject path must be left by the
 *     code before the end. The same test fails on a build with the defect planted (the mutant's patch).
 */

#include "csc_sessions_driver.hpp"

#include "mem_block.hpp"
#include "sp_constants.hpp"
#include "method_struct_invoke.hpp"
#include "method_struct_query.hpp"
#include "network_callback_sr.hpp"
#include "packer.hpp"
#include "page_buffer.h"
#include "pl_session.hpp"
#include "query_manager.h"
#include "sp_context_rules.hpp"
#include "xasl_unpack_info.hpp"

// under CUBRID_UNIT_TEST_ENABLED: method_callback.cpp, px_scan_task.cpp
extern void bridge_method_callback_handles (client_session_context *ctx, int *live, int *deferred);
extern bool bridge_method_callback_count_agrees (client_session_context *ctx);
extern XASL_UNPACK_INFO *bridge_px_scan_unpack_source (QMGR_QUERY_ENTRY *query_entry, THREAD_ENTRY *main_thread_p);

namespace
{
  using csc_paths::thread_of_model;
  using model_path::scheduler;

  std::string g_path_file;
  THREAD_ENTRY *g_boot_thread = nullptr;

  const char *database ()
  {
    const char *name = getenv ("A7_PATHS_DB");
    return name != nullptr ? name : "a7pathsdb";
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

  // what a dispatch of the routine asks for
  enum class request { NOTHING, QUERY, FAILING_QUERY, COMMIT, UNKNOWN_USER, VICTIM, QUERY_FAILS, COMMIT_FAILS };

  // the next callback response fails to pack (the dispatch ends with an error status after its work)
  bool g_fail_pack = false;

  // the statement of a session that calls the routine: the outer executor's state, and what its thread read last
  struct statement_of_model
  {
    bool started = false;
    bool query = false;	// the outer statement is a query (else a CALL statement)
    XASL_UNPACK_INFO *outer = nullptr;	// the outer query's unpack info (never read: only where it is counts)
    QMGR_QUERY_ENTRY query_entry;	// the outer query's entry, as far as a scan worker reads it
    PAGE_PTR page = NULL;
    VPID vpid = { 0, 0 };
    int er_base = 0;	// the depth of the error stack before the statement
    std::vector<std::string> home;	// where the thread is parked between the steps of each open dispatch
    bool query_ahead = false;	// the dispatch that is open prepared its statement; the model makes the handle later
    int failed = 0;	// the prepares that failed
    // read by the thread
    int dep = 0, er_depth = 0, error = NO_ERROR;
    bool client_hat = false, fixed = false;
    // the last call
    request last = request::NOTHING;
    bool gate = true;
    int send_error = NO_ERROR;
  };

  class method_fold_driver : public csc_paths::csc_sessions_driver
  {
    public:
      method_fold_driver (const model_path::path &p, const char *database)
	: csc_sessions_driver (p, database)
	, m_deep_at (std::stoi (p.constant ("DeepAt")))
      {
      }

      ~method_fold_driver () override
      {
	// a statement the path left open: its thread runs what is left of its callbacks, then the outer executor's
	// state goes, before the session's thread leaves as the base driver has it leave
	scheduler::instance ().uninstall ();
	for (auto &kv : m_statement)
	  {
	    statement_of_model &st = kv.second;
	    thread_of_model &th = m_thread[kv.first];
	    if (!st.started)
	      {
		continue;
	      }
	    // by value: a thread still parked in a dispatch runs this after the driver is gone
	    THREAD_ENTRY *entry = th.entry;
	    PAGE_PTR page = st.page;
	    const int er_base = st.er_base;
	    XASL_UNPACK_INFO *outer = st.outer;
	    (void) th.actor->post ([entry, page, er_base, outer]
	    {
	      if (page != NULL && pgbuf_get_hold_count (entry) > 0)
		{
		  pgbuf_unfix (entry, page);
		}
	      while (er_stack_depth () > er_base)
		{
		  er_stack_pop ();
		}
	      er_clear ();
	      set_xasl_unpack_info_ptr (entry, NULL);
	      sp_Sa_query_request = false;
	      db_on_server = 0;
	      free (outer);
	    });
	  }
      }

    protected:
      static std::string sp_of (const std::map<std::string, std::string> &state, int s)
      {
	return at (state, "sp", s);
      }

      bool in_work (int t) override
      {
	// inside a dispatch of its statement
	return m_statement[t].started && m_statement[t].home.size () > 1;
      }

      std::string hidden_work (std::size_t i, int t) const override
      {
	const std::string action = t >= 1 && t <= m_n ? work_action (i, t, "Hidden") : std::string ("Hidden");
	return action == "Hidden" ? "TDoneWork" : action;
      }

      // a step that moves no thread of CscSessions is of the session whose statement it changes
      int thread_of (std::size_t i) const override
      {
	const int t = csc_sessions_driver::thread_of_life (i);
	if (t != 0)
	  {
	    return t;
	  }
	for (const char *name :
	     { "sp", "dep", "ops", "pw", "cur"
	     })
	  {
	    const std::vector<std::string> from = by_index (m_path.steps[i - 1].state.at (name));
	    const std::vector<std::string> to = by_index (m_path.steps[i].state.at (name));
	    for (std::size_t k = 0; k < to.size (); k++)
	      {
		if (from[k] != to[k])
		  {
		    return (int) k + 1;
		  }
	      }
	  }
	return 0;
      }

      // the action of MethodFold a step is: the paths of MethodFoldPaths name every step NextP, a recorded run names
      // the events it logged
      std::string work_action (std::size_t i, int s, const std::string &event) const
      {
	static const std::map<std::string, std::string> logged =
	{
	  { "Call", "TCall" }, { "Exit", "TExit" }, { "Query1", "TQuery1" }, { "Query2", "TQuery2" }, { "Commit", "TCommit" }
	};
	if (logged.count (event) != 0)
	  {
	    return logged.at (event);
	  }
	const std::map<std::string, std::string> &from = m_path.steps[i - 1].state;
	const std::map<std::string, std::string> &to = m_path.steps[i].state;
	if (at (from, "pw", s) == "ready" && at (to, "pw", s) == "done")
	  {
	    return "PClone";
	  }
	const std::string sp = sp_of (from, s), sp2 = sp_of (to, s);
	const bool op = at (from, "ops", s) != at (to, "ops", s);
	if (sp == "idle" && sp2 == "call")
	  {
	    return "TStart";
	  }
	if (sp == "call")
	  {
	    return "TCall";
	  }
	if (sp == "disp" && op)
	  {
	    if (sp2 != "disp")
	      {
		return "TQuery1";
	      }
	    // a rollback inside the dispatch shows when the outer query holds a fix (else it looks as a callback error)
	    if (from.at ("victimIn") != to.at ("victimIn") || at (from, "fix", s) != at (to, "fix", s))
	      {
		return "TVictim";
	      }
	    return at (to, "cur", s) == "cb" && at (from, "cur", s) != "cb" ? "TErr" : "TCommit";
	  }
	if (sp == "q2" && sp2 == "disp")
	  {
	    return "TQuery2";
	  }
	if (sp == "disp" && sp2 == "dexit")
	  {
	    return "TDone";
	  }
	if (sp == "dexit")
	  {
	    return "TExit";
	  }
	if (sp == "resume" && sp2 == "stend")
	  {
	    return "TResume";
	  }
	if (sp == "stend" && sp2 == "idle")
	  {
	    return "TEnd";
	  }
	if (op && sp2 == "call")
	  {
	    return "TNext";
	  }
	return event;
      }

      // what the dispatch that the TCall at step i opens asks for: its op, or the status it ends with
      request request_of (std::size_t i, int s) const
      {
	const std::map<std::string, std::string> &to = m_path.steps[i].state;
	if (sp_of (to, s) == "dexit")
	  {
	    // refused above the depth limit
	    return request::NOTHING;
	  }
	const std::string depth = at (to, "dep", s);
	for (std::size_t k = i + 1; k < m_path.steps.size (); k++)
	  {
	    if (thread_of (k) != s)
	      {
		continue;
	      }
	    const std::string action = work_action (k, s, m_path.steps[k].action);
	    if (action == "TQuery1")
	      {
		return dispatch_fails (k, s) ? request::QUERY_FAILS : request::QUERY;
	      }
	    if (action == "TErr")
	      {
		return request::FAILING_QUERY;
	      }
	    if (action == "TVictim")
	      {
		return request::VICTIM;
	      }
	    if (action == "TCommit")
	      {
		return dispatch_fails (k, s) ? request::COMMIT_FAILS : request::COMMIT;
	      }
	    if (action == "TDone")
	      {
		// an error status of the dispatch (the frame's st, which the path prints in the record of the depth)
		const std::string &frames = m_path.steps[k].state.at ("fr");
		return frames.find ("'st': 'err'") != std::string::npos ? request::UNKNOWN_USER : request::NOTHING;
	      }
	    if (action == "TStep7" || action == "DStep7")
	      {
		break;
	      }
	  }
	return request::NOTHING;
      }

      // does the dispatch open at step k end with an error status (its TDone, at the same depth)?
      bool dispatch_fails (std::size_t k, int s) const
      {
	const std::string depth = at (m_path.steps[k - 1].state, "dep", s);
	for (std::size_t j = k + 1; j < m_path.steps.size (); j++)
	  {
	    const std::map<std::string, std::string> &st = m_path.steps[j].state;
	    if (thread_of (j) != s || at (st, "dep", s) != depth)
	      {
		continue;
	      }
	    if (work_action (j, s, m_path.steps[j].action) == "TDone")
	      {
		return at (st, "cur", s) == "fail";
	      }
	  }
	return false;
      }

      // one request of the routine, packed as the PL executor packs it
      static int send (THREAD_ENTRY *entry, int command, std::function<void (packing_packer &, cubmem::extensible_block &,
		       cubmethod::header &)> pack)
      {
	packing_packer packer;
	cubmem::extensible_block eb;
	cubmethod::header header (0, command);
	pack (packer, eb, header);
	return xs_callback_send (entry, eb);
      }

      // the routine's callback: the pl session of the thread's session, the request, its response
      static void call (thread_of_model &th, statement_of_model &st, request what)
      {
	st.last = what;
	st.gate = cubpl::get_session () != nullptr;
	st.send_error = NO_ERROR;
	if (!st.gate)
	  {
	    return;
	  }
	THREAD_ENTRY *entry = th.entry;
	int handle = -1;
	auto response = [&handle] (cubmem::block & b)
	{
	  packing_unpacker unpacker (b.ptr, b.dim);
	  int code;
	  unpacker.unpack_int (code);
	  if (code == METHOD_RESPONSE_SUCCESS && handle == -2)
	    {
	      cubmethod::prepare_info info;
	      info.unpack (unpacker);
	      handle = info.handle_id;
	    }
	  return NO_ERROR;
	};
	auto prepare = [&] (const char *sql)
	{
	  handle = -2;
	  st.send_error = send (entry, METHOD_REQUEST_CALLBACK, [sql] (packing_packer & packer, cubmem::extensible_block & eb,
				cubmethod::header & header)
	  {
	    packer.set_buffer_and_pack_all (eb, header, std::string (), (int) METHOD_CALLBACK_QUERY_PREPARE, std::string (sql),
					    (int) 0,
					    (int) NULL_TRANID);
	  });
	  if (st.send_error == NO_ERROR)
	    {
	      (void) xs_callback_receive (entry, response);
	    }
	};
	switch (what)
	  {
	  case request::QUERY:
	  case request::VICTIM:
	  case request::QUERY_FAILS:
	    prepare ("SELECT charset FROM db_root");
	    if (st.send_error == NO_ERROR && handle >= 0)
	      {
		const int id = handle;
		handle = -1;
		g_fail_pack = what == request::QUERY_FAILS;
		st.send_error = send (entry, METHOD_REQUEST_CALLBACK, [id] (packing_packer & packer, cubmem::extensible_block & eb,
				      cubmethod::header & header)
		{
		  cubmethod::execute_request execute;
		  execute.handler_id = id;
		  execute.execute_flag = 0;
		  execute.max_field = 0;
		  execute.is_forward_only = 1;
		  execute.has_parameter = 0;
		  packer.set_buffer_and_pack_all (eb, header, std::string (), (int) METHOD_CALLBACK_QUERY_EXECUTE, execute);
		});
		if (st.send_error == NO_ERROR)
		  {
		    (void) xs_callback_receive (entry, response);
		  }
	      }
	    break;
	  case request::FAILING_QUERY:
	    prepare ("SELECT no_such_column FROM db_root");
	    break;
	  case request::COMMIT:
	  case request::COMMIT_FAILS:
	    // COMMIT_FAILS: the commit runs, then its answer fails to pack, so the dispatch ends with an error status
	    g_fail_pack = what == request::COMMIT_FAILS;
	    st.send_error = send (entry, METHOD_REQUEST_CALLBACK, [] (packing_packer & packer, cubmem::extensible_block & eb,
				  cubmethod::header & header)
	    {
	      packer.set_buffer_and_pack_all (eb, header, std::string (), (int) METHOD_CALLBACK_END_TRANSACTION, (int) 1);
	    });
	    if (st.send_error == NO_ERROR)
	      {
		(void) xs_callback_receive (entry, response);
	      }
	    break;
	  case request::UNKNOWN_USER:
	    // a callback of a routine whose owner does not exist: answered with the error, not run (CBRD-28782); the
	    // answer fails to pack, so the dispatch ends with an error status
	    g_fail_pack = true;
	    st.send_error = send (entry, METHOD_REQUEST_CALLBACK, [] (packing_packer & packer, cubmem::extensible_block & eb,
				  cubmethod::header & header)
	    {
	      packer.set_buffer_and_pack_all (eb, header, std::string ("no_such_user_of_a7"),
					      (int) METHOD_CALLBACK_END_TRANSACTION, (int) 1);
	    });
	    if (st.send_error == NO_ERROR)
	      {
		(void) xs_callback_receive (entry, response);
	      }
	    break;
	  case request::NOTHING:
	    // a request no reply waits for, with nothing to free
	    st.send_error = send (entry, METHOD_REQUEST_END, [] (packing_packer & packer, cubmem::extensible_block & eb,
				  cubmethod::header & header)
	    {
	      std::vector<int> handlers;
	      packer.set_buffer_and_pack_all (eb, header, handlers);
	    });
	    break;
	  }
      }

      // lets the thread go on until it parks at the site named (the sites in between are passed) or comes home
      bool go_to (thread_of_model &th, const std::string &until, const std::string &home, const char *what, std::string &why)
      {
	for (int k = 0; k < 64 && th.site != until; k++)
	  {
	    th.site = scheduler::instance ().advance (th.name);
	    if (th.site.empty () || th.site == home)
	      {
		break;
	      }
	  }
	if (th.site != until)
	  {
	    why = " " + th.name + " went to " + (th.site.empty () ? "no site" : th.site) + " to " + what + ", not to " + until;
	    return false;
	  }
	return true;
      }

      // work in the thread's own thread, wherever it is parked
      bool on_thread (thread_of_model &th, std::function<void ()> work)
      {
	if (th.site == scheduler::IDLE)
	  {
	    return th.actor->post (std::move (work)) == scheduler::IDLE;
	  }
	const std::string at_site = th.site;
	std::string site = scheduler::instance ().inject (th.name, std::move (work));
	return site == at_site;
      }

      bool take_work (std::size_t i, int s, const std::string &event, std::string &why) override
      {
	static const char *IDLE = scheduler::IDLE;
	const std::map<std::string, std::string> &from = m_path.steps[i - 1].state;
	const std::map<std::string, std::string> &to = m_path.steps[i].state;
	if (s < 1 || s > m_n)
	  {
	    return true;	// the model's stutter at its end
	  }
	const std::string action = work_action (i, s, event);
	thread_of_model &th = m_thread[s];
	statement_of_model &st = m_statement[s];

	if (action == "Hidden" || action == "NextP" || action == "TNext" || action == "TResume" || action == "TDoneWork")
	  {
	    return true;	// no code of their own
	  }
	if (action == "TStart")
	  {
	    if (th.site != IDLE)
	      {
		why = " " + th.name + " is at " + th.site + ", not free to start a statement";
		return false;
	      }
	    // the depth the routine may nest to is the model's (the choices of a client's boot are over)
	    scheduler::instance ().set_choice ([this] (const std::string &choice, const void *subject, bool computed)
	    {
	      if (choice == "handler.as_call")
		{
		  // every handle the model makes may be a CALL's: its execute leaves the call_info its handler owns
		  return true;
		}
	      if (choice == "callback.pack_fails" && g_fail_pack)
		{
		  g_fail_pack = false;
		  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (size_t) 0);
		  return true;
		}
	      return choice == "dispatch.too_deep" ? tran_get_libcas_depth () > m_deep_at : computed;
	    });
	    st.query = at (to, "okind", s) == "query";
	    th.site = th.actor->post ([&th, &st]
	    {
	      er_clear ();
	      st.er_base = er_stack_depth ();
	      // a query's callbacks run inside its SQL statement (qmgr_execute_query); a CALL statement's do not
	      sp_Sa_query_request = st.query;
	      st.outer = (XASL_UNPACK_INFO *) calloc (1, sizeof (XASL_UNPACK_INFO));
	      memset ((void *) &st.query_entry, 0, sizeof (st.query_entry));
	      st.query_entry.xasl_unpack_info = st.outer;
	      // the executor: in the server half, its query's unpack info on the thread, a frame of the error stack, a
	      // page of its scan fixed
	      db_on_server = 1;
	      set_xasl_unpack_info_ptr (th.entry, st.outer);
	      er_stack_push ();
	      st.page = st.query ? pgbuf_fix (th.entry, &st.vpid, OLD_PAGE, PGBUF_LATCH_READ, PGBUF_UNCONDITIONAL_LATCH) : NULL;
	      st.started = true;
	    });
	    st.home.assign (1, IDLE);
	    return th.site == IDLE && (st.page != NULL) == st.query;
	  }
	if (action == "TEnd")
	  {
	    th.site = th.actor->post ([&th, &st]
	    {
	      if (st.page != NULL && pgbuf_get_hold_count (th.entry) > 0)
		{
		  pgbuf_unfix (th.entry, st.page);
		}
	      st.page = NULL;
	      sp_Sa_query_request = false;
	      er_stack_pop ();
	      er_clear ();
	      set_xasl_unpack_info_ptr (th.entry, NULL);
	      db_on_server = 0;
	      free (st.outer);
	      st.outer = nullptr;
	      st.started = false;
	    });
	    return th.site == IDLE;
	  }
	if (action == "PClone")
	  {
	    // the scan worker's source, under the mutex clone_xasl () takes it under
	    pthread_mutex_lock (&th.entry->m_px_lock_mutex);
	    const XASL_UNPACK_INFO *source = bridge_px_scan_unpack_source (&st.query_entry, th.entry);
	    pthread_mutex_unlock (&th.entry->m_px_lock_mutex);
	    const bool bad = source != st.outer;
	    if (bad != (to.at ("xaslBad") == "TRUE"))
	      {
		why = std::string (" the worker of session ") + th.name + " clones from " + (bad ? "another" : "the outer query's")
		      + " unpack info, xaslBad=" + to.at ("xaslBad") + " in the model";
		return false;
	      }
	    return true;
	  }
	if (!st.started)
	  {
	    why = " session " + th.name + " has no statement for " + action;
	    return false;
	  }
	const std::string home = st.home.back ();
	if (action == "TCall")
	  {
	    const request what = request_of (i, s);
	    const std::string sp = sp_of (to, s);
	    const bool dispatched = at (from, "dep", s) != at (to, "dep", s);
	    if (th.site != home)
	      {
		why = " " + th.name + " is at " + th.site + ", not where its routine raises a callback (" + home + ")";
		return false;
	      }
	    std::function<void ()> work = [&th, &st, what] { call (th, st, what); };
	    th.site = home == IDLE ? th.actor->post (std::move (work)) : scheduler::instance ().inject (th.name, std::move (work));
	    if (!dispatched)
	      {
		// the model's call did not reach a dispatch (no pl session for the thread, no in-process path)
		if (th.site != home)
		  {
		    why = " the call of " + th.name + " was dispatched (it is at " + th.site + "); the model's was not";
		    return false;
		  }
		return true;
	      }
	    st.query_ahead = false;
	    if ((what == request::QUERY || what == request::VICTIM || what == request::QUERY_FAILS) && sp == "disp")
	      {
		// the dispatch of the prepare, then the one of the execute
		if (th.site != "dispatch.in" || !go_to (th, "dispatch.done", home, "end the prepare", why))
		  {
		    why += " (the prepare of " + th.name + " is at " + th.site + ")";
		    return false;
		  }
		th.site = scheduler::instance ().advance (th.name);
		st.query_ahead = true;
	      }
	    const std::string until = sp == "dexit" ? "dispatch.done" : "dispatch.in";
	    if (th.site != until && ! (th.site == "dispatch.in" && go_to (th, until, home, "be refused or notified", why)))
	      {
		why += " the call of " + th.name + " is at " + (th.site.empty () ? "no site" : th.site) + ", not at " + until;
		return false;
	      }
	    st.home.push_back (until);
	    return true;
	  }
	if (action == "TQuery1")
	  {
	    if (!go_to (th, "query.in", home, "start its query", why))
	      {
		return false;
	      }
	    st.query_ahead = false;
	    st.home.back () = "query.in";
	    return true;
	  }
	if (action == "TVictim")
	  {
	    // the callback's query ends with a write the server refuses: exit_server rolls the transaction back
	    if (!go_to (th, "query.out", home, "end its query", why))
	      {
		return false;
	      }
	    th.site = scheduler::instance ().inject (th.name, []
	    {
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_DB_NO_MODIFICATIONS, 0);
	    });
	    st.query_ahead = false;
	    st.failed++;	// its handle stays; the model's TVictim makes none
	    if (th.site != "query.out" || !go_to (th, "dispatch.done", "", "end its request", why))
	      {
		return false;
	      }
	    st.home.back () = "dispatch.done";
	    return true;
	  }
	if (action == "TQuery2")
	  {
	    if (!go_to (th, "query.out", home, "end its query", why))
	      {
		return false;
	      }
	    st.home.back () = "query.out";
	    return true;
	  }
	if (action == "TErr" || action == "TCommit" || action == "TDone")
	  {
	    if (th.site != "dispatch.done" && !go_to (th, "dispatch.done", "", "end its request", why))
	      {
		return false;
	      }
	    st.failed += action == "TErr" ? 1 : 0;
	    st.home.back () = "dispatch.done";
	    return true;
	  }
	if (action == "TExit")
	  {
	    if (st.home.size () < 2)
	      {
		why = " no dispatch of " + th.name + " is open";
		return false;
	      }
	    if (th.site != "dispatch.done" && !go_to (th, "dispatch.done", "", "end its request", why))
	      {
		return false;
	      }
	    st.home.pop_back ();
	    const std::string back = st.home.back ();
	    th.site = scheduler::instance ().advance (th.name);
	    if (th.site != back)
	      {
		why = " " + th.name + " returned from its dispatch to " + (th.site.empty () ? "no site" : th.site) + ", not to " + back;
		return false;
	      }
	    return true;
	  }
	why = " no driver step for action " + action;
	return false;
      }

      // the members of a set the path prints as a comma list
      static std::vector<std::string> by_comma (const std::string &value)
      {
	std::vector<std::string> out;
	std::size_t start = 0;
	while (!value.empty () && start <= value.size ())
	  {
	    const std::size_t end = value.find (',', start);
	    out.push_back (value.substr (start, end == std::string::npos ? std::string::npos : end - start));
	    if (end == std::string::npos)
	      {
		break;
	      }
	    start = end + 1;
	  }
	return out;
      }

      static int bridge_count_live_and_deferred (client_session_context *ctx)
      {
	int live = 0, deferred = 0;
	bridge_method_callback_handles (ctx, &live, &deferred);
	return live + deferred;
      }

      // the number of members of a set the path prints as a comma list
      static int members (const std::string &value)
      {
	return value.empty () ? 0 : (int) std::count (value.begin (), value.end (), ',') + 1;
      }

      bool compare_work (const std::map<std::string, std::string> &model, std::string &why) override
      {
	for (int s = 1; s <= m_n; s++)
	  {
	    thread_of_model &th = m_thread[s];
	    statement_of_model &st = m_statement[s];
	    const std::string sp = sp_of (model, s);
	    if (!st.started || th.site.empty ())
	      {
		continue;
	      }
	    if (!on_thread (th, [&th, &st]
	    {
	      st.dep = tran_get_libcas_depth ();
		st.client_hat = db_on_server == 0;
		st.er_depth = er_stack_depth ();
		st.error = er_errid ();
		st.fixed = pgbuf_get_hold_count (th.entry) > 0;
	      }))
	    {
	      why = " " + th.name + " did not read its own state";
	      return false;
	    }
	    const XASL_UNPACK_INFO *unpack_info = get_xasl_unpack_info_ptr (th.entry);
	    std::map<std::string, std::string> code;
	    code["dep"] = std::to_string (st.dep);
	    if (st.home.back ().compare (0, 6, "query.") != 0)
	      {
		// (a query that is running is in its server half, which has frames of its own on the error stack)
		code["hat"] = st.client_hat ? "cl" : "sv";
		// each query of a dispatch above that is running has one frame of its server half
		const int queries = (int) std::count (st.home.begin (), st.home.end (), "query.in");
		code["el"] = std::to_string (st.er_depth - st.er_base - queries);
	      }
	    // COMMIT_FAILS: the commit's answer is the response that fails to pack, so the error is set as the commit
	    // returns; the model gives the dispatch its error status at its end (TDone, sp leaves "disp")
	    const bool commit_answered = st.last == request::COMMIT_FAILS && sp == "disp";
	    code["cur"] = st.error == NO_ERROR || commit_answered ? "none" : st.error == ER_SP_TOO_MANY_NESTED_CALL ? "deep"
			  : st.last == request::UNKNOWN_USER || st.last == request::QUERY_FAILS
			  || st.last == request::COMMIT_FAILS ? "fail"
			  : st.last == request::FAILING_QUERY || st.last == request::VICTIM ? "cb"
			  : "error " + std::to_string (st.error);
	    code["uxi"] = unpack_info == NULL ? "nil" : unpack_info == st.outer ? "outer" : "nested";
	    code["fix"] = st.fixed ? "1" : "0";
	    for (const auto &c : code)
	      {
		const std::string m = at (model, c.first.c_str (), s);
		if (m != c.second)
		  {
		    why = " " + c.first + " of " + th.name + " is " + c.second + " in the code, " + m + " in the model";
		    return false;
		  }
	      }
	  }
	// a use after free, a double delete of a call_info: the code did none
	for (const char *ghost :
	     { "hUaf", "ciBad", "plUaf"
	     })
	  {
	    if (model.at (ghost) == "TRUE")
	      {
		why = std::string (" the model has ") + ghost + "; the code did not";
		return false;
	      }
	  }
	if (model.at ("nested") == "TRUE")
	  {
	    why = " the model's dispatch entered the bracket again; the code's did not (the bracket's mutex is not recursive)";
	    return false;
	  }
	for (int s = 1; s <= m_n; s++)
	  {
	    thread_of_model &th = m_thread[s];
	    statement_of_model &st = m_statement[s];
	    // the handles of the session's callback handler, while its context exists; the statement of the open
	    // dispatch is prepared before the model's TQuery1 makes its handle
	    int live = 0, deferred = 0;
	    if (m_session[s].ctx != nullptr && at (model, "cst", s) == "live" && at (model, "sst", s) != "none")
	      {
		bridge_method_callback_handles (m_session[s].ctx, &live, &deferred);
		// the count a transaction end and the session's yield check read instead of the table
		if (!bridge_method_callback_count_agrees (m_session[s].ctx))
		  {
		    why = " the handler of " + th.name + " counts other live handles than its table holds";
		    return false;
		  }
		// (a prepare that failed keeps its handler, which holds no statement: the model's TErr makes no handle)
		// the model's Loc: the session's handler, or the one process handler of the mutant process_handler
		const std::string loc = m_process_handler ? "0" : std::to_string (s);
		// the handler session s uses holds another session's handles (the model's crossH, read from its state)
		int own = 0, theirs = 0;
		for (const char *set :
		     { "hq.", "hd."
		     })
		  {
		    for (const std::string &h : by_comma (model.at (set + loc)))
		      {
			(h.compare (0, h.find (':'), std::to_string (s)) == 0 ? own : theirs)++;
		      }
		  }
		// (plus the handles the model does not make: a prepare ahead of its execute, a failed query's)
		int untracked = 0;
		for (auto &kv : m_statement)
		  {
		    if (m_process_handler || kv.first == s)
		      {
			untracked += (kv.second.query_ahead ? 1 : 0) + kv.second.failed;
		      }
		  }
		const int model_live = members (model.at ("hq." + loc)) + untracked;
		const int own_untracked = (st.query_ahead ? 1 : 0) + st.failed;
		theirs += untracked - own_untracked;
		if ((bridge_count_live_and_deferred (m_session[s].ctx) > own + own_untracked) != (theirs > 0))
		  {
		    why = " the handler of " + th.name + (theirs > 0 ? " holds only" : " holds more than") + " its own session's handles"
			  + " in the code; the model's holds " + std::to_string (theirs) + " of another session";
		    return false;
		  }
		const int model_deferred = members (model.at ("hd." + loc));
		// with no statement running, only the total counts: the end of a transaction outside a dispatch (the
		// session's end) defers the handles the model keeps in hq until the handler retires
		const bool total_only = sp_of (model, s) == "idle";
		if (total_only ? live + deferred != model_live + model_deferred
		    : live != model_live || deferred != model_deferred)
		  {
		    why = " the handler of " + th.name + " holds " + std::to_string (live) + " handles and has deferred "
			  + std::to_string (deferred) + " in the code; the model " + std::to_string (model_live) + " and "
			  + std::to_string (model_deferred);
		    return false;
		  }
	      }
	  }
	return true;
      }

    private:
      const int m_deep_at;
      const bool m_process_handler = m_path.constant ("Mutant") == "\"process_handler\"";
      std::map<int, statement_of_model> m_statement;
  };
}

TEST (MethodFoldPath, Follow)
{
  model_path::path p = model_path::load (g_path_file);
  ASSERT_FALSE (p.steps.empty ()) << g_path_file;
  // the control daemon's rounds are the test's; a session without a connection expires after a second
  setenv ("CUBRID_UNIT_TEST_SESSION_STATE_TIMEOUT", "1", 1);
  setenv ("CUBRID_UNIT_TEST_SESSION_CONTROL_PERIOD", "3600", 1);
  ASSERT_NO_FATAL_FAILURE (boot ());
  scheduler::instance ().install ({ "csc.", "session.", "dispatch.", "query." });

  std::string why;
  std::size_t followed;
  {
    method_fold_driver d (p, database ());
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
      std::cerr << "usage: test_method_fold_paths <path file>" << std::endl;
      return 2;
    }
  g_path_file = argv[1];
  return RUN_ALL_TESTS ();
}
