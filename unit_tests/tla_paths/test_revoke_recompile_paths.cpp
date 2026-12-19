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
 * test_revoke_recompile_paths.cpp - a REVOKE and grantee sessions using stmt_cache and auth_epoch driven along the
 *                                   paths of RevokeRecompile
 *
 * The spec (tooling repository docs/tla/CBRD-27430-A6, RevokeRecompile.tla) and its refinement map (MAP.md) describe
 * a non-blocking REVOKE (no sm_touch_class) that advances logtb_Auth_epoch after logtb_complete_mvcc, paired with
 * per-session stmt_cache and Au_cache.kept_epoch checked against tm_Tran_auth_epoch from
 * locator_find_lockhint_class_oids.
 *
 * Optional trace recording: when A6_TRACE_OUT is set in the environment, a standalone driver records real runs from
 * the instrumented build (no path file checking) for RevokeRecompileTrace validation.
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
#include "db_stmt_cache.hpp"
#include "dbi.h"
#include "error_manager.h"
#include "lock_manager.h"
#include "log_impl.h"
#include "log_manager.h"
#include "message_catalog.h"
#include "network_interface_cl.h"
#include "session.h"
#include "system_parameter.h"
#include "thread_entry.hpp"
#include "thread_manager.hpp"
#include "transaction_cl.h"
#include "tz_support.h"
#include "work_space.h"

#include "gtest/gtest.h"

#include <atomic>
#include <fstream>
#include <memory>
#include <mutex>
#include <set>

// network_interface_sr.cpp: how deep the thread is in the server half
extern thread_local unsigned int db_on_server;
// network_interface_cl.c (under CUBRID_UNIT_TEST_ENABLED)
extern THREAD_ENTRY *bridge_enter_server (void);
extern void bridge_exit_server (THREAD_ENTRY *thread_p);
// log_tran_table.c (exported via log_impl.h: logtb_get_auth_epoch_of_view)

namespace
{
  using model_path::scheduler;
  using stops = std::set<std::string>;

  std::string g_path_file;
  THREAD_ENTRY *g_boot_thread = nullptr;
  const std::chrono::milliseconds LOCK_STEP (2000);
  const int LOCK_WAIT_SECONDS = 3;
  const char *TARGET_SQL = "SELECT a FROM dba.t";

