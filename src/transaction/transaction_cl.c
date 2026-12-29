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
 * transaction_cl.c -
 */

#ident "$Id$"

#include "config.h"

#if !defined(WINDOWS)
#include <unistd.h>
#else /* !WINDOWS */
#include <process.h>
#endif /* !WINDOWS */
#include <stdio.h>
#if !defined(WINDOWS)
#include <sys/param.h>
#endif
#if defined(SOLARIS)
/* for MAXHOSTNAMELEN */
#include <netdb.h>
#endif

#include "dbi.h"
#include "misc_string.h"
#include "transaction_cl.h"
#include "memory_alloc.h"
#include "locator_cl.h"
#include "work_space.h"
#include "server_interface.h"
#include "log_comm.h"
#include "log_lsa.hpp"
#include "db_query.h"
#include "boot_cl.h"
#include "virtual_object.h"
#include "schema_manager.h"
#include "trigger_manager.h"
#include "system_parameter.h"
#include "db.h"			/* for db_Connect_status */
#include "porting.h"
#include "network_interface_cl.h"

#if defined(WINDOWS)
#include "wintcp.h"
#else /* WINDOWS */
#include "tcp.h"
#endif /* WINDOWS */

// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

#if defined (SERVER_MODE)
/* the error-stack floor of the innermost method dispatch (client_session_context.cpp): the client half's
 * clear-all keeps the frames of the server executor that raised the callback */
extern int csc_er_stack_floor (void);
#else
#define csc_er_stack_floor() 0
#endif

#if defined (SERVER_MODE)
/* the session's tm_context (transaction_cl.h) */
#define tm_Tran_latest_query_status (csc_tm ()->tran_latest_query_status)
#define tm_Query_timeout_info (csc_tm ()->query_timeout_info)
#define tm_libcas_depth (csc_tm ()->libcas_depth)
#define user_savepoint_list (csc_tm ()->user_savepoint_list)
#define tm_Tran_has_schema_change (csc_tm ()->tran_has_schema_change)
#define tm_Tran_schema_undo_epoch (csc_tm ()->tran_schema_undo_epoch)
#define tm_Tran_client_abort_count (csc_tm ()->tran_client_abort_count)
#define tm_Tran_client_abort_server_down (csc_tm ()->tran_client_abort_server_down)
#define tm_Tran_rollback_required_by (csc_tm ()->tran_rollback_required_by)
#define tm_Tran_rollback_required_savepoints (csc_tm ()->tran_rollback_required_savepoints)
#define tm_Tran_2pc_prepared (csc_tm ()->tran_2pc_prepared)
#define tm_Tran_commit_triggers_savepoints (csc_tm ()->tran_commit_triggers_savepoints)
#else /* SERVER_MODE */
CUB_THREAD_LOCAL int tm_Tran_index = NULL_TRAN_INDEX;
CUB_THREAD_LOCAL TRAN_ISOLATION tm_Tran_isolation = TRAN_UNKNOWN_ISOLATION;
CUB_THREAD_LOCAL bool tm_Tran_async_ws = false;
CUB_THREAD_LOCAL int tm_Tran_wait_msecs = TRAN_LOCK_INFINITE_WAIT;
CUB_THREAD_LOCAL bool tm_Tran_check_interrupt = true;
CUB_THREAD_LOCAL int tm_Tran_ID = -1;
CUB_THREAD_LOCAL int tm_Tran_invalidate_snapshot = 1;
CUB_THREAD_LOCAL LOCK tm_Tran_rep_read_lock = NULL_LOCK;	/* the repeatable read lock the server granted */
/* the authorization epoch that the server last reported for this transaction's view; 0 while it has reported none */
CUB_THREAD_LOCAL INT64 tm_Tran_auth_epoch = 0;
/* whether this transaction changed an authorization catalog, as the server reported */
CUB_THREAD_LOCAL bool tm_Tran_auth_own_change = false;

/* read fetch version for current command of transaction
 * must be set before each transaction command.
 */
CUB_THREAD_LOCAL LC_FETCH_VERSION_TYPE tm_Tran_read_fetch_instance_version = LC_FETCH_MVCC_VERSION;
static CUB_THREAD_LOCAL int tm_Tran_latest_query_status;
static CUB_THREAD_LOCAL bool tm_Tran_has_schema_change = false;
/* how many times the client learned that the server had aborted its transaction (tran_abort_only_client ()) */
static CUB_THREAD_LOCAL unsigned int tm_Tran_client_abort_count = 0;
/* whether the last of them was because the server went down */
static CUB_THREAD_LOCAL bool tm_Tran_client_abort_server_down = false;
static CUB_THREAD_LOCAL int tm_Tran_schema_undo_epoch = 0;
/* a statement failed after its changes were made, and they were not undone: the transaction must not commit.
 * The error it failed with, or NO_ERROR. */
static CUB_THREAD_LOCAL int tm_Tran_rollback_required_by = NO_ERROR;
/* the transaction is prepared for 2PC (a successful prepare, or a 2PC attach): it takes no change until its commit
 * or rollback (ER_LOG_2PC_PREPARED_ONLY_END) */
static CUB_THREAD_LOCAL bool tm_Tran_2pc_prepared = false;
/* the number of user savepoints when tm_Tran_rollback_required_by was set; a rollback to one of them undoes the
 * statement. See tran_abort_upto_user_savepoint (). */
static CUB_THREAD_LOCAL int tm_Tran_rollback_required_savepoints = 0;
/* the number of user savepoints when a 2PC prepare ran the BEFORE COMMIT triggers; it holds while
 * tr_commit_triggers_have_run (). A rollback to one of them undoes what the triggers did. */
static CUB_THREAD_LOCAL int tm_Tran_commit_triggers_savepoints = 0;
#endif /* !SERVER_MODE */

static int tran_set_failed_stmt_error (void);
static int tran_count_user_savepoints (void);

/* Timeout(milli seconds) for queries.
 *
 * JDBC can send a bundle of queries to a CAS by setting CCI_EXEC_QUERY_ALL flag.
 * In this case, we will apply this timeout to all of queries.
 * So, every queries should be executed within this timeout.
 *
 * 0 means "unlimited", and negative value means "do not calculate timeout".
 *
 * tm_libcas_depth indicates the depth of callback_xxx functions called by method_callback (SP)
 */
// TODO: FIX-ME: fix me for call method 
// When the method is called, the task must be executed by the same existing thread.
#if !defined (SERVER_MODE)
static CUB_THREAD_LOCAL QUERY_TIMEOUT_INFO tm_Query_timeout_info = { 0, 0 };
#endif

#if !defined (SERVER_MODE)
static CUB_THREAD_LOCAL int tm_libcas_depth = 0;
#endif

#if !defined (NDEBUG)
/* the client is handling a callback the server sent with no reply */
#if defined (SERVER_MODE)
static thread_local bool tm_in_no_reply_callback = false;
#else
static CUB_THREAD_LOCAL bool tm_in_no_reply_callback = false;
#endif
#endif

/* this is a local list of user-defined savepoints.  It may be updated upon
 * the following calls:
 *    tran_savepoint()		-> tm_add_savepoint()
 *    tran_commit()		-> tran_free_savepoint_list()
 *    tran_abort()		-> tran_free_savepoint_list()
 *    tran_abort_upto_savepoint() -> tm_free_list_upto_savepoint()
 */
#if !defined (SERVER_MODE)
static CUB_THREAD_LOCAL DB_NAMELIST *user_savepoint_list = NULL;
#endif

static int tran_add_savepoint (const char *savept_name);
static bool tran_free_list_upto_savepoint (const char *savept_name);
static void tran_count_schema_undo (void);
static int tran_set_unilaterally_aborted_error (void);

/*
 * tran_cache_tran_settings - Cache transaction settings
 *
 * return:
 *
 *   tran_index(in): Transaction index assigned to client
 *   lock_timeout(in): Transaction lock wait assigned to client transaction
 *   tran_isolation(in): Transaction isolation assigned to client transactions
 *
 * Note: Transaction settings are cached for future retieval.
 *       If tm_Tran_index is NULL then we can safely assume that the
 *       database connect flag can be turned off. i.e., db_Connect_status=0
 */
