/*
 *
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
 * Public defines for value array scans
 */

#ifndef _DBLINK_SCAN_H_
#define _DBLINK_SCAN_H_

#ident "$Id$"

#if !defined (SERVER_MODE) && !defined (SA_MODE)
#error Belongs to server module
#endif /* !defined (SERVER_MODE) && !defined (SA_MODE) */

#include "dbtype_def.h"
#include "log_lsa.hpp"
#include "storage_common.h"
#include "thread_compat.hpp"
#include "crypt_opfunc.h"

/* Forward declarations */
struct val_descr;
typedef struct val_descr VAL_DESCR;
struct remote_dml_sink;
typedef struct remote_dml_sink REMOTE_DML_SINK;
struct merge_proc_node;
typedef struct merge_proc_node MERGE_PROC_NODE;
struct tp_domain;
typedef struct tp_domain TP_DOMAIN;

typedef enum
{
  DBLINK_SUCCESS = 1,
  DBLINK_EOF,
  DBLINK_ERROR
} DBLINK_STATUS;

struct regu_variable_list_node;
struct val_list_node;

typedef struct
{
  int count;
  int *index;
} DBLINK_HOST_VARS;

typedef struct dblink_scan_info DBLINK_SCAN_INFO;
struct dblink_scan_info
{
  int conn_handle;		/* connection handle for dblink */
  int stmt_handle;		/* statement handle for dblink */
  int col_cnt;			/* column count of dblink query result */
  char cursor;			/* cursor position T_CCI_CURSOR_POS */
  bool cursor_rewind;		/* set from XASL_DBLINK_CURSOR_REWIND flag:
				 * on each outer-row open, rewind CCI cursor to FIRST
				 * instead of re-issuing cci_execute;
				 * dblink_close_scan is skipped per iteration and
				 * deferred to query teardown (qexec_clear_xasl) */
  int corr_key_count;		/* copy of spec->s.dblink_node.corr_key_count */
  struct regu_variable_list_node *corr_key_regu_list;	/* non-owning; same chain as in access spec */
  bool corr_skip_result_fetch;	/* corr key NULL — no cci_execute; scan_next returns S_END */
  struct dblink_column_plan *col_plan;	/* CBRD-27583: each column's conversion, planned at the open
					 * (dblink_plan_columns); NULL until then, freed with the statement.
					 * It keeps each column's driver type, precision and charset too.
					 * CCI's info can be freed at an execute that prepares again. */
  bool shares_rewind_conn;	/* conn_handle is a connection of the transaction's cursor rewind
				 * list. This scan holds one reference on it and releases it at the
				 * final close. */
};

#define MAX_LEN_CONNECTION_URL 512

/*
 * This data structure is the connection information for dblink
 */
typedef struct dblink_conn_info DBLINK_CONN_INFO;
struct dblink_conn_info
{
  int conn_handle;
  char conn_url[MAX_LEN_CONNECTION_URL + 1];
  char user_name[DB_MAX_USER_LENGTH + 1];
  /* as long as CREATE SERVER takes it: qmgr_dblink_find_conn_handle () matches the connection by it, so a
   * shorter copy would never match the password it was cut from */
  char password[DBLINK_PASSWORD_MAX_LENGTH + 1];
  /* true if the participant cannot execute XA prepare (e.g. a gateway to a
   * third-party DBMS); such a participant is committed with a plain end-tran
   * at prepare time and must be excluded from the XA decision-delivery and
   * daemon-enqueue paths that assume an XA-prepared branch.  In-memory only:
   * entries rebuilt from _db_global_tran during recovery lose this flag and
   * are guarded by the permanent-failure error-code check instead */
  bool xa_unsupported;
  /* true if the coordinator gave up waiting for the answer to the XA prepare. The participant may still finish the
   * prepare after an abort that found no branch, so the daemon sends the abort again for a while. In-memory only too */
  bool prepare_unanswered;
  /* the _db_global_tran row of this participant (CCI_XA): set when the row is inserted, or read back from it.
   * Its update and delete find the row by it: (gtrid, conn_handle) does not name one row, since the row of an
   * earlier transaction with the same gtrid and connection handle number can still wait for its decision */
  OID global_tran_oid;
};

/*
 * A remote savepoint taken on a dblink connection
 */