  const char *database ()
  {
    const char *name = getenv ("A6_PATHS_DB");
    return name != nullptr ? name : "a6pathsdb";
  }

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
    prm_set_bool_value (PRM_ID_CALL_STACK_DUMP_ON_ERROR, false);
    prm_set_integer_list_value (PRM_ID_CALL_STACK_DUMP_ACTIVATION, NULL);
  }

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

  struct session_thread
  {
    std::unique_ptr<model_path::actor> actor;
    std::string name;
    std::string user;
    std::string site = scheduler::IDLE;
    THREAD_ENTRY *entry = nullptr;
    CSS_CONN_ENTRY *conn = nullptr;
    client_session_context *ctx = nullptr;
    int tran = NULL_TRAN_INDEX;
    int boot_error = NO_ERROR;
    std::atomic<int> error { NO_ERROR };
    std::unique_ptr<stmt_cache::store> stmt_store;
    // observed client/cache state read on the session thread
    std::string auc = "none";
    INT64 kept_epoch = 0;
    INT64 tran_epoch = 0;
    bool check_pending = true;
    INT64 snap_epoch = 0;
    bool snap_valid = false;
    bool used_fast_path = false;
    bool ran_check_kept = false;
    bool ran_au_compute = false;
    bool did_other_snap = false;
  };

  class trace_logger
  {
    public:
      explicit trace_logger (const char *path)
	: m_out (path != nullptr ? path : "")
      {
      }

      bool active () const
      {
	return m_out.is_open ();
      }

      void log (const std::string &a, int p = -1, int ok = -1)
      {
	if (!m_out.is_open ())
	  {
	    return;
	  }
	std::lock_guard<std::mutex> lock (m_mu);
	m_out << "a=" << a;
	if (p >= 0)
	  {
	    m_out << " p=" << p;
	  }
	if (ok >= 0)
	  {
	    m_out << " ok=" << ok;
	  }
	m_out << "\n";
	m_out.flush ();
      }

    private:
      std::mutex m_mu;
      std::ofstream m_out;
  };

  class revoke_recompile_driver
  {
    public:
      revoke_recompile_driver (const model_path::path *p, int ns)
	: m_path (p)
	, m_ns (ns)
      {
	open (m_r, "0", "DBA", false);
	run (m_r, [this]
	{
	  for (const char *sql : { "CREATE USER u1", "DROP TABLE IF EXISTS t", "CREATE TABLE t (a INT)",
	    "INSERT INTO t VALUES (1)", "GRANT SELECT ON t TO u1"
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
	  (void) db_commit_transaction ();
	});
	m_base_epoch = read_global_epoch ();

	for (int s = 1; s <= m_ns; s++)
	  {
	    session_thread &th = m_s[s];
	    open (th, std::to_string (s), "U1", true);
	  }
      }

      ~revoke_recompile_driver ()
      {
	scheduler::instance ().uninstall ();
	close (m_r);
	for (auto &kv : m_s)
	  {
	    close (kv.second);
	  }
      }

      bool ready (std::string &why)
      {
	if (OID_ISNULL (&m_t_oid) || m_r.boot_error != NO_ERROR || m_base_epoch <= 0)
	  {
	    why = " revoker did not boot or made no class";
	    return false;
	  }
	for (auto &kv : m_s)
	  {
	    if (kv.second.boot_error != NO_ERROR || !kv.second.stmt_store)
	      {
		why = " grantee " + kv.second.name + " did not boot: " + std::to_string (kv.second.boot_error) + ", "
		      + std::to_string (kv.second.error.load ());
		return false;
	      }
	  }
	return true;
      }

      std::size_t follow (std::string &why)
      {
	std::size_t i;
	const bool states = m_path->expect.compare (0, 6, "reject") != 0;
	const bool trace = getenv ("MODEL_PATH_TRACE") != NULL;
	for (i = 1; i < m_path->steps.size (); i++)
	  {
	    if (trace)
	      {
		std::cerr << "step " << m_path->steps[i].n << " " << m_path->steps[i].action << " "
			  << m_path->steps[i].who () << std::endl;
	      }
	    if (!take (i, why) || (states && !compare (m_path->steps[i].state, why)))
	      {
		return i;
	      }
	  }
	return i;
      }

      // Record one of two real scenarios against the instrumented build for RevokeRecompileTrace.
      bool record_scenario (const std::string &scenario, trace_logger &logger, std::string &why)
      {
	if (scenario == "revoke-while-open")
	  {
	    session_thread &s1 = m_s.at (1);
	    // tx1 (RC): warm kept statement and Au_cache
	    if (!run (s1, [&s1] { s1.error = db_set_isolation (TRAN_READ_COMMITTED); })
		|| !record_stmt (s1, 1, false, logger, why)
		|| !run (s1, [&s1] { s1.error = db_commit_transaction (); }))
	      {
		return false;
	      }
	    logger.log ("SCommit", 1);

	    // tx2 (RC): holds sLock via SLockHint while revoker updates and commits
	    if (!run (s1, [&s1]
	    {
	      s1.error = db_set_isolation (TRAN_READ_COMMITTED);
		db_invalidate_mvcc_snapshot_before_statement ();
	      }))
	    {
	      return false;
	    }
	    (void) start (s1, [this, &s1] { statement (s1, false); }, { "auth.lockhint" }, LOCK_STEP);
	    if (!expect (s1, "auth.lockhint", "s1 holds lockhint", why))
	      {
		return false;
	      }
	    logger.log ("SLockHint", 1);

	    // Revoker runs REVOKE while s1 holds sLock (non-blocking)
	    if (start (m_r, [this] { m_r.error = run_sql ("REVOKE SELECT ON t FROM u1"); }, { "revoke.updated" },
		       LOCK_STEP)
		!= "revoke.updated")
	      {
		return expect (m_r, "revoke.updated", "revoke blocked by open reader", why);
	      }
	    logger.log ("RUpdate", 0);
	    (void) go (m_r);
	    if (!expect (m_r, scheduler::IDLE, "revoke finished", why) || m_r.error != NO_ERROR)
	      {
		return false;
	      }
	    (void) start (m_r, [this] { m_r.error = db_commit_transaction (); }, { "revoke.mvcc" });
	    if (!expect (m_r, "revoke.mvcc", "revoke mvcc visible", why))
	      {
		return false;
	      }
	    logger.log ("RCommitMvcc", 0);
	    (void) go (m_r, { "revoke.epoch" });
	    if (!expect (m_r, "revoke.epoch", "revoke auth epoch moved", why))
	      {
		return false;
	      }
	    logger.log ("RCommitEpoch", 0);
	    (void) go (m_r);
	    if (!expect (m_r, scheduler::IDLE, "revoke commit finished", why) || m_r.error != NO_ERROR)
	      {
		return false;
	      }

	    // s1 finishes check_kept (reuses kept epoch=1 grant) and commits
	    (void) go (s1, { "au.check_kept" });
	    if (!expect (s1, "au.check_kept", "s1 checked kept cache", why))
	      {
		return false;
	      }
	    logger.log ("SAuCheck", 1, 1);
	    (void) go (s1);
	    if (!expect (s1, scheduler::IDLE, "s1 pre-revoke tx succeeded", why) || s1.error != NO_ERROR)
	      {
		why = "s1 pre-revoke tx failed: " + std::to_string (s1.error.load ());
		return false;
	      }
	    (void) run (s1, [&s1] { s1.error = db_commit_transaction (); });
	    logger.log ("SCommit", 1);

	    // tx3 (RC): new tx after REVOKE must be refused
	    if (!run (s1, [&s1] { s1.error = db_set_isolation (TRAN_READ_COMMITTED); })
		|| !record_stmt (s1, 1, false, logger, why))
	      {
		return false;
	      }
	    if (s1.error == NO_ERROR)
	      {
		why = "post-REVOKE tx unexpectedly succeeded";
		return false;
	      }
	    (void) run (s1, [&s1] { s1.error = db_commit_transaction (); });
	    logger.log ("SCommit", 1);
	    return true;
	  }

	if (scenario == "h1-rr-then-refused")
	  {
	    session_thread &s1 = m_s.at (1);
	    // tx1 (RR): build snapshot before REVOKE, leave statement not yet compiled
	    if (!run (s1, [&s1] { s1.error = db_set_isolation (TRAN_REPEATABLE_READ); }))
	      {
		return false;
	      }
	    (void) start (s1, [&s1]
	    {
	      THREAD_ENTRY *tp = bridge_enter_server ();
	      (void) logtb_get_mvcc_snapshot (tp);
	      bridge_exit_server (tp);
	    }, { "snap.epoch_read" });
	    if (!expect (s1, "snap.epoch_read", "s1 read epoch before build", why))
	      {
		return false;
	      }
	    logger.log ("SOtherSnap1", 1);
	    (void) go (s1, { "snap.built" });
	    if (!expect (s1, "snap.built", "s1 built RR snapshot", why))
	      {
		return false;
	      }
	    logger.log ("SOtherSnap2", 1);
	    (void) go (s1);
	    if (!expect (s1, scheduler::IDLE, "s1 snapshot idle", why))
	      {
		return false;
	      }

	    // Revoker updates and commits REVOKE while RR snapshot is open
	    if (start (m_r, [this] { m_r.error = run_sql ("REVOKE SELECT ON t FROM u1"); }, { "revoke.updated" },
		       LOCK_STEP)
		!= "revoke.updated")
	      {
		return expect (m_r, "revoke.updated", "revoke updated", why);
	      }
	    logger.log ("RUpdate", 0);
	    (void) go (m_r);
	    (void) start (m_r, [this] { m_r.error = db_commit_transaction (); }, { "revoke.mvcc" });
	    if (!expect (m_r, "revoke.mvcc", "revoke mvcc", why))
	      {
		return false;
	      }
	    logger.log ("RCommitMvcc", 0);
	    (void) go (m_r, { "revoke.epoch" });
	    if (!expect (m_r, "revoke.epoch", "revoke epoch", why))
	      {
		return false;
	      }
	    logger.log ("RCommitEpoch", 0);
	    (void) go (m_r);

	    // s1 compiles under its pre-REVOKE RR snapshot (sees grant, epoch=1), commits
	    if (!record_stmt (s1, 1, true, logger, why))
	      {
		return false;
	      }
	    if (s1.error != NO_ERROR)
	      {
		why = "H1 RR compile failed: " + std::to_string (s1.error.load ());
		return false;
	      }
	    (void) run (s1, [&s1] { s1.error = db_commit_transaction (); });
	    logger.log ("SCommit", 1);

	    // tx2 (RC): after H1 committed, new tx sees epoch=2, invalidates kept Au_cache, refused!
	    if (!run (s1, [&s1] { s1.error = db_set_isolation (TRAN_READ_COMMITTED); })
		|| !record_stmt (s1, 1, false, logger, why))
	      {
		return false;
	      }
	    if (s1.error == NO_ERROR)
	      {
		why = "post-H1 tx unexpectedly succeeded";
		return false;
	      }
	    (void) run (s1, [&s1] { s1.error = db_commit_transaction (); });
	    logger.log ("SCommit", 1);
	    return true;
	  }

	why = "unknown scenario " + scenario;
	return false;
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

      void open (session_thread &th, const std::string &name, const char *user, bool is_grantee)
      {
	th.name = name;
	th.user = user;
	th.actor.reset (new model_path::actor (name));
	run (th, [&th, is_grantee]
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
	      (void) db_set_lock_timeout (LOCK_WAIT_SECONDS);
	      if (is_grantee)
		{
		  // construct store on owner thread; warm seen_recently once so the first path statement can keep
		  th.stmt_store.reset (new stmt_cache::store (8));
		  DB_SESSION *warm = db_open_buffer_copy (TARGET_SQL);
		  if (warm != NULL && db_compile_statement (warm) >= 0)
		    {
		      th.stmt_store->make_record (TARGET_SQL, 0, warm);
		    }
		  if (warm != NULL)
		    {
		      db_close_session (warm);
		    }
		  er_clear ();
		  (void) db_abort_transaction ();
		}
	    }
	});
      }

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
	      th.stmt_store.reset ();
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

      bool run (session_thread &th, std::function<void ()> command)
      {
	return start (th, std::move (command)) == scheduler::IDLE;
      }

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

      LOCK lock_of (const session_thread &th, const OID &oid, const OID &class_oid)
      {
	const int save = g_boot_thread->tran_index;
	g_boot_thread->tran_index = th.tran;
	const LOCK lock = lock_get_object_lock (&oid, &class_oid);
	g_boot_thread->tran_index = save;
	return lock;
      }

      std::string epoch_label (INT64 ep) const
      {
	if (ep == 0)
	  {
	    return "0";
	  }
	return ep == m_base_epoch ? "1" : "2";
      }

      // CAS-like prepare/execute using stmt_cache::store
      void statement (session_thread &th, bool is_rr)
      {
	(void) is_rr;
	th.error = NO_ERROR;
	er_clear ();
	int take_err = NO_ERROR;
	DB_SESSION *sess = th.stmt_store->take (TARGET_SQL, 0, &take_err);
	if (sess == NULL && take_err != NO_ERROR)
	  {
	    th.error = take_err;
	    return;
	  }
	if (sess == NULL)
	  {
	    sess = db_open_buffer_copy (TARGET_SQL);
	    if (sess == NULL || db_compile_statement (sess) < 0)
	      {
		th.error = er_errid () != NO_ERROR ? er_errid () : ER_FAILED;
		if (sess != NULL)
		  {
		    db_close_session (sess);
		  }
		return;
	      }
	    th.stmt_store->make_record (TARGET_SQL, 0, sess);
	  }
	DB_QUERY_RESULT *result = NULL;
	const int rc = db_execute_and_keep_statement (sess, 1, &result);
	if (rc < 0)
	  {
	    th.error = rc;
	    db_close_session (sess);
	    return;
	  }
	if (result != NULL)
	  {
	    (void) db_query_end (result);
	  }
	if (stmt_cache::has_record (sess))
	  {
	    th.stmt_store->keep (TARGET_SQL, 0, sess);
	  }
	else
	  {
	    db_close_session (sess);
	  }
      }

      bool record_stmt (session_thread &th, int p, bool is_rr, trace_logger &logger, std::string &why)
      {
	(void) start (th, [this, &th, is_rr] { statement (th, is_rr); }, { "auth.lockhint" }, LOCK_STEP);
	if (!expect (th, "auth.lockhint", "stmt lockhint", why))
	  {
	    return false;
	  }
	logger.log ("SLockHint", p);
	stops next = { "au.check_kept", "snap.epoch_read", "au.computed" };
	(void) go (th, next);
	if (th.site == "au.check_kept")
	  {
	    (void) go (th, { "snap.epoch_read", "au.computed" });
	    if (th.site == scheduler::IDLE)
	      {
		logger.log ("SAuCheck", p, th.error == NO_ERROR ? 1 : 0);
		return true;
	      }
	    logger.log ("SAuCheck", p, -1);
	  }
	if (th.site == "snap.epoch_read")
	  {
	    logger.log ("SAuSnap1", p);
	    (void) go (th, { "snap.built" });
	    if (!expect (th, "snap.built", "au snap built", why))
	      {
		return false;
	      }
	    logger.log ("SAuSnap2", p);
	    (void) go (th, { "au.computed" });
	  }
	if (th.site == "au.computed")
	  {
	    (void) go (th);
	    if (!expect (th, scheduler::IDLE, "au compute returned", why))
	      {
		return false;
	      }
	    logger.log ("SAuCompute", p, th.error == NO_ERROR ? 1 : 0);
	    return true;
	  }
	why = "unexpected site during record_stmt: " + th.site;
	return false;
      }

      static std::string of (const std::map<std::string, std::string> &state, const char *name, int s)
      {
	auto it = state.find (name);
	if (it != state.end ())
	  {
	    return model_path::split (it->second, ':').at (s - 1);
	  }
	return state.at (std::string (name) + "." + std::to_string (s));
      }

      bool take (std::size_t i, std::string &why)
      {
	std::string action = m_path->steps[i].action;
	const std::map<std::string, std::string> &from = m_path->steps[i - 1].state;
	const std::map<std::string, std::string> &to = m_path->steps[i].state;

	if (action == "Done")
	  {
	    return true;
	  }
	if (action == "RUpdate")
	  {
	    if (start (m_r, [this] { m_r.error = run_sql ("REVOKE SELECT ON t FROM u1"); }, { "revoke.updated" },
		       LOCK_STEP)
		!= "revoke.updated")
	      {
		return expect (m_r, "revoke.updated", "the grants updated without waiting for sLock", why);
	      }
	    (void) go (m_r);
	    return expect (m_r, scheduler::IDLE, "the REVOKE returned", why)
		   && (m_r.error == NO_ERROR || (why = "REVOKE failed: " + std::to_string (m_r.error.load ()), false));
	  }
	if (action == "RCommitMvcc" || action == "RCommitEpoch")
	  {
	    const std::string want = action == "RCommitMvcc" ? "revoke.mvcc" : "revoke.epoch";
	    if (m_r.site == scheduler::IDLE)
	      {
		(void) start (m_r, [this] { m_r.error = db_commit_transaction (); }, { "revoke.mvcc", "revoke.epoch" });
	      }
	    else
	      {
		(void) go (m_r, { "revoke.mvcc", "revoke.epoch" });
	      }
	    if (!expect (m_r, want, "log_publish_commit ordering", why))
	      {
		return false;
	      }
	    if (to.at ("rev") == "done")
	      {
		(void) go (m_r);
		return expect (m_r, scheduler::IDLE, "commit returned", why);
	      }
	    return true;
	  }
	if (action == "RAbort")
	  {
	    return run (m_r, [this] { m_r.error = db_abort_transaction (); });
	  }

	const int s = std::stoi (m_path->steps[i].who ());
	session_thread &th = m_s.at (s);
	const std::string pc_from = of (from, "pc", s);
	const std::string pc = of (to, "pc", s);
	const bool is_rr = of (to, "iso", s) == "RR";
	if (action == "Hidden")
	  {
	    action = pc_from == "idle" ? "SBegin" : pc_from == "stmt" ? "SStmt" : pc_from == "pre" ? "SSkipOther" : "SNext";
	  }
	if (action == "SBegin")
	  {
	    return expect (th, scheduler::IDLE, "between transactions", why) && run (th, [&th, is_rr]
	    {
	      th.error = db_set_isolation (is_rr ? TRAN_REPEATABLE_READ : TRAN_READ_COMMITTED);
	    });
	  }
	if (action == "SStmt")
	  {
	    th.used_fast_path = false;
	    th.ran_check_kept = false;
	    th.ran_au_compute = false;
	    th.did_other_snap = false;
	    if (!is_rr)
	      {
		if (!run (th, [] { db_invalidate_mvcc_snapshot_before_statement (); }))
		  {
		    why = "failed to invalidate RC snapshot";
		    return false;
		  }
	      }
	    if (pc == "end")
	      {
		// Model took the stmt_cache fast path (no lockhint, no check_kept)
		th.used_fast_path = true;
		(void) start (th, [this, &th, is_rr] { statement (th, is_rr); }, { "auth.lockhint", "au.check_kept" });
		if (th.site != scheduler::IDLE)
		  {
		    why = "stmt_cache did not take fast path; parked at " + th.site;
		    return false;
		  }
		if (th.error != NO_ERROR)
		  {
		    why = "fast path statement failed: " + std::to_string (th.error.load ());
		    return false;
		  }
	      }
	    return true;
	  }
	if (action == "SSkipOther" || action == "SNext")
	  {
	    return true;
	  }
	if (action == "SOtherSnap1")
	  {
	    const bool build_first = of (to, "snap", s) != of (from, "snap", s);
	    const std::string want = build_first ? "snap.built" : "snap.epoch_read";
	    th.did_other_snap = true;
	    (void) start (th, [&th]
	    {
	      THREAD_ENTRY *tp = bridge_enter_server ();
	      (void) logtb_get_mvcc_snapshot (tp);
	      bridge_exit_server (tp);
	    }, { "snap.epoch_read", "snap.built" });
	    return expect (th, want, "other snapshot step 1 order", why);
	  }
	if (action == "SOtherSnap2")
	  {
	    const std::string want = of (from, "snap", s) != "none" ? "snap.epoch_read" : "snap.built";
	    (void) go (th, { "snap.epoch_read", "snap.built" });
	    if (!expect (th, want, "other snapshot step 2 order", why))
	      {
		return false;
	      }
	    (void) go (th);
	    return expect (th, scheduler::IDLE, "other snapshot finished", why);
	  }
	if (action == "SLockHint")
	  {
	    (void) start (th, [this, &th, is_rr] { statement (th, is_rr); }, { "auth.lockhint" }, LOCK_STEP);
	    return expect (th, "auth.lockhint", "lockhint executed", why);
	  }
	if (action == "SAuCheck")
	  {
	    const bool was_pending = of (from, "checkPending", s) == "TRUE";
	    if (was_pending)
	      {
		(void) go (th, { "au.check_kept", "snap.epoch_read", "snap.built", "au.computed" });
		if (!expect (th, "au.check_kept", "check_kept ran", why))
		  {
		    return false;
		  }
		th.ran_check_kept = true;
	      }
	    if (pc == "end")
	      {
		(void) go (th);
		if (!expect (th, scheduler::IDLE, "cached statement finished", why))
		  {
		    return false;
		  }
		const bool want_ok = of (to, "auc", s) == "grant";
		if (want_ok && th.error != NO_ERROR)
		  {
		    why = "expected grant cache hit, got error " + std::to_string (th.error.load ());
		    return false;
		  }
		if (!want_ok && th.error == NO_ERROR)
		  {
		    why = "expected revoked cache hit, got NO_ERROR";
		    return false;
		  }
	      }
	    return true;
	  }
	if (action == "SAuSnap1")
	  {
	    const bool build_first = of (to, "snap", s) != of (from, "snap", s);
	    const std::string want = build_first ? "snap.built" : "snap.epoch_read";
	    (void) go (th, { "snap.epoch_read", "snap.built", "au.computed" });
	    return expect (th, want, "au snapshot step 1 order", why);
	  }
	if (action == "SAuSnap2")
	  {
	    const std::string want = of (from, "snap", s) != "none" ? "snap.epoch_read" : "snap.built";
	    (void) go (th, { "snap.epoch_read", "snap.built", "au.computed" });
	    return expect (th, want, "au snapshot step 2 order", why);
	  }
	if (action == "SAuCompute")
	  {
	    (void) go (th, { "au.computed" });
	    if (!expect (th, "au.computed", "au_compute_privilege ran", why))
	      {
		return false;
	      }
	    th.ran_au_compute = true;
	    (void) go (th);
	    if (!expect (th, scheduler::IDLE, "statement after au_compute finished", why))
	      {
		return false;
	      }
	    const bool want_ok = of (to, "auc", s) == "grant";
	    if (want_ok && th.error != NO_ERROR)
	      {
		why = "expected grant after compute, got error " + std::to_string (th.error.load ());
		return false;
	      }
	    if (!want_ok && th.error == NO_ERROR)
	      {
		why = "expected revoked after compute, got NO_ERROR";
		return false;
	      }
	    return true;
	  }
	if (action == "SCommit")
	  {
	    return expect (th, scheduler::IDLE, "commit at idle", why)
		   && run (th, [&th] { th.error = db_commit_transaction (); });
	  }
	if (action == "SAbort")
	  {
	    if (th.site != scheduler::IDLE)
	      {
		(void) logtb_set_tran_index_interrupt (NULL, th.tran, true);
		(void) go (th);
		if (!expect (th, scheduler::IDLE, "interrupted statement finished", why))
		  {
		    return false;
		  }
	      }
	    const bool done = run (th, [&th] { th.error = db_abort_transaction (); });
	    (void) logtb_set_tran_index_interrupt (NULL, th.tran, false);
	    return done || expect (th, scheduler::IDLE, "abort finished", why);
	  }

	why = " no driver step for action " + action;
	return false;
      }

      INT64 read_global_epoch ()
      {
	// m_r has no open snapshot between statements, so logtb_get_auth_epoch_of_view returns live logtb_Auth_epoch
	bool own_change = false;
	const int save = g_boot_thread->tran_index;
	g_boot_thread->tran_index = m_r.tran;
	LOG_TDES *tdes = LOG_FIND_TDES (m_r.tran);
	const bool saved_valid = tdes != NULL && tdes->mvccinfo.snapshot.valid;
	if (tdes != NULL)
	  {
	    tdes->mvccinfo.snapshot.valid = false;
	  }
	const INT64 ep = logtb_get_auth_epoch_of_view (g_boot_thread, &own_change);
	if (tdes != NULL)
	  {
	    tdes->mvccinfo.snapshot.valid = saved_valid;
	  }
	g_boot_thread->tran_index = save;
	return ep;
      }

      void read_session_state (session_thread &th)
      {
	MOP t = ws_mop (&m_t_oid, sm_Root_class_mop);
	SM_CLASS *sm = t != NULL && t->object != NULL ? (SM_CLASS *) t->object : NULL;
	AU_CLASS_CACHE *c = sm != NULL ? (AU_CLASS_CACHE *) sm->auth_cache : NULL;
	unsigned int bits = (c != NULL && Au_cache.cache_index >= 0 && Au_cache.cache_index < Au_cache.cache_depth)
			    ? c->data[Au_cache.cache_index] : AU_CACHE_INVALID;
	th.auc = bits == AU_CACHE_INVALID ? "none" : (bits & AU_SELECT) != 0 ? "grant" : "revoked";
	th.kept_epoch = Au_cache.get_kept_epoch ();
	th.check_pending = Au_cache.is_check_pending ();
	th.tran_epoch = tm_Tran_auth_epoch;
      }

      bool compare (const std::map<std::string, std::string> &model, std::string &why)
      {
	const std::string code_global_ep = epoch_label (read_global_epoch ());
	if (model.at ("authEpoch") != code_global_ep)
	  {
	    why = " authEpoch is " + code_global_ep + " in the code, " + model.at ("authEpoch") + " in the model";
	    return false;
	  }
	for (auto &kv : m_s)
	  {
	    const int s = kv.first;
	    session_thread &th = kv.second;
	    if (!on_thread (th, [this, &th] { read_session_state (th); }))
	      {
		why = " " + th.name + " did not read session state";
		return false;
	      }
	    const std::string m_auc = of (model, "auc", s);
	    const std::string m_pc = of (model, "pc", s);
	    if (m_auc != th.auc && m_pc != "ausnap2" && m_pc != "aucomp")
	      {
		why = " auc of " + th.name + " is " + th.auc + " in the code, " + m_auc + " in the model";
		return false;
	      }
	    const std::string code_kept = epoch_label (th.kept_epoch);
	    const std::string m_kept = of (model, "keptEpoch", s);
	    if (m_kept != code_kept)
	      {
		why = " keptEpoch of " + th.name + " is " + code_kept + " in the code, " + m_kept + " in the model";
		return false;
	      }
	    const std::string code_pend = th.check_pending ? "TRUE" : "FALSE";
	    const std::string m_pend = of (model, "checkPending", s);
	    if (m_pend != code_pend)
	      {
		why = " checkPending of " + th.name + " is " + code_pend + " in the code, " + m_pend + " in the model";
		return false;
	      }
	    const std::string code_slock = lock_of (th, m_t_oid, *oid_Root_class_oid) != NULL_LOCK ? "TRUE" : "FALSE";
	    const std::string m_slock = of (model, "sLock", s);
	    if (m_slock != code_slock && th.site != scheduler::IDLE)
	      {
		why = " sLock of " + th.name + " is " + code_slock + " in the code, " + m_slock + " in the model";
		return false;
	      }
	    const std::string code_tep = epoch_label (th.tran_epoch);
	    const std::string m_tep = of (model, "tranEpoch", s);
	    if (m_tep != code_tep && (of (model, "pc", s) == "aucheck" || of (model, "pc", s) == "idle"))
	      {
		why = " tranEpoch of " + th.name + " is " + code_tep + " in the code, " + m_tep + " in the model";
		return false;
	      }
	    // read snapshot_auth_epoch from tdes directly
	    const int save = g_boot_thread->tran_index;
	    g_boot_thread->tran_index = th.tran;
	    LOG_TDES *tdes = LOG_FIND_TDES (th.tran);
	    const bool sv = tdes != NULL && tdes->mvccinfo.snapshot.valid;
	    const INT64 sep = sv ? tdes->snapshot_auth_epoch : 0;
	    g_boot_thread->tran_index = save;
	    const std::string m_sep = of (model, "snapEpoch", s);
	    if (m_sep != epoch_label (sep) && sv && of (model, "pc", s) != "end")
	      {
		why = " snapEpoch of " + th.name + " is " + epoch_label (sep) + " in the code, " + m_sep
		      + " in the model";
		return false;
	      }
	  }
	return true;
      }

      const model_path::path *m_path;
      const int m_ns;
      OID m_t_oid = OID_INITIALIZER;
      INT64 m_base_epoch = 0;
      session_thread m_r;
      std::map<int, session_thread> m_s;
  };
}