void
tran_cache_tran_settings (int tran_index, int lock_timeout, TRAN_ISOLATION tran_isolation)
{
  tm_Tran_index = tran_index;
  tm_Tran_wait_msecs = lock_timeout;
  tm_Tran_isolation = tran_isolation;
  /* a new connection, or none: no transaction is left */
  tm_Tran_rollback_required_by = NO_ERROR;
  tm_Tran_rep_read_lock = NULL_LOCK;

  /* This is a dirty, but quick, method by which we can flag that the database connection has been terminated. This
   * flag is used by the C API calls to determine if a database connection exists. */
  if (tm_Tran_index == NULL_TRAN_INDEX)
    {
      db_Connect_status = DB_CONNECTION_STATUS_NOT_CONNECTED;
    }
}

/*
 * tran_get_tran_settings - Get transaction settings
 *
 * return: nothing
 *
 *   lock_wait(in/out): Transaction lock wait assigned to client transaction
 *   tran_isolation(in/out): Transaction isolation assigned to client
 *                     transactions
 *   async_ws(in/out): async_workspace assigned to client transactions
 *
 * Note: Retrieve transaction settings.
 */
void
tran_get_tran_settings (int *lock_wait_in_msecs, TRAN_ISOLATION * tran_isolation, bool * async_ws)
{
  *lock_wait_in_msecs = TM_TRAN_WAIT_MSECS ();
  /* lock timeout in milliseconds */ ;
  *tran_isolation = TM_TRAN_ISOLATION ();
  *async_ws = TM_TRAN_ASYNC_WS ();
}

/*
 * tran_reset_wait_times - Reset future waiting times for client transactions
 *
 * return: The old wait_msecs.
 *
 *   wait_in_msecs(in): Wait for at least this number of milliseconds to acquire a lock
 *               before the transaction is timed out.
 *               A negative value (e.g., -1) means wait forever until a lock
 *               is granted or transaction is selected as a victim of a
 *               deadlock.
 *               A value of zero means do not wait at all, timeout immediately
 *
 * NOTE: Reset the default waiting time for the client transactions.
 */
int
tran_reset_wait_times (int wait_in_msecs)
{
  tm_Tran_wait_msecs = wait_in_msecs;

  return log_reset_wait_msecs (tm_Tran_wait_msecs);
}

/*
 * tran_reset_isolation - Reset isolation level of client session (transaction
 *                     index)
 *
 * return:  NO_ERROR if all OK, ER_ status otherwise
 *
 *   isolation(in): New Isolation level. One of the following:
 *                         TRAN_SERIALIZABLE
 *                         TRAN_REPEATABLE_READ
 *                         TRAN_READ_COMMITTED
 *   async_ws(in): New async_workspace
 *
 * NOTE: Reset the default isolation level for the current transaction
 *              index (client). It is recommended that the isolation level of
 *              a client session get reseted at the beginning of a transaction
 *              (i.e., just after client restart, abort or commit). If this is
 *              not done some of the current acquired locks of the transaction
 *              may be released according to the new isolation level.
 */
int
tran_reset_isolation (TRAN_ISOLATION isolation, bool async_ws)
{
  int error_code = NO_ERROR;

  if (!IS_VALID_ISOLATION_LEVEL (isolation))
    {
      er_set (ER_SYNTAX_ERROR_SEVERITY, ARG_FILE_LINE, ER_MVCC_LOG_INVALID_ISOLATION_LEVEL, 0);
      return ER_MVCC_LOG_INVALID_ISOLATION_LEVEL;
    }

  if (tm_Tran_isolation != isolation)
    {
      error_code = log_reset_isolation (isolation);
      if (error_code == NO_ERROR)
	{
	  tm_Tran_isolation = isolation;
	}
    }

  if (error_code == NO_ERROR)
    {
      tm_Tran_async_ws = async_ws;
    }

  return error_code;
}

/* only loaddb changes this setting */
#if defined(SA_MODE)
bool tm_Use_OID_preflush = true;
#endif

int
tran_flush_to_commit (void)
{
  int err;

  if (!ws_need_flush ())
    {
      return NO_ERROR;
    }

#if defined(SA_MODE)
  if (tm_Use_OID_preflush)
#endif
    {
      (void) locator_assign_all_permanent_oids ();
    }

  /* Flush all dirty objects */
  /* Flush virtual objects first so that locator_all_flush doesn't see any */
  err = locator_all_flush ();

  return err;
}

/*
 * tran_commit - COMMIT THE CURRENT TRANSACTION
 *
 * return:
 *
 *   retain_lock(in): false = release locks (default)
 *                    true  = retain locks
 *
 * NOTE: commit the current transaction. All objects that have been
 *              updated by the transaction and are still dirty in the
 *              workspace are flushed to the page buffer pool (server). Then,
 *              the commit statement is forwarded to the transaction manager
 *              in the server. The transaction manager in the server will do a
 *              few things and the notify the recovery manager of the commit.
 *              The recovery manager commits the transaction and may notify of
 *              some loose end actions that need to be executed in the client
 *              as part of the commit (after commit actions). As a result of
 *              the commit all changes made by the transaction are made
 *              permanent and all acquired locks are released. Any locks
 *              cached in the workspace are cleared.
 */
int
tran_commit (bool retain_lock)
{
  TRAN_STATE state;
  int error_code = NO_ERROR;
  bool query_end_notify_server;

  /* before any client state is touched: a stream is one statement still running, and nothing commits inside it */
  if (stream_from_is_open ())
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_STREAM_INVALID_USE, 1,
	      "a stream session is open on this connection; end or abort it first");
      return ER_STREAM_INVALID_USE;
    }

  if (tm_Tran_rollback_required_by != NO_ERROR)
    {
      int cause = tm_Tran_rollback_required_by;

      /* see tran_stmt_fail_resolve (); the abort clears the cause */
      (void) tran_abort ();
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_TM_FAILED_STMT_NOT_UNDONE, 1, cause);
      return ER_TM_FAILED_STMT_NOT_UNDONE;
    }

  /* check deferred trigger activities, these may prevent the transaction from being committed. */
  error_code = tr_check_commit_triggers (TR_TIME_BEFORE);
  if (error_code != NO_ERROR)
    {
      return error_code;
    }

  /* tell the schema manager to flush any transaction caches */
  sm_transaction_boundary ();

  if (tm_Tran_2pc_prepared)
    {
      /* nothing is flushed into a prepared transaction: what is dirty was left by a statement refused after the
       * prepare (e.g. a DROP whose check marked the class), and the flush would refuse the commit too */
#if defined(SA_MODE)
      ws_clear ();
#else /* SA_MODE */
      ws_abort_mops (false);
      ws_filter_dirty ();
#endif /* SA_MODE */
    }
  else
    {
      error_code = tran_flush_to_commit ();
      if (error_code != NO_ERROR)
	{
	  return error_code;
	}
    }

  if (tran_was_latest_query_aborted ())
    {
      return tran_abort ();
    }

  if (tran_was_latest_query_ended () || tran_is_in_libcas ())
    {
      /* Query ended with latest executed query. No need to notify server. */
      query_end_notify_server = false;
    }
  else
    {
      query_end_notify_server = true;
      assert (!tran_was_latest_query_committed ());
    }

  /* Clear all the queries */
  db_clear_client_query_result (query_end_notify_server, false);

  /* if the commit fails or not, we should clear the clients savepoint list */
  tran_free_savepoint_list ();

  if (!tran_was_latest_query_committed ())
    {
      /* Forward the commit the transaction manager in the server */
      state = tran_server_commit (retain_lock);

      switch (state)
	{
	case TRAN_UNACTIVE_COMMITTED:
	case TRAN_UNACTIVE_COMMITTED_INFORMING_PARTICIPANTS:
	  /* Successful commit */
	  error_code = NO_ERROR;
	  break;

	case TRAN_UNACTIVE_ABORTED:
	case TRAN_UNACTIVE_ABORTED_INFORMING_PARTICIPANTS:
	case TRAN_UNACTIVE_UNILATERALLY_ABORTED:
	  /* The commit failed */
	  ASSERT_ERROR_AND_SET (error_code);

	  /* The workspace has what the server rolled back. A class would count as current again once another change of it
	   * reaches the same cache coherency number. */
#if defined(SA_MODE)
	  ws_clear ();
#else /* SA_MODE */
	  ws_abort_mops (false);
	  ws_filter_dirty ();
#endif /* SA_MODE */
#if defined(CUBRID_DEBUG)
	  er_log_debug (ARG_FILE_LINE, "tran_commit: Unable to commit. Transaction was aborted\n");
#endif /* CUBRID_DEBUG */
	  break;

	case TRAN_UNACTIVE_UNKNOWN:
	  if (!BOOT_IS_CLIENT_RESTARTED ())
	    {
	      ASSERT_ERROR_AND_SET (error_code);
	      break;
	    }
	  [[fallthrough]];
	case TRAN_RECOVERY:
	case TRAN_ACTIVE:
	case TRAN_UNACTIVE_COMMITTED_WITH_POSTPONE:
	case TRAN_UNACTIVE_TOPOPE_COMMITTED_WITH_POSTPONE:
	case TRAN_UNACTIVE_2PC_PREPARE:
	case TRAN_UNACTIVE_2PC_COLLECTING_PARTICIPANT_VOTES:
	case TRAN_UNACTIVE_2PC_ABORT_DECISION:
	case TRAN_UNACTIVE_2PC_COMMIT_DECISION:
	default:
	  ASSERT_ERROR_AND_SET (error_code);
#if defined(CUBRID_DEBUG)
	  er_log_debug (ARG_FILE_LINE, "tran_commit: Unknown commit state = %s at client\n", log_state_string (state));
#endif /* CUBRID_DEBUG */
	  break;
	}
    }
  else if (tran_is_reset_required () && log_does_allow_replication ())
    {
      /*
       * fail-back action
       * make the client to reconnect to the active server
       */
      db_Connect_status = DB_CONNECTION_STATUS_RESET;
      er_log_debug (ARG_FILE_LINE, "tran_commit: DB_CONNECTION_STATUS_RESET\n");
    }

  if (error_code == NO_ERROR)
    {
      /* a retained SCH_M_LOCK lets the next transaction change the class without taking the lock again */
      if (!retain_lock)
	{
	  tm_Tran_has_schema_change = false;
	}
    }
  else
    {
      /* the server may have rolled the transaction back instead */
      tran_count_schema_undo ();
    }

  /* the transaction is over on the server, and every download handle with it */
  stream_from_reset ();

  /* Increment snapshot version in work space */
  ws_increment_mvcc_snapshot_version ();

  /* before the triggers after the commit, which run in the next transaction */
  tm_Tran_auth_epoch = 0;
  tm_Tran_auth_own_change = false;

  /* clear workspace information and any open query cursors; the authorization caches stay for the next transaction
   * only after the server committed (a server that answered with a rollback discards them as an abort does) */
  if (error_code == NO_ERROR || BOOT_IS_CLIENT_RESTARTED ())
    {
      ws_clear_all_hints (retain_lock, error_code == NO_ERROR);
      er_stack_clear_above (csc_er_stack_floor ());
    }

  /* a commit that retains its locks keeps the repeatable read lock on the server */
  if (!retain_lock || error_code != NO_ERROR)
    {
      tm_Tran_rep_read_lock = NULL_LOCK;
    }

  /* allow triggers AFTER the commit */
  if (error_code == NO_ERROR)
    {
      error_code = tr_check_commit_triggers (TR_TIME_AFTER);
    }

  tm_Tran_2pc_prepared = false;

  tran_reset_latest_query_status ();

  // FIXME: If SP supports TCL, the libcas depth should not be reset. 
  // A nested SP can perform commit/rollback
  // tran_reset_libcas_function ();

  return error_code;
}