typedef struct dblink_stmt_sp DBLINK_STMT_SP;
struct dblink_stmt_sp
{
  LOG_LSA lsa;			/* LSA of the local savepoint this remote savepoint mirrors */
  bool had_dml;			/* has_uncommitted_dml of the connection when it was taken */
};

/*
 * This data structure is the connection interface for dblink
 */
typedef struct dblink_conn_entry DBLINK_CONN_ENTRY;
struct dblink_conn_entry
{
  DBLINK_CONN_INFO conn_info;
  bool is_2pc_participant;
  bool has_uncommitted_dml;	/* a remote DML statement of this transaction has executed on this
				 * connection and is not committed yet. Rolling the connection's remote
				 * transaction back would therefore lose work the transaction still
				 * expects to commit. */
  /* Remote savepoints that mirror the local ones. One is taken before the first remote DML after a
   * local savepoint, and is named after the LSA of that local savepoint. A partial abort rolls the
   * remote back to the first one at or after the savepoint it goes back to. */
  DBLINK_STMT_SP *stmt_sp;	/* in ascending order of LSA, grown on demand */
  int stmt_sp_count;
  int stmt_sp_capacity;
  LOG_LSA unmirrored_lsa;	/* latest local savepoint that remote DML followed without a usable
				 * remote savepoint (e.g. gateway). NULL when there is none. A partial
				 * abort to a savepoint at or before it cannot undo that DML, unless
				 * stmt_sp has one to roll back to. */
  char unmirrored_cause[512];	/* why the remote savepoint at unmirrored_lsa is missing. The refused
				 * commit reports it. A longer remote message is truncated here; the
				 * er_log_debug () line where it failed keeps it whole. */
  bool is_partial_abort_kept;	/* a partial abort undid local work but could not undo the remote DML
				 * run after the savepoint. Committing would keep only the remote
				 * half, so the commit is refused. A later partial abort that rolls
				 * the remote back undoes that DML too and clears the mark. */

  DBLINK_CONN_ENTRY *next;
};

/*
 * A connection shared by the cursor rewind DBLink scans of a transaction when dblink_auto_commit is
 * on. Its autocommit is off, so the results of every scan on it stay open until the query ends.
 * It is disconnected when the last scan on it closes.
 */
typedef struct dblink_rewind_conn DBLINK_REWIND_CONN;
struct dblink_rewind_conn
{
  DBLINK_CONN_INFO conn_info;
  int ref_count;		/* the scans that hold this connection */

  DBLINK_REWIND_CONN *next;
};

extern void dblink_free_conn_entry (DBLINK_CONN_ENTRY * dblink);
extern int dblink_end_tran (DBLINK_CONN_ENTRY * dblink, bool is_abort);
extern void dblink_rollback_to_stmt_savepoint (DBLINK_CONN_ENTRY * dblink, const LOG_LSA * savept_lsa);
extern void dblink_end_rewind_conns (DBLINK_REWIND_CONN * rewind_conn);
extern int dblink_execute_query (THREAD_ENTRY * thread_p, struct access_spec_node *spec, VAL_DESCR * vd,
				 DBLINK_HOST_VARS * host_vars);
extern int dblink_open_scan (THREAD_ENTRY * thread_p, DBLINK_SCAN_INFO * scan_info, struct access_spec_node *spec,
			     VAL_DESCR * vd, DBLINK_HOST_VARS * host_vars);
extern int dblink_plan_columns (DBLINK_SCAN_INFO * scan_info, val_list_node * val_list);
extern int dblink_corr_prepare (THREAD_ENTRY * thread_p, struct access_spec_node *spec, DBLINK_SCAN_INFO * scan_info);
extern int dblink_corr_execute (THREAD_ENTRY * thread_p, DBLINK_SCAN_INFO * scan_info, VAL_DESCR * vd);
extern int dblink_close_scan (THREAD_ENTRY * thread_p, DBLINK_SCAN_INFO * scan_info, bool is_final);
extern SCAN_CODE dblink_scan_next (DBLINK_SCAN_INFO * scan_info, val_list_node * val_list);
extern SCAN_CODE dblink_scan_reset (DBLINK_SCAN_INFO * scan_info);

/* remote DML push-sink state, shared by INSERT / REPLACE SELECT and DELETE / UPDATE + local subquery,
 * and by MERGE + local source */