TEST (RevokeRecompilePath, Follow)
{
  const char *record_name = getenv ("A6_RECORD_SCENARIO");
  const char *trace_out = getenv ("A6_TRACE_OUT");
  if (record_name != nullptr && trace_out != nullptr)
    {
      ASSERT_NO_FATAL_FAILURE (boot ());
      scheduler::instance ().install ({ "revoke.", "snap.", "auth.", "au." });
      trace_logger logger (trace_out);
      std::string why;
      bool ok = false;
      {
	revoke_recompile_driver d (nullptr, 1);
	ok = d.ready (why) && d.record_scenario (record_name, logger, why);
      }
      (void) xboot_shutdown_server (g_boot_thread, ER_THREAD_FINAL);
      ASSERT_TRUE (ok) << record_name << ": " << why;
      return;
    }

  model_path::path p = model_path::load (g_path_file);
  ASSERT_FALSE (p.steps.empty ()) << g_path_file;
  ASSERT_NO_FATAL_FAILURE (boot ());
  scheduler::instance ().install ({ "revoke.", "snap.", "auth.", "au." });

  std::string why;
  std::size_t followed = 0;
  bool ready;
  {
    revoke_recompile_driver d (&p, std::stoi (p.constant ("NS")));
    ready = d.ready (why);
    if (ready)
      {
	followed = d.follow (why);
      }
  }
  (void) xboot_shutdown_server (g_boot_thread, ER_THREAD_FINAL);
  ASSERT_TRUE (ready) << p.cfg << ":" << why;

  if (p.is_mutant () || p.expect.compare (0, 6, "reject") == 0)
    {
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
  if (argc != 2 && (getenv ("A6_RECORD_SCENARIO") == nullptr || getenv ("A6_TRACE_OUT") == nullptr))
    {
      std::cerr << "usage: test_revoke_recompile_paths <path file>" << std::endl;
      return 2;
    }
  g_path_file = argc == 2 ? argv[1] : "";
  return RUN_ALL_TESTS ();
}