/*
 * tran_abort - ABORT THE CURRENT TRANSACTION
 *
 * return: NO_ERROR if all OK, ER status otherwise
 *
 * NOTE:Abort the current transaction. All objects updated by the
 *              current transaction that are still dirty are removed from the
 *              workspace and then the abort is forwarded to the transaction
 *              manager in the server. In the server all updates made to the
 *              database and the page buffer pool are rolled back, and the
 *              transaction is declared as aborted. The server may notify the
 *              the transaction manager in the client of any loose end undoes
 *              that need to be executed in the client as part of the abort.
 *              As a result of the abort all changes made by the transaction
 *              are rolled back and acquired locks are released. Any locks
 *              cached in the workspace are cleared.
 */
int
tran_abort (void)
{
  TRAN_STATE state;
  int error_code = NO_ERROR;
  bool query_end_notify_server;

  /* a rollback, requested here or already done by the server, ends any open stream with it */
  stream_from_reset ();

  tran_count_schema_undo ();

  /*
   * inform the trigger manager of the event, triggers can't prevent a
   * rollback, might not want to do this if we're being unilaterally
   * aborted ?
   */
  tr_check_rollback_triggers (TR_TIME_BEFORE);

  /* tell the schema manager to flush any transaction caches */
  sm_transaction_boundary ();

#if defined(SA_MODE)
  ws_clear ();
#else /* SA_MODE */
  /* Remove any dirty objects and remove any hints */
  ws_abort_mops (false);
  ws_filter_dirty ();
#endif /* SA_MODE */

  /* free the local list of savepoint names */
  tran_free_savepoint_list ();
  tm_Tran_rollback_required_by = NO_ERROR;
  tm_Tran_2pc_prepared = false;
  /* a statement failed before, e.g. by a BEFORE ROLLBACK trigger, has gone with the transaction */
  er_stmt_fail_note_tran_end ();

  /* Clear any query cursor. The server can have committed the latest query and the client failed on its result, e.g.
   * without memory for the list id: the abort finds an empty transaction then. */
  if (tran_was_latest_query_ended ())
    {
      /* Query ended with latest executed query. No need to notify server. */
      query_end_notify_server = false;
    }
  else
    {
      query_end_notify_server = true;
      assert (!tran_was_latest_query_aborted ());
    }
  db_clear_client_query_result (query_end_notify_server, true);

  if (!tran_was_latest_query_aborted ())
    {
      /* Forward the abort the transaction manager in the server */
      state = tran_server_abort ();

      switch (state)
	{
	case TRAN_UNACTIVE_ABORTED:
	case TRAN_UNACTIVE_ABORTED_INFORMING_PARTICIPANTS:
	  /* Successful abort */
	  break;

	case TRAN_UNACTIVE_UNKNOWN:
	  if (!BOOT_IS_CLIENT_RESTARTED ())
	    {
	      ASSERT_ERROR_AND_SET (error_code);
	      break;
	    }
	  [[fallthrough]];
	case TRAN_RECOVERY:
	case TRAN_ACTIVE:
	case TRAN_UNACTIVE_COMMITTED:
	case TRAN_UNACTIVE_COMMITTED_WITH_POSTPONE:
	case TRAN_UNACTIVE_UNILATERALLY_ABORTED:
	case TRAN_UNACTIVE_TOPOPE_COMMITTED_WITH_POSTPONE:
	case TRAN_UNACTIVE_2PC_PREPARE:
	case TRAN_UNACTIVE_2PC_COLLECTING_PARTICIPANT_VOTES:
	case TRAN_UNACTIVE_2PC_ABORT_DECISION:
	case TRAN_UNACTIVE_2PC_COMMIT_DECISION:
	case TRAN_UNACTIVE_COMMITTED_INFORMING_PARTICIPANTS:
	default:
	  ASSERT_ERROR_AND_SET (error_code);
#if defined(CUBRID_DEBUG)
	  er_log_debug (ARG_FILE_LINE, "tran_abort: Unknown abort state = %s\n", log_state_string (state));
#endif /* CUBRID_DEBUG */
	  break;
	}
    }

  /* Increment snapshot version in work space */
  ws_increment_mvcc_snapshot_version ();

  er_stack_clear_above (csc_er_stack_floor ());

  if (error_code == NO_ERROR)
    {
      tm_Tran_has_schema_change = false;
    }

  /* can these do anything useful ? */
  tr_check_rollback_triggers (TR_TIME_AFTER);

  tm_Tran_rep_read_lock = NULL_LOCK;
  tm_Tran_auth_epoch = 0;
  tm_Tran_auth_own_change = false;

  tran_reset_latest_query_status ();

  // FIXME: If SP supports TCL, the libcas depth should not be reset. 
  // A nested SP can perform commit/rollback
  // tran_reset_libcas_function ();

  return error_code;
}

/*
 * tran_set_unilaterally_aborted_error - Set ER_LK_UNILATERALLY_ABORTED for the current transaction
 *
 * return: ER_LK_UNILATERALLY_ABORTED
 */
static int
tran_set_unilaterally_aborted_error (void)
{
  char user_name[L_cuserid + 1];
  char host[CUB_MAXHOSTNAMELEN];
  int pid;

  /* Get the user name, host, and process identifier */
  if (getuserid (user_name, L_cuserid) == NULL)
    {
      strcpy (user_name, "(unknown)");
    }
  if (GETHOSTNAME (host, CUB_MAXHOSTNAMELEN) != 0)
    {
      /* unknown error */
      strcpy (host, "(unknown)");
    }
  pid = getpid ();

  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LK_UNILATERALLY_ABORTED, 4, tm_Tran_index, user_name, host, pid);

  return ER_LK_UNILATERALLY_ABORTED;
}