typedef struct dblink_dml_state DBLINK_DML_STATE;
struct dblink_dml_state
{
  int conn_handle;
  int stmt_handle;
  bool savepoint_set;		/* true: a remote savepoint was taken for this statement, so a failure rolls
				 * back only this statement's work. false: the savepoint could not be taken
				 * (unsupported by the remote, or the request failed), so a failure must roll
				 * back and tear down the whole remote transaction; the local transaction's
				 * commit is then refused only when that rollback discards work of earlier
				 * statements (the connection's has_uncommitted_dml mark).
				 * Always false when commit_at_stmt_end (no savepoint). */
  bool rows_sent;		/* this statement has executed at least one row on the remote */
  bool commit_at_stmt_end;	/* true: DBLINK_AUTO_COMMIT is on. The connection is this
				 * statement's own. It commits when the statement succeeds,
				 * and is closed when the statement ends. */
};

/* Assignments a remote ON DUPLICATE KEY UPDATE clause carries. cols[i] is the remote column name. exprs[i] is
 * its new value, printed as remote SQL, or NULL for a value bound per row. A NULL exprs[i] goes out as "?" and
 * is bound after the INSERT values, in clause order. Both arrays are num_assigns long. */
typedef struct dblink_odku_assigns DBLINK_ODKU_ASSIGNS;
struct dblink_odku_assigns
{
  char **cols;
  char **exprs;
  int num_assigns;
};

/* which statement dblink_dml_open() prepares; each kind reads only its own params below */
typedef enum dblink_dml_kind
{
  DBLINK_DML_INSERT,		/* uses attr_names/num_attrs/num_bind/odku */
  DBLINK_DML_REPLACE,		/* same params as INSERT but never odku: the grammar makes the two exclusive */
  DBLINK_DML_DELETE,		/* uses key_col/op */
  DBLINK_DML_UPDATE,		/* uses set_text/num_set, and key_col/op when the statement has a WHERE */
  DBLINK_DML_MERGE		/* uses merge */
} DBLINK_DML_KIND;

extern int dblink_dml_open (THREAD_ENTRY * thread_p, DBLINK_DML_KIND kind, const REMOTE_DML_SINK * sink,
			    char **attr_names, int num_attrs, int num_bind, const char *set_text, int num_set,
			    const DBLINK_ODKU_ASSIGNS * odku, const MERGE_PROC_NODE * merge, DBLINK_DML_STATE * state);
extern int dblink_dml_execute_row (THREAD_ENTRY * thread_p, DBLINK_DML_STATE * state, DB_VALUE ** vals,
				   int num_vals, int *affected_rows);
extern int dblink_dml_stmt_done (THREAD_ENTRY * thread_p, DBLINK_DML_STATE * state);
extern void dblink_dml_stmt_abort (THREAD_ENTRY * thread_p, DBLINK_DML_STATE * state);
extern void dblink_dml_close (DBLINK_DML_STATE * state);

/* How long a request waits for its answer after it was cancelled. A kill ends the transaction, and its session is
 * waited for only LOGTB_SLAM_WAIT_SECONDS. After an interrupt the transaction may go on, which it cannot once the
 * connection is given up, so the remote gets more time to undo a large statement. */
#define DBLINK_KILL_WAIT_MSEC		(5 * 1000)
#define DBLINK_INTERRUPT_WAIT_MSEC	(30 * 1000)
/* how long the 2PC daemon waits for a participant to answer a decision, before it tries again later */
#define DBLINK_DECISION_WAIT_MSEC	(30 * 1000)

extern void dblink_limit_request (int conn_handle, int wait_msec);
extern void dblink_cancel_request (int conn_handle, int wait_msec);
extern bool dblink_end_cancelled_request (int conn_handle);

/* Records, for as long as it lives, that the current transaction waits on a request of the DBLink connection,
 * so that an interrupt or a kill of the transaction can cancel the request (qmgr_dblink_cancel_request). */
// *INDENT-OFF*
class dblink_request_scope
{
  public:
    dblink_request_scope (THREAD_ENTRY * thread_p, int conn_handle);
    ~dblink_request_scope ();

    dblink_request_scope (const dblink_request_scope &) = delete;
    dblink_request_scope & operator= (const dblink_request_scope &) = delete;

  private:
    THREAD_ENTRY *m_thread_p;
};
// *INDENT-ON*

#endif
