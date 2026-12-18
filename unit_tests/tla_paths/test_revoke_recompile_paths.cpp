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
 * test_revoke_recompile_paths.cpp - a REVOKE, a grantee's prepared statement and a DROP driven along the paths of
 *                                   RevokeRecompile
 *
 * The spec (tooling repository docs/tla/CBRD-27430-A6, RevokeRecompile.tla) and its refinement map (MAP.md) describe
 * a REVOKE that removes other sessions' plans of the class, so their recompile checks the authorization again. A
 * path file is a TLC counterexample of one cfg. This test boots the server in-process on a database of its own and
 * runs the model's processes as session threads with a registered client, as driver_session_run makes them:
 *   0, the revoker (a DBA): RUpdate and RTouch are the REVOKE statement parked in au_revoke_class before and after
 *      its touch of the class, RCommit, RCleanup and RUnlock its commit parked in log_commit_local, RAbort its
 *      rollback (from "updated": the transaction is interrupted, so the statement fails before the touch);
 *   1..NS, the grantees (user U1): one statement on the class is one command, a new prepare (SPLock, SAu, SIns:
 *      parked in check_authorization of the class and at the end of xqmgr_prepare_query) followed by its execution,
 *      or the execution of the kept statement (SELook, SELock, SECheck: parked in xcache_find_xasl_id_for_execute);
 *      an execution that finds its plan gone recompiles as the CAS layer does. SAuOther is the check of another
 *      class's authorization in the same transaction (the same grants are read); SCommit and SAbort end the
 *      transaction (SAbort of a statement in flight interrupts it first);
 *   d, the dropper (a DBA): DRevoke and DFree are the two halves of sm_delete_class_mop of a class with an index
 *      and a grant.
 * SBegin (the isolation of the next transaction), SStmt, SSkipOther and SNext have no code of their own: marks.
 * After every step the code's state is compared with the model's: the grantee's lock on the class (sLock) and on
 * its authorization instance (auS), its authorization cache bits of the class (auc), and whether the plan of its
 * statement is still in the XASL cache (xdel of its handle); where each thread is (rev, pc, dropPc) is the site it
 * is parked at, checked by the step itself.
 *   - a witness path, or a recorded run's path, must be followed state by state;
 *   - a mutant path (the counterexample of the spec with a planted defect) and a reject path must be left by the
 *     code before the end. The same test fails on a build with the defect planted (the mutant's patch).
 */

#include "model_path.hpp"

#include "authenticate.h"
#include "authenticate_cache.hpp"
#include "boot_sr.h"
#include "class_object.h"
#include "client_session_context.hpp"
#include "connection_sr.h"
#include "critical_section.h"
#include "db.h"
#include "db_session.h"
#include "dbi.h"
#include "error_manager.h"
#include "lock_manager.h"
#include "log_impl.h"
#include "log_manager.h"
#include "message_catalog.h"
#include "network_interface_cl.h"
#include "parse_tree.h"
#include "session.h"
#include "system_parameter.h"
#include "thread_entry.hpp"
#include "thread_manager.hpp"
#include "transaction_cl.h"
#include "tz_support.h"
#include "work_space.h"
#include "xasl_cache.h"

#include "gtest/gtest.h"

#include <atomic>
#include <memory>
#include <set>

// network_interface_sr.cpp: how deep the thread is in the server half
extern thread_local unsigned int db_on_server;

namespace
{
  using model_path::scheduler;
  using stops = std::set<std::string>;

  std::string g_path_file;
  THREAD_ENTRY *g_boot_thread = nullptr;
  const std::chrono::milliseconds LOCK_STEP (2000);	// a step that takes a lock: blocked when it does not park by then
  const int LOCK_WAIT_SECONDS = 3;	// longer than LOCK_STEP

  const char *database ()
  {
    const char *name = getenv ("A6_PATHS_DB");
    return name != nullptr ? name : "a6pathsdb";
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

  // a session thread of the model: an actor with a thread entry and a registered in-process client
  struct session_thread
  {
    std::unique_ptr<model_path::actor> actor;
    std::string name;
    std::string user;
    std::string site = scheduler::IDLE;	// where it is parked after its last step
    THREAD_ENTRY *entry = nullptr;
    CSS_CONN_ENTRY *conn = nullptr;
    client_session_context *ctx = nullptr;
    int tran = NULL_TRAN_INDEX;
    int boot_error = NO_ERROR;
    std::atomic<int> error { NO_ERROR };	// of its last command
    // a grantee's statement on the class
    std::atomic<DB_SESSION *> statement { nullptr };
    std::atomic<bool> cancel { false };	// its transaction is being rolled back: no recompile
    bool fresh = true;	// the next statement is a new prepare
    OID auth_oid = OID_INITIALIZER;	// its user's authorization instance
    OID auth_class_oid = OID_INITIALIZER;
    std::string auc = "none";	// read by the thread: its authorization cache bits of the class
  };

  class revoke_recompile_driver
  {
    public:
      explicit revoke_recompile_driver (const model_path::path &p)
	: m_path (p)
	, m_ns (std::stoi (p.constant ("NS")))
      {
	scheduler::instance ().set_choice ([this] (const std::string &choice, const void *subject, bool computed)
	{
	  // the class whose authorization check the grantees' steps are
	  return choice == "auth.watched" ? OID_EQ (WS_OID ((MOP) subject), &m_t_oid) : computed;
	});

	open (m_r, "0", "DBA");
	// the classes and the grants of a run; an earlier item of this database left its own behind
	run (m_r, [this]
	{
	  for (const char *sql : { "CREATE USER u1", "DROP TABLE IF EXISTS d", "CREATE TABLE IF NOT EXISTS t (a INT)",
	    "CREATE TABLE IF NOT EXISTS o (a INT)", "CREATE TABLE d (a INT, b INT)",
	    "CREATE INDEX i_d ON d (a)", "GRANT SELECT ON t TO u1", "GRANT SELECT ON o TO u1",
	    "GRANT SELECT ON d TO u1"
	  })
	  {
	    (void) run_sql (sql);
	    er_clear ();
	  }
	  m_r.error = db_commit_transaction ();
	  MOP t = db_find_class ("t");
	  if (t != NULL)
	    {
	      m_t_oid = *WS_OID (t);
	    }
	  // the grantees' authorization instance, read here: a grantee that read it would hold it in its workspace
	  // before its first check does
	  DB_VALUE value;
	  MOP user = db_find_user ("U1");
	  if (user != NULL && db_get (user, "authorization", &value) == NO_ERROR && db_get_object (&value) != NULL)
	    {
	      MOP auth = db_get_object (&value);
	      m_auth_oid = *WS_OID (auth);
	      m_auth_class_oid = *WS_OID (ws_class_mop (auth));
	    }
	  (void) db_commit_transaction ();
	});
	open (m_d, "d", "DBA");
	for (int s = 1; s <= m_ns; s++)
	  {
	    session_thread &th = m_s[s];
	    open (th, std::to_string (s), "U1");
	    th.auth_oid = m_auth_oid;
	    th.auth_class_oid = m_auth_class_oid;
	    if (getenv ("MODEL_PATH_TRACE") != NULL)
	      {
		std::cerr << "grantee " << s << " authorization " << th.auth_oid.volid << "|" << th.auth_oid.pageid << "|"
			  << th.auth_oid.slotid << " of class " << th.auth_class_oid.volid << "|" << th.auth_class_oid.pageid
			  << "|" << th.auth_class_oid.slotid << std::endl;
	      }
	  }
      }

      ~revoke_recompile_driver ()
      {
	for (auto &kv : m_s)
	  {
	    kv.second.cancel = true;
	  }
	scheduler::instance ().uninstall ();
	// a thread that waits for a lock of another one (a step the code did not take) leaves its wait by the lock
	// timeout; the revoker and the dropper go first
	close (m_r);
	close (m_d);
	for (auto &kv : m_s)
	  {
	    close (kv.second);
	  }
      }

      // did every session boot and the revoker make the classes? (a path of any kind needs them)
      bool ready (std::string &why)
      {
	if (OID_ISNULL (&m_t_oid) || m_r.boot_error != NO_ERROR || m_d.boot_error != NO_ERROR)
	  {
	    why = " the revoker did not boot or made no class";
	    return false;
	  }
	for (auto &kv : m_s)
	  {
	    if (kv.second.boot_error != NO_ERROR || OID_ISNULL (&kv.second.auth_oid))
	      {
		why = " grantee " + kv.second.name + " did not boot: " + std::to_string (kv.second.boot_error) + ", "
		      + std::to_string (kv.second.error.load ());
		return false;
	      }
	  }
	return true;
      }

      // follows the path; returns the index of the first step the code did not follow, or steps.size ()
      std::size_t follow (std::string &why)
      {
	std::size_t i;
	// a reject path keeps the states of the run it changed an event of: only whether the code can take the
	// steps counts
	const bool states = m_path.expect.compare (0, 6, "reject") != 0;
	const bool trace = getenv ("MODEL_PATH_TRACE") != NULL;
	for (i = 1; i < m_path.steps.size (); i++)
	  {
	    if (trace)
	      {
		std::cerr << "step " << m_path.steps[i].n << " " << m_path.steps[i].action << " "
			  << m_path.steps[i].who () << std::endl;
	      }
	    if (!take (i, why) || (states && !compare (m_path.steps[i].state, why)))
	      {
		return i;
	      }
	  }
	return i;
      }

      // C5 on the code's own state: no grantee holds a lock on its authorization instance
      bool invariants_hold (std::string &why)
      {
	for (auto &kv : m_s)
	  {
	    if (lock_of (kv.second, kv.second.auth_oid, kv.second.auth_class_oid) != NULL_LOCK)
	      {
		why = "grantee " + kv.second.name + " holds a lock on its authorization instance";
		return false;
	      }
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

      // as driver_session_run: a context, a connection entry with no socket, the in-process client's boot
      void open (session_thread &th, const std::string &name, const char *user)
      {
	th.name = name;
	th.user = user;
	th.actor.reset (new model_path::actor (name));
	run (th, [&th]
	{
	  th.entry = claim ();
	  th.ctx = new client_session_context ();
	  csc_activate (th.ctx);
	  th.conn = css_make_conn (INVALID_SOCKET);
	  th.conn->client_type = DB_CLIENT_TYPE_DEFAULT;
	  (void) css_increment_num_conn (DB_CLIENT_TYPE_DEFAULT);
	  css_insert_into_active_conn_list (th.conn);
	  th.entry->conn_entry = th.conn;
	  db_on_server = 0;
	  AU_DISABLE_PASSWORDS ();
	  th.boot_error = db_restart_ex ("a6_paths", database (), th.user.c_str (), NULL, NULL, DB_CLIENT_TYPE_DEFAULT);
	  if (th.boot_error == NO_ERROR)
	    {
	      (void) session_adopt_client_context (th.entry, th.ctx);
	      th.tran = tm_Tran_index;
	      // a step the code cannot take waits for a lock: the wait ends by itself, after the driver gave up on it
	      (void) db_set_lock_timeout (LOCK_WAIT_SECONDS);
	    }
	});
      }

      // the thread runs what is left of its command, rolls back and leaves as a session thread does at its end
      void close (session_thread &th)
      {
	if (!th.actor)
	  {
	    return;
	  }
	(void) th.actor->post ([&th]
	{
	  if (th.boot_error == NO_ERROR)
	    {
	      DB_SESSION *statement = th.statement.exchange (nullptr);
	      if (statement != nullptr)
		{
		  db_close_session (statement);
		}
	      (void) db_abort_transaction ();
	      if (tm_Tran_index != NULL_TRAN_INDEX)
		{
		  (void) boot_unregister_client (tm_Tran_index);
		  tm_Tran_index = NULL_TRAN_INDEX;
		}
	    }
	  if (th.conn != nullptr)
	    {
	      th.entry->conn_entry = NULL;
	      css_prepare_shutdown_conn (th.conn);
	      css_free_conn (th.conn);
	    }
	  if (th.ctx != nullptr)
	    {
	      csc_deactivate ();
	      if (th.boot_error != NO_ERROR)
		{
		  csc_retire_and_delete (th.ctx);
		}
	    }
	});
	th.actor.reset ();
	if (th.entry != nullptr)
	  {
	    th.entry->conn_entry = NULL;
	    th.entry->tran_index = NULL_TRAN_INDEX;
	    th.entry->m_status = cubthread::entry::status::TS_DEAD;
	  }
      }

      // lets the thread go on until it parks at one of the sites, or is idle again; the sites in between are passed
      const std::string &go (session_thread &th, const stops &until = {},
			     std::chrono::milliseconds timeout = std::chrono::seconds (5))
      {
	do
	  {
	    th.site = scheduler::instance ().advance (th.name, timeout);
	  }
	while (!th.site.empty () && th.site != scheduler::IDLE && until.count (th.site) == 0);
	return th.site;
      }

      // gives the idle thread a command and lets it go on as go () does
      const std::string &start (session_thread &th, std::function<void ()> command, const stops &until = {},
				std::chrono::milliseconds timeout = std::chrono::seconds (5))
      {
	th.site = th.actor->post (std::move (command));
	if (!th.site.empty () && th.site != scheduler::IDLE && until.count (th.site) == 0)
	  {
	    (void) go (th, until, timeout);
	  }
	return th.site;
      }

      // a command the idle thread runs to its end
      bool run (session_thread &th, std::function<void ()> command)
      {
	return start (th, std::move (command)) == scheduler::IDLE;
      }

      // work in the thread's own thread wherever it is parked (its thread-local client state is read there)
      bool on_thread (session_thread &th, std::function<void ()> work)
      {
	if (th.site == scheduler::IDLE)
	  {
	    return run (th, std::move (work));
	  }
	const std::string at = th.site;
	std::string site = scheduler::instance ().inject (th.name, std::move (work));
	while (!site.empty () && site != at)
	  {
	    // a site of the work itself
	    site = scheduler::instance ().advance (th.name);
	  }
	return site == at;
      }

      bool expect (session_thread &th, const std::string &site, const char *what, std::string &why)
      {
	if (th.site != site)
	  {
	    why = " " + th.name + " is at " + (th.site.empty () ? "no site (blocked)" : th.site) + ", not at " + site
		  + " (" + what + "), error " + std::to_string (th.error.load ());
	    return false;
	  }
	return true;
      }

      // the lock the thread's transaction holds on an object
      LOCK lock_of (const session_thread &th, const OID &oid, const OID &class_oid)
      {
	const int save = g_boot_thread->tran_index;
	g_boot_thread->tran_index = th.tran;
	const LOCK lock = lock_get_object_lock (&oid, &class_oid);
	g_boot_thread->tran_index = save;
	return lock;
      }

      // a grantee's statement on the class: a new prepare and its execution, or the execution of the kept one; an
      // execution that finds its plan gone prepares again, as the CAS layer does (recompile_statement)
      void statement (session_thread &th, bool fresh)
      {
	th.error = NO_ERROR;
	er_clear ();
	for (int round = 0; round < 3; round++)
	  {
	    if (fresh)
	      {
		DB_SESSION *old = th.statement.exchange (nullptr);
		if (old != nullptr)
		  {
		    db_close_session (old);
		  }
		DB_SESSION *session = db_open_buffer ("SELECT a FROM dba.t");
		if (session == NULL || db_compile_statement (session) < 0)
		  {
		    th.error = er_errid () != NO_ERROR ? er_errid () : ER_FAILED;
		    if (session != NULL)
		      {
			db_close_session (session);
		      }
		    return;
		  }
		th.statement = session;
	      }
	    DB_QUERY_RESULT *result = NULL;
	    const int rc = db_execute_and_keep_statement (th.statement, 1, &result);
	    if (rc >= 0)
	      {
		if (result != NULL)
		  {
		    (void) db_query_end (result);
		  }
		th.error = NO_ERROR;
		return;
	      }
	    th.error = rc;
	    if (rc != ER_QPROC_INVALID_XASLNODE || th.cancel)
	      {
		return;
	      }
	    er_clear ();
	    fresh = true;
	  }
      }

      static std::string of (const std::map<std::string, std::string> &state, const char *name, int s)
      {
	return model_path::split (state.at (name), ':').at (s - 1);
      }

      bool take (std::size_t i, std::string &why)
      {
	std::string action = m_path.steps[i].action;
	const std::map<std::string, std::string> &from = m_path.steps[i - 1].state;
	const std::map<std::string, std::string> &to = m_path.steps[i].state;

	if (action == "Done")
	  {
	    return true;
	  }
	if (action == "RUpdate")
	  {
	    return start (m_r, [this] { m_r.error = run_sql ("REVOKE SELECT ON t FROM u1"); }, { "revoke.updated" })
		   == "revoke.updated" || expect (m_r, "revoke.updated", "the grants updated", why);
	  }
	if (action == "RTouch")
	  {
	    if (!expect (m_r, "revoke.updated", "before the touch", why)
		|| (go (m_r, { "revoke.touched" }, LOCK_STEP), !expect (m_r, "revoke.touched", "the class touched", why)))
	      {
		return false;
	      }
	    // the rest of the statement is no step of the model
	    (void) go (m_r);
	    return expect (m_r, scheduler::IDLE, "the REVOKE returned", why);
	  }
	if (action == "RCommit")
	  {
	    if (m_r.site == "revoke.updated")
	      {
		// a path with no touch: the statement returns from here
		(void) go (m_r, { "revoke.touched" }, LOCK_STEP);
	      }
	    if (!expect (m_r, scheduler::IDLE, "the REVOKE returned without a touch", why))
	      {
		return false;
	      }
	    (void) start (m_r, [this] { m_r.error = db_commit_transaction (); }, { "revoke.committed" });
	    return expect (m_r, "revoke.committed", "the REVOKE visible", why);
	  }
	if (action == "RCleanup")
	  {
	    (void) go (m_r, { "revoke.cleaned" });
	    return expect (m_r, "revoke.cleaned", "the modified class cleaned", why);
	  }
	if (action == "RUnlock")
	  {
	    (void) go (m_r);
	    return expect (m_r, scheduler::IDLE, "the commit returned", why);
	  }
	if (action == "RAbort")
	  {
	    if (m_r.site == "revoke.updated")
	      {
		// the fault of the model: the statement fails before its touch is done
		(void) logtb_set_tran_index_interrupt (NULL, m_r.tran, true);
		(void) go (m_r, { "revoke.touched" }, LOCK_STEP);
		if (!expect (m_r, scheduler::IDLE, "the REVOKE failed before its touch", why))
		  {
		    return false;
		  }
		if (m_r.error == NO_ERROR)
		  {
		    why = " the interrupted REVOKE did not fail";
		    return false;
		  }
	      }
	    const bool done = run (m_r, [this] { m_r.error = db_abort_transaction (); });
	    (void) logtb_set_tran_index_interrupt (NULL, m_r.tran, false);
	    return done || expect (m_r, scheduler::IDLE, "the rollback returned", why);
	  }
	if (action == "DRevoke" || action == "DFree")
	  {
	    const std::string site = action == "DRevoke" ? "drop.revoked" : "drop.freed";
	    if (m_d.site == scheduler::IDLE && !m_dropping)
	      {
		m_dropping = true;
		(void) start (m_d, [this] { m_d.error = run_sql ("DROP TABLE d"); }, { "drop.revoked", "drop.freed" });
		return expect (m_d, site, "the first half of the DROP", why);
	      }
	    (void) go (m_d, { "drop.revoked", "drop.freed" });
	    if (!expect (m_d, site, "the second half of the DROP", why))
	      {
		return false;
	      }
	    (void) go (m_d);
	    if (!expect (m_d, scheduler::IDLE, "the DROP returned", why) || m_d.error != NO_ERROR)
	      {
		why += " the DROP failed: " + std::to_string (m_d.error.load ());
		return false;
	      }
	    return run (m_d, [this] { m_d.error = db_commit_transaction (); });
	  }

	const int s = std::stoi (m_path.steps[i].who ());
	session_thread &th = m_s.at (s);
	const std::string pc_from = of (from, "pc", s);
	const std::string pc = of (to, "pc", s);
	if (action == "Hidden")
	  {
	    // a step the recorded run did not log, named by what it did to the session
	    action = pc_from == "idle" ? "SBegin" : pc_from == "stmt" ? "SStmt" : pc_from == "pre" ? "SSkipOther" : "SNext";
	  }
	if (action == "SBegin")
	  {
	    const bool rr = of (to, "iso", s) == "RR";
	    return expect (th, scheduler::IDLE, "between two transactions", why) && run (th, [&th, rr]
	    {
	      th.error = db_set_isolation (rr ? TRAN_REPEATABLE_READ : TRAN_READ_COMMITTED);
	    });
	  }
	if (action == "SStmt")
	  {
	    th.fresh = pc == "pre";
	    return expect (th, scheduler::IDLE, "between two statements", why);
	  }
	if (action == "SSkipOther" || action == "SNext")
	  {
	    return true;
	  }
	if (action == "SAuOther")
	  {
	    // the grants are read for another class; an earlier statement of the transaction does the same read
	    return on_thread (th, []
	    {
	      MOP other = db_find_class ("dba.o");
	      if (other != NULL)
		{
		  (void) db_check_authorization (other, DB_AUTH_SELECT);
		}
	      er_clear ();
	    })
	    || expect (th, scheduler::IDLE, "the other class checked", why);
	  }
	if (action == "SPLock")
	  {
	    if (th.site == scheduler::IDLE)
	      {
		const bool fresh = th.fresh;
		(void) start (th, [this, &th, fresh] { statement (th, fresh); }, { "auth.locked" }, LOCK_STEP);
	      }
	    else
	      {
		// the execution found its plan gone and prepares again
		(void) go (th, { "auth.locked" }, LOCK_STEP);
	      }
	    return expect (th, "auth.locked", "the class locked for the compile", why);
	  }
	if (action == "SAu")
	  {
	    const std::string site = pc == "ins" ? "auth.passed" : "auth.refused";
	    if (!expect (th, "auth.locked", "before the check", why)
		|| (go (th, { "auth.passed", "auth.refused" }), !expect (th, site, "the outcome of the check", why)))
	      {
		return false;
	      }
	    if (pc == "end")
	      {
		// the statement ends with the refusal
		(void) go (th);
		if (!expect (th, scheduler::IDLE, "the refused statement returned", why) || th.error == NO_ERROR)
		  {
		    why += " the refused statement did not fail";
		    return false;
		  }
	      }
	    return true;
	  }
	if (action == "SIns")
	  {
	    (void) go (th, { "prepare.inserted" });
	    return expect (th, "prepare.inserted", "the plan in the cache", why);
	  }
	if (action == "SELook")
	  {
	    const stops looked = { "execute.found", "execute.gone" };
	    if (th.site == scheduler::IDLE)
	      {
		(void) start (th, [this, &th] { statement (th, false); }, looked);
	      }
	    else
	      {
		(void) go (th, looked);
	      }
	    return expect (th, pc == "elock" ? "execute.found" : "execute.gone", "the lookup of the kept plan", why);
	  }
	if (action == "SELock")
	  {
	    (void) go (th, { "execute.locked" }, LOCK_STEP);
	    return expect (th, "execute.locked", "the plan's classes locked", why);
	  }
	if (action == "SECheck")
	  {
	    (void) go (th, { "execute.removed" });
	    if (pc == "pre")
	      {
		return expect (th, "execute.removed", "the plan removed while it waited for the lock", why);
	      }
	    if (!expect (th, scheduler::IDLE, "the plan ran", why) || th.error != NO_ERROR)
	      {
		why += " the statement failed: " + std::to_string (th.error.load ());
		return false;
	      }
	    return true;
	  }
	if (action == "SCommit")
	  {
	    return expect (th, scheduler::IDLE, "at the end of its statement", why)
		   && (run (th, [&th] { th.error = db_commit_transaction (); })
		       || expect (th, scheduler::IDLE, "the commit returned", why));
	  }
	if (action == "SAbort")
	  {
	    if (th.site != scheduler::IDLE)
	      {
		// a statement in flight: it fails (the model's lock timeout or deadlock) and does not prepare again
		th.cancel = true;
		(void) logtb_set_tran_index_interrupt (NULL, th.tran, true);
		(void) go (th);
		if (!expect (th, scheduler::IDLE, "the statement in flight ended", why))
		  {
		    return false;
		  }
	      }
	    const bool done = run (th, [&th] { th.error = db_abort_transaction (); });
	    (void) logtb_set_tran_index_interrupt (NULL, th.tran, false);
	    th.cancel = false;
	    return done || expect (th, scheduler::IDLE, "the rollback returned", why);
	  }
	why = " no driver step for action " + action;
	return false;
      }

      // is the plan of the grantee's statement in the XASL cache? (false: none known to the client yet)
      bool plan_of (session_thread &th, bool &live)
      {
	DB_SESSION *session = th.statement;
	if (session == nullptr || session->statements == NULL || session->statements[0] == NULL
	    || session->statements[0]->xasl_id == NULL || XASL_ID_IS_NULL (session->statements[0]->xasl_id))
	  {
	    return false;
	  }
	const XASL_ID xid = *session->statements[0]->xasl_id;
	XASL_CACHE_ENTRY *entry = NULL;
	live = false;
	if (xcache_find_sha1 (g_boot_thread, &xid.sha1, XASL_CACHE_SEARCH_GENERIC, &entry, NULL) == NO_ERROR
	    && entry != NULL)
	  {
	    live = entry->xasl_id.time_stored.sec == xid.time_stored.sec
		   && entry->xasl_id.time_stored.usec == xid.time_stored.usec;
	    xcache_unfix (g_boot_thread, entry);
	  }
	er_clear ();
	return true;
      }

      bool compare (const std::map<std::string, std::string> &model, std::string &why)
      {
	for (auto &kv : m_s)
	  {
	    const int s = kv.first;
	    session_thread &th = kv.second;
	    std::map<std::string, std::string> code;
	    code["sLock"] = lock_of (th, m_t_oid, *oid_Root_class_oid) != NULL_LOCK ? "TRUE" : "FALSE";
	    code["auS"] = lock_of (th, th.auth_oid, th.auth_class_oid) != NULL_LOCK ? "TRUE" : "FALSE";
	    if (!on_thread (th, [this, &th]
	    {
	      MOP t = ws_mop (&m_t_oid, sm_Root_class_mop);
		unsigned int *bits = t != NULL && t->object != NULL ? Au_cache.get_cache_bits ((SM_CLASS *) t->object) : NULL;
		th.auc = bits == NULL || *bits == AU_CACHE_INVALID ? "none" : (*bits & AU_SELECT) != 0 ? "grant" : "revoked";
	      }))
	    {
	      why = " " + th.name + " did not read its authorization cache";
	      return false;
	    }
	    code["auc"] = th.auc;
	    for (const auto &c : code)
	      {
		const std::string m = of (model, c.first.c_str (), s);
		if (m != c.second)
		  {
		    why = " " + c.first + " of " + th.name + " is " + c.second + " in the code, " + m + " in the model";
		    return false;
		  }
	      }
	    bool live;
	    const int handle = std::stoi (of (model, "handle", s));
	    // the plan the client holds is the model's handle once the prepare has returned to it
	    if (handle != 0 && th.site == scheduler::IDLE && plan_of (th, live))
	      {
		const bool removed = of (model, "xdel", handle) == "TRUE";
		if (removed == live)
		  {
		    why = " the plan of " + th.name + " is " + (live ? "in the cache" : "gone") + ", xdel of its handle is "
			  + (removed ? "TRUE" : "FALSE") + " in the model";
		    return false;
		  }
	      }
	  }
	return true;
      }

      const model_path::path &m_path;
      const int m_ns;
      OID m_t_oid = OID_INITIALIZER;
      OID m_auth_oid = OID_INITIALIZER;
      OID m_auth_class_oid = OID_INITIALIZER;
      session_thread m_r, m_d;
      std::map<int, session_thread> m_s;
      bool m_dropping = false;
  };
}

TEST (RevokeRecompilePath, Follow)
{
  model_path::path p = model_path::load (g_path_file);
  ASSERT_FALSE (p.steps.empty ()) << g_path_file;
  ASSERT_NO_FATAL_FAILURE (boot ());
  scheduler::instance ().install ({ "auth.", "prepare.", "execute.", "revoke.", "drop." });

  std::string why;
  std::size_t followed = 0;
  bool holds;
  bool ready;
  {
    revoke_recompile_driver d (p);
    ready = d.ready (why);
    if (ready)
      {
	followed = d.follow (why);
      }
    std::string inv;
    holds = d.invariants_hold (inv);
    if (!holds)
      {
	why += " | invariant: " + inv;
      }
  }
  (void) xboot_shutdown_server (g_boot_thread, ER_THREAD_FINAL);
  ASSERT_TRUE (ready) << p.cfg << ":" << why;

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
      std::cerr << "usage: test_revoke_recompile_paths <path file>" << std::endl;
      return 2;
    }
  g_path_file = argv[1];
  return RUN_ALL_TESTS ();
}