/*
 * tran_unilaterally_abort - Unilaterally abort the current transaction
 *
 * return: NO_ERROR if all OK, ER status otherwise
 *
 * NOTE:The current transaction is unilaterally aborted by a client
 *              module of the system.
 *              Execute tran_abort & set an error message
 */
int
tran_unilaterally_abort (void)
{
  int error_code = NO_ERROR;

  tran_set_unilaterally_aborted_error ();

  error_code = tran_abort ();

  /* does it make sense to have these ? */
  tr_check_abort_triggers ();

  return error_code;
}

/*
 * tran_abort_only_client - Abort the current transaction only at the client
 *                       level. (the server aborted the transaction)
 *
 * return: NO_ERROR if all OK, ER status otherwise
 *
 *   is_server_down(in):Was the transaction aborted because of the server crash?
 *
 * NOTE: The current transaction is aborted only at the client level,
 *              since the transaction has already been aborted at the server.
 *              All dirty objects in the workspace are removed and cached
 *              locks are cleared.
 *       This function is called when the transaction component (e.g.,
 *              transaction object locator) finds that the transaction was
 *              unilaterally aborted.
 */
int
tran_abort_only_client (bool is_server_down)
{
  tm_Tran_client_abort_count++;
  tm_Tran_client_abort_server_down = is_server_down;
  tran_count_schema_undo ();
  tm_Tran_has_schema_change = false;

  if (!BOOT_IS_CLIENT_RESTARTED ())
    {
      if (is_server_down)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_TM_SERVER_DOWN_UNILATERALLY_ABORTED, 0);
	  return ER_TM_SERVER_DOWN_UNILATERALLY_ABORTED;
	}

      return NO_ERROR;
    }

  /* Remove any dirty objects and close all open query cursors. */
  ws_abort_mops (true);
  ws_filter_dirty ();
  db_clear_client_query_result (false, true);

  /* the server already aborted the transaction, and any open stream with it */
  stream_from_reset ();
  tm_Tran_rollback_required_by = NO_ERROR;
  er_stmt_fail_note_tran_end ();

  tm_Tran_rep_read_lock = NULL_LOCK;
  tm_Tran_auth_epoch = 0;
  tm_Tran_auth_own_change = false;

  if (is_server_down == false)
    {
      tr_check_abort_triggers ();
      return NO_ERROR;
    }
  else
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_TM_SERVER_DOWN_UNILATERALLY_ABORTED, 0);
      return ER_TM_SERVER_DOWN_UNILATERALLY_ABORTED;
    }

  return NO_ERROR;
}

/*
 * tran_get_client_abort_count - How many times the client has aborted its transaction after the server did
 *
 * return: a count to pass later to tran_check_client_abort_since ()
 */
unsigned int
tran_get_client_abort_count (void)
{
  return tm_Tran_client_abort_count;
}

/*
 * tran_check_client_abort_since - Fail a step that the server aborted the transaction during
 *
 * return: NO_ERROR, or the error of the abort
 *
 *   count(in): tran_get_client_abort_count () before the step
 *
 * NOTE: A step that treats a failure as optional (reading a histogram, for one) clears the error or goes on as if
 *       nothing happened, and so hides that the transaction was aborted: the statement would then go on in the
 *       next transaction. The caller fails such a step with this when the transaction was aborted during it
 *       (CBRD-28653).
 */
int
tran_check_client_abort_since (unsigned int count)
{
  int error;

  if (tm_Tran_client_abort_count == count)
    {
      return NO_ERROR;
    }

  error = er_errid ();
  if (ER_IS_ABORTED_DUE_TO_DEADLOCK (error) || ER_IS_SERVER_DOWN_ERROR (error))
    {
      return error;
    }

  /* the error of the abort was cleared or replaced: set it again, for the cause of the abort */
  if (tm_Tran_client_abort_server_down)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_TM_SERVER_DOWN_UNILATERALLY_ABORTED, 0);
      return ER_TM_SERVER_DOWN_UNILATERALLY_ABORTED;
    }
  return tran_set_unilaterally_aborted_error ();
}

/*
 * tran_has_updated - HAS TRANSACTION UPDATED THE DATABASE ?
 *
 * return:
 *
 * NOTE:Find if the transaction has dirtied the database.
 */
bool
tran_has_updated (void)
{
  return (ws_has_updated () || tran_server_has_updated ());
}

/*
 * tran_is_active_and_has_updated - Find if transaction is active and
 *				    has updated the database ?
 *
 * return:
 *
 * NOTE:Find if the transaction is active and has updated/dirtied the
 *              database.
 */
bool
tran_is_active_and_has_updated (void)
{
  return (ws_has_updated () || tran_server_is_active_and_has_updated ());
}

/*
 * tran_is_2pc_prepared - Is the transaction of the client prepared for 2PC (a successful prepare, or a 2PC attach)?
 *
 * return: true while it is, until its commit or rollback
 */
bool
tran_is_2pc_prepared (void)
{
  return tm_Tran_2pc_prepared;
}

/*
 * tran_set_global_tran_info - Set global transaction information
 *
 * return: NO_ERROR if all OK, ER status otherwise
 *
 *   gtrid(in): global transaction identifier
 *   info(in): pointer to the user information to be set
 *   size(in): size of the user information to be set
 *
 * Note:Set the user information related with the global transaction.
 *              The global transaction identified by the 'gtrid' should exist
 *              and should be the value returned by 'db_2pc_start_transaction'
 *              You can use this function to set the longer format of global
 *              transaction identifier such as XID of XA interface.
 */
int
tran_set_global_tran_info (int gtrid, void *info, int size)
{
  if (tran_server_set_global_tran_info (gtrid, info, size) == NO_ERROR)
    {
      return NO_ERROR;
    }
  else
    {
      assert (er_errid () != NO_ERROR);
      return er_errid ();
    }
}

/*
 * tran_get_global_tran_info - Get global transaction information
 *
 * return: NO_ERROR if all OK, ER status otherwise
 *
 *   gtrid(in): global transaction identifier
 *   buffer(in):pointer to the buffer into which the user information is stored
 *   size(in):  size of the buffer
 *
 * NOTE: Get the user information of the global transaction identified
 *              by the 'gtrid'.
 *              You can use this function to get the longer format of global
 *              transaction identifier such as XID of XA interface. This
 *              function is designed to use if you want to get XID after
 *              calling 'db_2pc_prepared_transactions' to support xa_recover()
 */
int
tran_get_global_tran_info (int gtrid, void *buffer, int size)
{
  int error_code = NO_ERROR;

  if (tran_server_get_global_tran_info (gtrid, buffer, size) != NO_ERROR)
    {
      assert (er_errid () != NO_ERROR);
      error_code = er_errid ();
    }

  return error_code;
}

/*
 * tran_2pc_start -  Start transaction as a part of global transaction
 *
 * return: return global transaction identifier
 *
 * NOTE: Make current transaction as a part of a global transaction by
 *              assigning a global transaction identifier(gtrid).
 *              It is recommended to call this function just after the end of
 *              a transaction(commit or abort) before executing other works.
 *              This function is one way of getting gtrid of the transaction.
 *              The other way is to use 'db_2pc_prepare_to_commit_transaction'
 *              The function 'db_2pc_prepare_transaction' should be used if
 *              this function is called.
 */
int
tran_2pc_start (void)
{
  return tran_server_2pc_start ();
}

/*
 * tran_2pc_prepare - Prepare transaction to commit
 *
 * return: NO_ERROR if all OK, ER_ status otherwise
 *
 * NOTE: Prepare the current transaction for commitment in 2PC. The
 *              transaction should be made as a part of a global transaction
 *              before by 'db_2pc_start_transaction', a pair one of this
 *              function.
 *              The system promises not to unilaterally abort the transaction.
 *              After this function call, the only API functions that should
 *              be executed are 'db_commit_transaction' &
 *              'db_abort_transaction'.
 */
int
tran_2pc_prepare (void)
{
  TRAN_STATE state;
  int error_code = NO_ERROR;

  if (tm_Tran_rollback_required_by != NO_ERROR)
    {
      /* see tran_stmt_fail_resolve (); the transaction manager is left to abort the transaction */
      return tran_set_failed_stmt_error ();
    }

  /* what the commit runs first runs now, while the transaction still runs statements */
  if (!tr_commit_triggers_have_run ())
    {
      tm_Tran_commit_triggers_savepoints = tran_count_user_savepoints ();
    }
  error_code = tr_check_prepare_triggers ();
  if (error_code != NO_ERROR)
    {
      return error_code;
    }

  /* flush all dirty objects */
  error_code = locator_all_flush ();
  if (error_code != NO_ERROR)
    {
#if defined(CUBRID_DEBUG)
      er_log_debug (ARG_FILE_LINE, "tm_2pc_prepare: Unable to prepare. Flush failed\n");
#endif /* CUBRID_DEBUG */
      goto end;
    }

  /* forward the prepare to the transaction manager in the server */
  state = tran_server_2pc_prepare ();
  /* the prepare releases the shared locks, the repeatable read lock among them */
  tm_Tran_rep_read_lock = NULL_LOCK;
  switch (state)
    {
    case TRAN_ACTIVE:
      /* The preparation to commit failed probably due to inproper state; Transaction is still active */
      assert (er_errid () != NO_ERROR);
      error_code = er_errid ();
#if defined(CUBRID_DEBUG)
      er_log_debug (ARG_FILE_LINE, "tm_2pc_prepare: Unable to prepare. Transaction is still active\n");
#endif /* CUBRID_DEBUG */
      break;

    case TRAN_UNACTIVE_2PC_PREPARE:
      /* Successful to prepare (or repeated preparation). */
      error_code = NO_ERROR;
      tr_set_commit_triggers_prepared ();
      tm_Tran_2pc_prepared = true;
      break;

    case TRAN_UNACTIVE_ABORTED:
    case TRAN_UNACTIVE_UNILATERALLY_ABORTED:
      /* The preparation to commit failed; Transaction has been aborted */
      assert (er_errid () != NO_ERROR);
      error_code = er_errid ();
#if defined(CUBRID_DEBUG)
      er_log_debug (ARG_FILE_LINE, "tm_2pc_prepare: Unable to prepare. Transaction was aborted\n");
#endif /* CUBRID_DEBUG */
      break;

    case TRAN_UNACTIVE_COMMITTED:
      /* The transaction was committed. There is not a need for 2PC prepare. This could happend for read only
       * transactions. */
      error_code = NO_ERROR;
      break;

    case TRAN_UNACTIVE_UNKNOWN:
      if (!BOOT_IS_CLIENT_RESTARTED ())
	{
	  assert (er_errid () != NO_ERROR);
	  error_code = er_errid ();
	  break;
	}
      [[fallthrough]];

    case TRAN_RECOVERY:
    case TRAN_UNACTIVE_COMMITTED_WITH_POSTPONE:
    case TRAN_UNACTIVE_TOPOPE_COMMITTED_WITH_POSTPONE:
    case TRAN_UNACTIVE_2PC_COLLECTING_PARTICIPANT_VOTES:
    case TRAN_UNACTIVE_2PC_ABORT_DECISION:
    case TRAN_UNACTIVE_2PC_COMMIT_DECISION:
    case TRAN_UNACTIVE_COMMITTED_INFORMING_PARTICIPANTS:
    case TRAN_UNACTIVE_ABORTED_INFORMING_PARTICIPANTS:
    default:
      assert (er_errid () != NO_ERROR);
      error_code = er_errid ();
#if defined(CUBRID_DEBUG)
      er_log_debug (ARG_FILE_LINE, "tm_2pc_prepare: Unexpected prepare. state = %s\n", log_state_string (state));
#endif /* CUBRID_DEBUG */
      break;
    }				/* switch (state) */

  /* clear workspace information and any open query cursors */
  if (error_code == NO_ERROR || BOOT_IS_CLIENT_RESTARTED ())
    {
      db_clear_client_query_result (true, true);
      ws_clear_all_hints (false, false);
      er_stack_clear_above (csc_er_stack_floor ());
    }

end:
  return error_code;
}

/*
 * tran_2pc_recovery_prepared - Obtain list of prepared transactions
 *
 * return: the number of ids copied into 'gtrids[]'
 *
 *   gtrids(in): array into which global transaction identifiers are copied
 *   size(in): size of 'gtrids[]' array
 *
 * NOTE: For restart recovery of global transactions, this function
 *              returns gtrids of transactions in prepared state, which was
 *              a part of a global transaction.
 *              If the return value is less than the 'size', there's no more
 *              transactions to recover.
 */
int
tran_2pc_recovery_prepared (int gtrids[], int size)
{
  return tran_server_2pc_recovery_prepared (gtrids, size);
}

/*
 * tran_2pc_attach_global_tran - Attach to a loose end 2pc transaction
 *
 * return: NO_ERROR if all OK, ER_ status otherwise
 *
 *   gtrid(in):  Global transaction identifier
 *
 * NOTE: Attaches the user to the transaction that was the local
 *              part of the specified global transaction. The current
 *              transaction is aborted before the attachement takes place. The
 *              current transaction must not be in the middle of a 2PC.
 *              It is recommended to attach a client to a 2PC loose end
 *              transaction just after the client restart or after a commit
 *              or abort.
 */
int
tran_2pc_attach_global_tran (int gtrid)
{
  int new_tran_index;

  new_tran_index = tran_server_2pc_attach_global_tran (gtrid);
  if (new_tran_index == NULL_TRAN_INDEX)
    {
      assert (er_errid () != NO_ERROR);
      return er_errid ();
    }

  tm_Tran_index = new_tran_index;
  /* the server aborted the local transaction before attaching; what it must not commit went with it */
  tm_Tran_rollback_required_by = NO_ERROR;
  tm_Tran_rep_read_lock = NULL_LOCK;
  /* the commit of the prepared transaction runs no commit trigger: they ran before its prepare */
  tr_set_commit_triggers_prepared ();
  tm_Tran_2pc_prepared = true;

  return NO_ERROR;
}

/*
 * tran_2pc_resolve - cubrid killtran on a distributed (2PC) transaction
 *
 * return: NO_ERROR if all OK, ER_ status otherwise
 *
 *   op(in): LOG_2PC_RESOLVE_OP
 *   tran_index(in), xid(in), gtrid(in), bqual(in): the target, as log_2pc_resolve () takes it
 *
 * NOTE: A commit or rollback of a prepared branch moves the client to the transaction index of the branch, as an
 *       attach does (tran_2pc_attach_global_tran ()).
 */
int
tran_2pc_resolve (int op, int tran_index, const struct xid_t *xid, int gtrid, int bqual)
{
  int new_tran_index = NULL_TRAN_INDEX;
  int error;

  error = log_2pc_resolve (op, tran_index, xid, gtrid, bqual, &new_tran_index);
  if (new_tran_index != NULL_TRAN_INDEX)
    {
      tm_Tran_index = new_tran_index;
    }

  return error;
}

/*
 * tran_2pc_prepare_global_tran - Prepare to commit the current transaction
 *
 * return: NO_ERROR if all OK, ER_ status otherwise
 *
 *   gtrid(in): Identifier of the global transaction
 *
 * NOTE: This function prepares the transaction identified by "gtrid"
 *              for commitment. All objects that have been updated by the
 *              transaction and are still dirty in the workspace are flushed
 *              to the page buffer pool (server). Then, prepare statement is
 *              forwarded to the transaction manager to guarantee the
 *              the commitment.
 */
int
tran_2pc_prepare_global_tran (int gtrid)
{
  TRAN_STATE state;
  int error_code = NO_ERROR;

  if (tm_Tran_rollback_required_by != NO_ERROR)
    {
      /* see tran_2pc_prepare () */
      return tran_set_failed_stmt_error ();
    }

  /* see tran_2pc_prepare () */
  if (!tr_commit_triggers_have_run ())
    {
      tm_Tran_commit_triggers_savepoints = tran_count_user_savepoints ();
    }
  error_code = tr_check_prepare_triggers ();
  if (error_code != NO_ERROR)
    {
      return error_code;
    }

  /* Flush all dirty objects */
  error_code = locator_all_flush ();
  if (error_code != NO_ERROR)
    {
#if defined(CUBRID_DEBUG)
      er_log_debug (ARG_FILE_LINE, "tm_2pc_prepare: Unable to prepare to commit. \nFlush failed\n");
#endif /* CUBRID_DEBUG */
      return error_code;
    }

  /* Forward the prepare to commit to the transaction manager in the server */
  state = tran_server_2pc_prepare_global_tran (gtrid);
  /* see tran_2pc_prepare () */
  tm_Tran_rep_read_lock = NULL_LOCK;
  switch (state)
    {
    case TRAN_ACTIVE:
      /* The preperation to commit failed probabely due to the given global transaction identifier; Transaction is
       * still active */
      assert (er_errid () != NO_ERROR);
      error_code = er_errid ();
#if defined(CUBRID_DEBUG)
      er_log_debug (ARG_FILE_LINE, "tm_2pc_prepare: Unable to prepare to commit.\n %s",
		    "Transaction is still active\n");
#endif /* CUBRID_DEBUG */
      break;

    case TRAN_UNACTIVE_2PC_PREPARE:
      /* Successful preperation to commit */
      error_code = NO_ERROR;
      tr_set_commit_triggers_prepared ();
      tm_Tran_2pc_prepared = true;
      break;

    case TRAN_UNACTIVE_ABORTED:
    case TRAN_UNACTIVE_UNILATERALLY_ABORTED:
      /* The preperation to commit failed; Transaction has been aborted */
      assert (er_errid () != NO_ERROR);
      error_code = er_errid ();
#if defined(CUBRID_DEBUG)
      er_log_debug (ARG_FILE_LINE, "tm_2pc_prepare: Unable to prepare to commit.\n %s", "Transaction was aborted\n");
#endif /* CUBRID_DEBUG */
      break;

    case TRAN_UNACTIVE_COMMITTED:
      /*
       * The transaction was committed. There is not a need for 2PC prepare.
       * This could happen for read only transactions
       */
      error_code = NO_ERROR;
      break;

    case TRAN_UNACTIVE_UNKNOWN:
      if (!BOOT_IS_CLIENT_RESTARTED ())
	{
	  assert (er_errid () != NO_ERROR);
	  error_code = er_errid ();
	  break;
	}
      [[fallthrough]];

    case TRAN_RECOVERY:
    case TRAN_UNACTIVE_COMMITTED_WITH_POSTPONE:
    case TRAN_UNACTIVE_TOPOPE_COMMITTED_WITH_POSTPONE:
    case TRAN_UNACTIVE_2PC_COLLECTING_PARTICIPANT_VOTES:
    case TRAN_UNACTIVE_2PC_ABORT_DECISION:
    case TRAN_UNACTIVE_2PC_COMMIT_DECISION:
    case TRAN_UNACTIVE_COMMITTED_INFORMING_PARTICIPANTS:
    case TRAN_UNACTIVE_ABORTED_INFORMING_PARTICIPANTS:
    default:
      assert (er_errid () != NO_ERROR);
      error_code = er_errid ();
#if defined(CUBRID_DEBUG)
      er_log_debug (ARG_FILE_LINE, "tm_2pc_prepare: Unexpected prepare to commit state = %s\n",
		    log_state_string (state));
#endif /* CUBRID_DEBUG */
      break;
    }

  /* clear workspace information and any open query cursors */
  if (error_code == NO_ERROR || BOOT_IS_CLIENT_RESTARTED ())
    {
      db_clear_client_query_result (true, true);
      ws_clear_all_hints (false, false);
      er_stack_clear_above (csc_er_stack_floor ());
    }

  return error_code;
}

/*
 * tran_add_savepoint -
 *
 * return: NO_ERROR if all OK, ER_ status otherwise
 *
 *   savept_name(in):
 *
 * NOTE:insert a savepoint name into the front of the list.  This way, the list
 * is sorted in reverse chronological order
 */
static int
tran_add_savepoint (const char *savept_name)
{
  DB_NAMELIST *sp;

  sp = (DB_NAMELIST *) db_ws_alloc (sizeof (DB_NAMELIST));
  if (sp == NULL)
    {
      assert (er_errid () != NO_ERROR);
      return er_errid ();
    }

  sp->name = ws_copy_string (savept_name);
  if (sp->name == NULL)
    {
      db_ws_free (sp);

      assert (er_errid () != NO_ERROR);
      return er_errid ();
    }
  sp->next = user_savepoint_list;
  user_savepoint_list = sp;

  return NO_ERROR;
}

/*
 * tran_free_savepoint_list -
 *
 * return:
 *
 * NOTE:free the entire user savepoint list.  Called during abort, commit, or
 * restart
 */
void
tran_free_savepoint_list (void)
{
  nlist_free (user_savepoint_list);
  user_savepoint_list = NULL;
}

/*
 * tran_count_user_savepoints - count the user savepoints of the current transaction
 *   return: the number of user savepoints
 */
static int
tran_count_user_savepoints (void)
{
  DB_NAMELIST *sp;
  int count = 0;

  for (sp = user_savepoint_list; sp != NULL; sp = sp->next)
    {
      count++;
    }

  return count;
}

/*
 * tran_free_list_upto_savepoint -
 *
 * return: true if the savepoint is a user savepoint, false for a system savepoint
 *
 *   savept_name(in):
 *
 * NOTE:frees the latest savepoints from the list up to, but not including, the
 * given savepoint.  Called during rollback to savepoint command.
 */
static bool
tran_free_list_upto_savepoint (const char *savept_name)
{
  DB_NAMELIST *sp, *temp;
  bool found = false;

  /* first, check to see if it's in the list */
  for (sp = user_savepoint_list; sp && !found; sp = sp->next)
    {
      if (intl_mbs_casecmp (sp->name, savept_name) == 0)
	{
	  found = true;
	}
    }

  /* not 'found' is not necessarily an error.  We may be rolling back to a system-defined savepoint rather than a
   * user-defined savepoint.  In that case, the name would not appear on the user savepoint list and the list should be
   * preserved.  We should be able to guarantee that any rollback to a system-defined savepoint will affect only the
   * latest atomic command and not overlap any user-defined savepoint.  That is, system invoked partial rollbacks
   * should never rollback farther than the last user-defined savepoint. */
  if (found == true)
    {
      for (sp = user_savepoint_list; sp;)
	{
	  if (intl_mbs_casecmp (sp->name, savept_name) == 0)
	    {
	      break;
	    }

	  temp = sp;
	  sp = sp->next;
	  db_ws_free ((char *) temp->name);
	  db_ws_free (temp);
	}
      user_savepoint_list = sp;
    }

  return found;
}

/*
 * tran_system_savepoint -
 *
 * return: NO_ERROR if all OK, ER_ status otherwise
 *
 *   savept_name(in): Name of the savepoint
 *
 */
int
tran_system_savepoint (const char *savept_name)
{
  return tran_savepoint_internal (savept_name, SYSTEM_SAVEPOINT);
}

/*
 * tran_savepoint_internal - Declare a user savepoint
 *
 * return: NO_ERROR if all OK, ER_ status otherwise
 *
 *   savept_name(in): Name of the savepoint
 *   savepoint_type(in):
 *
 * NOTE: A savepoint is established for the current transaction, so
 *              that future transaction actions can be rolled back to this
 *              established savepoint. We call this operation a partial abort
 *              (rollback). That is, all database actions affected by the
 *              transaction after the savepoint are "undone", and all effects
 *              of the transaction preceding the savepoint remain. The
 *              transaction can then continue executing other database
 *              statement. It is permissible to abort to the same savepoint
 *              repeatedly within the same transaction.
 *              If the same savepoint name is used in multiple savepoint
 *              declarations within the same transaction, then only the latest
 *              savepoint with that name is available for aborts and the
 *              others are forgotten.
 *              There are no limits on the number of savepoints that a
 *              transaction can have.
 */
int
tran_savepoint_internal (const char *savept_name, SAVEPOINT_TYPE savepoint_type)
{
  LOG_LSA savept_lsa;
  int error_code = NO_ERROR;

  /* Flush all dirty objects */
  if (ws_need_flush ())
    {
      error_code = locator_all_flush ();
      if (error_code != NO_ERROR)
	{
#if defined(CUBRID_DEBUG)
	  er_log_debug (ARG_FILE_LINE, "tran_savepoint: Unable to start a top operation\n Flush failed.\nerrmsg = %s",
			er_msg ());
#endif /* CUBRID_DEBUG */
	  return error_code;
	}
    }

  if (tran_server_savepoint (savept_name, &savept_lsa) != NO_ERROR)
    {
      assert (er_errid () != NO_ERROR);
      error_code = er_errid ();
      return error_code;
    }

  /* add savepoint to local list */
  if (savepoint_type == USER_SAVEPOINT)
    {
      error_code = tran_add_savepoint (savept_name);
      if (error_code != NO_ERROR)
	{
	  return error_code;
	}
    }

  return error_code;
}

/*
 * tran_abort_upto_system_savepoint -
 *
 * return: state of partial aborted operation (i.e., notify if
 *              there are client actions that need to be undone).
 *
 *   savepoint_name(in): Name of the savepoint
 */
int
tran_abort_upto_system_savepoint (const char *savepoint_name)
{
  return tran_internal_abort_upto_savepoint (savepoint_name, SYSTEM_SAVEPOINT, false);
}

/*
 * tran_abort_upto_user_savepoint -
 *
 * return: state of partial aborted operation (i.e., notify if
 *              there are client actions that need to be undone).
 *   savepoint_name(in): Name of the savepoint
 */
int
tran_abort_upto_user_savepoint (const char *savepoint_name)
{
  int error_code;
  bool is_user_savepoint;

  error_code = tran_internal_abort_upto_savepoint (savepoint_name, USER_SAVEPOINT, false);
  if (error_code != NO_ERROR)
    {
      /* the server keeps the savepoints after a failed rollback, so the client keeps its copy of their names too:
       * the commit refusal below is decided by them */
      return error_code;
    }

  /* delete client's local copy of savepoint names back to here */
  is_user_savepoint = tran_free_list_upto_savepoint (savepoint_name);

  if (tm_Tran_rollback_required_by != NO_ERROR && is_user_savepoint
      && tran_count_user_savepoints () <= tm_Tran_rollback_required_savepoints)
    {
      /* the savepoint was there when the statement failed, so its changes are undone. A savepoint taken after the
       * failure, also one of the same name, leaves more savepoints than that. A system savepoint for the atomicity of
       * a statement is not in the list and may be taken after the failure, so the refusal is kept for it. */
      er_log_debug (ARG_FILE_LINE, "the changes of a statement failed with error %d are rolled back to savepoint %s\n",
		    tm_Tran_rollback_required_by, savepoint_name);
      tm_Tran_rollback_required_by = NO_ERROR;
    }

  if (tr_commit_triggers_have_run () && is_user_savepoint
      && tran_count_user_savepoints () <= tm_Tran_commit_triggers_savepoints)
    {
      /* a 2PC prepare that failed ran the BEFORE COMMIT triggers after this savepoint, and what they did is rolled
       * back with the rest: the next prepare or the commit runs them again. After a savepoint taken later what they
       * did stays, and they run no more. */
      tr_forget_commit_triggers_ran ();
    }

  return error_code;
}

/*
 * tran_internal_abort_upto_savepoint - Abort operations of a transaction
 *    upto a savepoint
 *
 * return: state of partial aborted operation (i.e., notify if
 *              there are client actions that need to be undone).
 *
 *   savepoint_name(in): Name of the savepoint
 *   savepoint_type(in):
 *   client_decache_all_but_norealclasses(in):
 *
 * NOTE: All the effects of the current transaction after the
 *              given savepoint are undone, and all effects of the transaction
 *              preceding the given savepoint remain. After the partial abort
 *              the transaction can continue its normal execution as if
 *              the statements that were undone were never executed.
 *              All objects updated by the current transaction that are still
 *              dirty are removed from the workspace and then the partial
 *              abort is forwarded to the transaction manager in the server.
 *              In the server all updates made to the database and the page
 *              buffer pool after the given savepoint are rolled back. The
 *              server may notify the transaction manager in the client of
 *              any client loose_end undoes that need to be executed at the
 *              client as part of the partial abort.
 *              The locks in the workspace will need to be cleared since we do
 *              not know in the client what objects were rolled back. This is
 *              needed since the client does not request the objects from the
 *              server if the desired lock has been already acquired (cached
 *              in the workspace). Therefore, from the point of view of the
 *              workspace, the transaction will need to validate the objects
 *              that need to be accessed in the future.
 */
int
tran_internal_abort_upto_savepoint (const char *savepoint_name, SAVEPOINT_TYPE savepoint_type,
				    bool client_decache_all_but_norealclasses)
{
  int error_code = NO_ERROR;
  LOG_LSA savept_lsa;
  TRAN_STATE state;

  /* for the reason tran_commit () gives: the savepoint may predate the stream */
  if (stream_from_is_open ())
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_STREAM_INVALID_USE, 1,
	      "a stream session is open on this connection; end or abort it first");
      return ER_STREAM_INVALID_USE;
    }

  /* tell the schema manager to flush any transaction caches */
  sm_transaction_boundary ();

  /* the mark stays: the schema change may be older than the savepoint */
  tran_count_schema_undo ();

  tr_check_partial_rollback_triggers ();

  /*
   * We need to start all over since we do not know what set of objects are
   * going to be rolled back.. Thuis, we need to remove any kind of hints
   * cached in the workspace.
   */

  if (client_decache_all_but_norealclasses == true)
    {
      ws_decache_allxlockmops_but_norealclasses ();
      ws_filter_dirty ();
    }
  else
    {
#if defined(SA_MODE)
      ws_clear ();
#else /* SA_MODE */
      /* Remove any dirty objects and remove any hints */
      ws_abort_mops (false);
      ws_filter_dirty ();
#endif /* SA_MODE */
    }

  state = tran_server_partial_abort (savepoint_name, &savept_lsa);
  if (state != TRAN_UNACTIVE_ABORTED)
    {
      assert (er_errid () != NO_ERROR);
      error_code = er_errid ();
      if (savepoint_type == SYSTEM_SAVEPOINT && state == TRAN_UNACTIVE_UNKNOWN && error_code != NO_ERROR
	  && !tran_has_updated ())
	{
	  /*
	   * maybe transaction has been unilaterally aborted by the system
	   * and ER_LK_UNILATERALLY_ABORTED was overwritten by a consecutive error.
	   */
	  (void) tran_unilaterally_abort ();
	}
#if defined(CUBRID_DEBUG)
      if (error_code != ER_TM_SERVER_DOWN_UNILATERALLY_ABORTED && error_code != ER_NET_SERVER_CRASHED)
	{
	  er_log_debug (ARG_FILE_LINE, "tm_abort_upto_savepoint: oper failed with state = %s %s",
			log_state_string (state), " at client.\n");
	}
#endif /* CUBRID_DEBUG */
    }

  return error_code;
}

static UINT64
tran_current_timemillis (void)
{
  struct timeval tv;
  UINT64 msecs;

  gettimeofday (&tv, NULL);
  msecs = (tv.tv_sec * 1000) + (tv.tv_usec / 1000);

  return msecs;
}

/*
 * tran_set_query_timeout() -
 *   return: void
 *   query_timeout(in): timeout in milliseconds to be shipped to "query_execute_query"
 *                      and "query_prepare_and_execute_query"
 */
void
tran_set_query_timeout (int query_timeout)
{
  tm_Query_timeout_info.begin = tran_current_timemillis ();
  tm_Query_timeout_info.timeout = query_timeout;
}

/*
 * tran_get_query_timeout() -
 *   return: timeout (milliseconds)
 */
int
tran_get_query_timeout (void)
{
  UINT64 elapsed;
  int timeout;

  if (tm_Query_timeout_info.timeout <= 0)
    {
      return 0;
    }

  elapsed = tran_current_timemillis () - tm_Query_timeout_info.begin;
  timeout = (int) (tm_Query_timeout_info.timeout - elapsed);
  if (timeout <= 0)
    {
      /* already expired */
      timeout = -2;
    }

  return timeout;
}

/*
 * tran_begin_libcas_function() -
 */
void
tran_begin_libcas_function (void)
{
  tm_libcas_depth++;
}

/*
 * tran_end_libcas_function() -
 *   return: void
 */
void
tran_end_libcas_function (void)
{
  tm_libcas_depth--;

  assert (tm_libcas_depth >= 0);
}

/*
 * tran_reset_libcas_function() -
 *   return: void
 */
void
tran_reset_libcas_function (void)
{
  tm_libcas_depth = 0;
}

/*
 * tran_set_schema_changed () - mark the transaction as one that has changed a class
 *   return: void
 */
void
tran_set_schema_changed (void)
{
  tm_Tran_has_schema_change = true;
}

/*
 * tran_has_schema_changed () - whether the transaction has changed a class, even if a partial rollback undid the change
 *   return: true if it has
 */
bool
tran_has_schema_changed (void)
{
  return tm_Tran_has_schema_change;
}

/*
 * tran_count_schema_undo () - count a rollback of the transaction if it may have undone a change of a class
 *   return: void
 */
static void
tran_count_schema_undo (void)
{
  if (tm_Tran_has_schema_change)
    {
      tm_Tran_schema_undo_epoch++;
    }
}

/*
 * tran_get_schema_undo_epoch () - number of rollbacks, partial ones included, that may have undone a change of a
 *                                 class in this client
 *   return: int
 *
 * Note: a rollback restores the CHN of a class, so a CHN recorded before it can be reached again by another change.
 */
int
tran_get_schema_undo_epoch (void)
{
  return tm_Tran_schema_undo_epoch;
}

/*
 * tran_is_in_libcas() -
 *   return: bool
 */
bool
tran_is_in_libcas (void)
{
  return tm_libcas_depth > 0;
}

/*
 * tran_get_libcas_depth() -
 *   return: int
 */
int
tran_get_libcas_depth (void)
{
  return tm_libcas_depth;
}

#if !defined (NDEBUG)
/*
 * tran_set_in_no_reply_callback() -
 *   return: void
 *   in(in):
 */
void
tran_set_in_no_reply_callback (bool in)
{
  tm_in_no_reply_callback = in;
}

/*
 * tran_is_in_no_reply_callback() -
 *   return: bool
 */
bool
tran_is_in_no_reply_callback (void)
{
  return tm_in_no_reply_callback;
}
#endif

/*
 * tran_set_check_interrupt() -
 *   return:
 *   flag(in):
 */
bool
tran_set_check_interrupt (bool flag)
{
  bool old_val = true;

  old_val = tm_Tran_check_interrupt;
  tm_Tran_check_interrupt = flag;

  return old_val;
}

/*
 * tran_get_check_interrupt() -
 *   return:
 */
bool
tran_get_check_interrupt (void)
{
  return tm_Tran_check_interrupt;
}

enum LATEST_QUERY_STATUS
{
  // 0000: default, none
  // 1000: aborted
  // 1001: aborted, reset required
  // 0100: ended, not committed
  // 0110: ended, committed
  // 0111: ended, committed, reset required
  NONE = 0,
  ABORTED = 0x1000,
  QUERY_ENDED = 0x100,
  COMMITTED = 0x10,
  RESET_REQUIRED = 0x1
};

/*
 * tran_set_latest_query_status : set latest transaction query execution status
 *   return: nothing
 *   end_query_result(in): end query result
 *   tran_state(in): transaction state
 *   should_conn_reset(in): non zero, is reset needed
 *
 *    Note : This function must be called after query execution with commit.
 */
void
tran_set_latest_query_status (int end_query_result, int tran_state, int should_conn_reset)
{
  assert (!tran_was_latest_query_committed ());

  tran_reset_latest_query_status ();

  if (end_query_result != NO_ERROR)
    {
      // it is active
      return;
    }

  tm_Tran_latest_query_status |= LATEST_QUERY_STATUS::QUERY_ENDED;

  if (tran_state == TRAN_UNACTIVE_COMMITTED || tran_state == TRAN_UNACTIVE_COMMITTED_INFORMING_PARTICIPANTS)
    {
      tm_Tran_latest_query_status |= LATEST_QUERY_STATUS::COMMITTED;
    }
  else if (tran_state == TRAN_UNACTIVE_ABORTED || tran_state == TRAN_UNACTIVE_ABORTED_INFORMING_PARTICIPANTS)
    {
      tm_Tran_latest_query_status |= LATEST_QUERY_STATUS::ABORTED;
    }

  if (should_conn_reset != 0)
    {
      assert (tran_state == TRAN_UNACTIVE_COMMITTED || tran_state == TRAN_UNACTIVE_COMMITTED_INFORMING_PARTICIPANTS
	      || tran_state == TRAN_UNACTIVE_ABORTED || tran_state == TRAN_UNACTIVE_ABORTED_INFORMING_PARTICIPANTS);
      tm_Tran_latest_query_status |= LATEST_QUERY_STATUS::RESET_REQUIRED;
    }
}

/*
 * tran_reset_latest_query_status : reset latest transaction query execution status
 *   return: nothing
 */
void
tran_reset_latest_query_status (void)
{
  tm_Tran_latest_query_status = LATEST_QUERY_STATUS::NONE;
}

/*
 * tran_was_latest_query_ended : check whether latest query was ended
 *   return: true, if query ended
 */
bool
tran_was_latest_query_ended (void)
{
  return tm_Tran_latest_query_status & LATEST_QUERY_STATUS::QUERY_ENDED;
}

/*
 * tran_was_latest_query_committed : check whether latest query was executed with commit
 *   return: true, if query executed with commit
 */
bool
tran_was_latest_query_committed (void)
{
  return tm_Tran_latest_query_status & LATEST_QUERY_STATUS::COMMITTED;
}

/*
 * tran_was_latest_query_aborted : check whether latest query was aborted
 *   return: true, if query executed with abort
 */
bool
tran_was_latest_query_aborted (void)
{
  return tm_Tran_latest_query_status & LATEST_QUERY_STATUS::ABORTED;
}

/*
 * tran_is_reset_required : check whether reset is required
 *   return: true, if reset is required
 */
bool
tran_is_reset_required (void)
{
  return tm_Tran_latest_query_status & LATEST_QUERY_STATUS::RESET_REQUIRED;
}

/*
 * tran_stmt_fail_resolve - decide the outcome of a statement against the statement failure mark
 *   return: error to report, or the given result if the statement may stand
 *   result(in): result of the statement (negative on error)
 *   stmt_type(in): CUBRID_STMT_TYPE of the statement, or a negative value if unknown
 *
 * Note: a statement the server has already committed (auto commit) stands, and its failure is only logged; see
 *       er_stmt_fail_forget_committed (). It must not be rolled back either: the transaction has ended. Otherwise
 *       see er_stmt_fail_resolve ().
 *       A statement that succeeded is failed here after its changes were made. Nothing undoes them: the engine
 *       rolls a statement back to its savepoint only on its own error path, and many statements take none. While
 *       the transaction goes on (a lock timeout or an interrupt), it must therefore not commit; see
 *       tran_set_rollback_required (). With auto commit the caller rolls back at once, which clears that.
 */
int
tran_stmt_fail_resolve (int result, int stmt_type)
{
  int resolved;

  if (er_stmt_fail_get () == NO_ERROR)
    {
      return result;
    }

  if (tran_was_latest_query_committed ())
    {
      (void) er_stmt_fail_forget_committed ();
      return result;
    }

  resolved = er_stmt_fail_resolve (result);
  if (result >= 0 && resolved < 0 && stmt_type != CUBRID_STMT_SELECT && stmt_type != CUBRID_STMT_SELECT_UPDATE)
    {
      /* a query changes nothing (a stored function it calls runs its statements in their own scope) */
      tran_set_rollback_required ();
    }

  return resolved;
}

/*
 * tran_set_rollback_required - refuse to commit the current transaction
 *   return: none
 *
 * Note: for a statement failed after its changes were made, which were not undone. A deadlock victim or a server
 *       down has already ended the transaction, so nothing is set for them, nor when the transaction was rolled back
 *       after the error (a ROLLBACK statement whose BEFORE trigger failed, or a stored procedure that rolls back).
 *       The next commit (or 2PC prepare) rolls the transaction back and reports ER_TM_FAILED_STMT_NOT_UNDONE with
 *       the marked error. A rollback, an attach to a global transaction, or a rollback to a savepoint taken before
 *       the statement clears it. The first such error of the transaction is kept.
 */
void
tran_set_rollback_required (void)
{
  if (er_stmt_fail_is_tran_ended () || er_stmt_fail_is_before_tran_end () || tm_Tran_rollback_required_by != NO_ERROR)
    {
      return;
    }

  tm_Tran_rollback_required_by = er_stmt_fail_get ();
  if (tm_Tran_rollback_required_by == NO_ERROR)
    {
      /* a caller sets it only for a marked statement */
      assert (false);
      tm_Tran_rollback_required_by = ER_FAILED;
    }
  tm_Tran_rollback_required_savepoints = tran_count_user_savepoints ();
  er_stmt_fail_log ("failed a statement after its changes; the transaction must roll back");
}

/*
 * tran_is_rollback_required - must the current transaction not commit ?
 *   return: true after tran_set_rollback_required (), until the transaction ends
 */
bool
tran_is_rollback_required (void)
{
  return tm_Tran_rollback_required_by != NO_ERROR;
}

/*
 * tran_set_failed_stmt_error - set ER_TM_FAILED_STMT_NOT_UNDONE for a transaction that must not commit
 *   return: ER_TM_FAILED_STMT_NOT_UNDONE
 *
 * Note: the message names the error the statement failed with; the error log has that error in full.
 */
static int
tran_set_failed_stmt_error (void)
{
  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_TM_FAILED_STMT_NOT_UNDONE, 1, tm_Tran_rollback_required_by);
  return ER_TM_FAILED_STMT_NOT_UNDONE;
}
