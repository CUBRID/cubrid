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
 * Query manager (Server Side)
 */

#ifndef _QUERY_MANAGER_H_
#define _QUERY_MANAGER_H_

#ident "$Id$"

#if !defined (SERVER_MODE) && !defined (SA_MODE)
#error Belongs to server module
#endif /* !defined (SERVER_MODE) && !defined (SA_MODE) */

#include "dbtype_def.h"
#include "file_manager.h"
#include "list_file.h"
#include "storage_common.h"
#include "thread_compat.hpp"
#include "runtime_memory.h"
#include "work_memory.h"

// forward definitions
struct xasl_cache_ent;

#define qmgr_free_old_page_and_init(thread_p, page_p, tfile_vfidp) \
  do \
    { \
      qmgr_free_old_page ((thread_p), (page_p), (tfile_vfidp)); \
      (page_p) = NULL; \
    } \
  while (0)

#define NULL_PAGEID_IN_PROGRESS -2

typedef enum
{
  TEMP_FILE_MEMBUF_NONE = -1,
  TEMP_FILE_MEMBUF_NORMAL,
  TEMP_FILE_MEMBUF_KEY_BUFFER,

  TEMP_FILE_MEMBUF_NUM_TYPES
} QMGR_TEMP_FILE_MEMBUF_TYPE;

typedef enum
{
  QMGR_TRAN_NULL,		/* Null transaction: a transaction not issued a query */
  QMGR_TRAN_RUNNING,		/* Running transaction */
  QMGR_TRAN_DELAYED_START,	/* Suspended transaction: waiting for all the waiting transactions to be served */
  QMGR_TRAN_WAITING,		/* Suspended transaction: waiting for a query file page to be freed. */
  QMGR_TRAN_RESUME_TO_DEALLOCATE,	/* Transaction has been resumed to deallocate all query pages. Transaction will
					 * have to restart the query */
  QMGR_TRAN_RESUME_DUE_DEADLOCK,	/* Transaction has been resumed to deallocate all query pages. The transaction
					 * was involved in a deadlock. Transaction will have to restart the query. Note
					 * that the transaction is not aborted. */
  QMGR_TRAN_TERMINATED,		/* Terminated transaction */
  QMGR_TRAN_DBLINK_ABORTED	/* A dblink'ed transaction is aborted */
} QMGR_TRAN_STATUS;

typedef struct qmgr_temp_file QMGR_TEMP_FILE;
struct qmgr_temp_file
{
  QMGR_TEMP_FILE *next;
  QMGR_TEMP_FILE *prev;
  FILE_TYPE temp_file_type;
  VFID temp_vfid;
  int membuf_last;
  PAGE_PTR *membuf;
  int membuf_npages;
  QMGR_TEMP_FILE_MEMBUF_TYPE membuf_type;
  bool preserved;		/* if temp file is preserved */
  bool tde_encrypted;		/* whether the file of temp_vfid has to be encrypted when flushing (TDE) */
  rtmem_query_ctx_t *qctx;	/* non-NULL when allocated from query_ctx */
  rtmem_query_account_t *ext_account;	/* refcounted session account for holdable temp files */
  size_t alloc_bytes;		/* total bytes allocated for this temp file + membuf */
};

/*
 * Arguments to pass to the routine used to wait for the next available page
 * for streaming queries.
 */
typedef struct qmgr_wait_args QMGR_WAIT_ARGS;
struct qmgr_wait_args
{
  QUERY_ID query_id;
  VPID vpid;
  VPID next_vpid;
  QMGR_TEMP_FILE *tfile_vfidp;
};

typedef enum
{
  OTHERS,
  M_QUERY,
  UNION_QUERY,
  VALUE_QUERY,
  GROUPBY_QUERY,
  ORDERBY_QUERY,
  DISTINCT_QUERY,
  ANALYTIC_QUERY
} QMGR_QUERY_TYPE;

typedef enum
{
  QUERY_IN_PROGRESS,
  QUERY_COMPLETED,		/* execution completed */
  QUERY_CLOSED,			/* cursor closed or aborted */
} QMGR_QUERY_STATUS;

typedef struct qmgr_query_entry QMGR_QUERY_ENTRY;
struct qmgr_query_entry
{
  QUERY_ID query_id;		/* unique query identifier */
  XASL_ID xasl_id;		/* XASL tree storage identifier */
  xasl_cache_ent *xasl_ent;	/* XASL cache entry for this query */
  QFILE_LIST_ID *list_id;	/* result list file identifier */
  QFILE_LIST_CACHE_ENTRY *list_ent;	/* list cache entry for this query */
  QMGR_QUERY_ENTRY *next;
  QMGR_TEMP_FILE *temp_vfid;	/* head of per query temp file VFID */
  int num_tmp;			/* number of tmpfiles allocated */
  int total_count;		/* total number of file pages alloc'd for the entire query */
  char *er_msg;			/* pointer to error message string of last error */
  int errid;			/* errid for last error of query */
  QMGR_QUERY_STATUS query_status;
  QUERY_FLAG query_flag;
  bool is_holdable;		/* true if this query should be available */
  bool includes_tde_class;	/* true if this query include some tde class. It is from xasl node */
  struct xasl_unpack_info *xasl_unpack_info;	/* a one-shot (not cached) XASL's unpack info, set while the query runs:
						 * the stream its parallel workers unpack again (NULL for a cached
						 * clone) */
  unsigned int alloc_no;	/* incremented on every retrieval from the free list (qmgr_allocate_query_entry()) */
  rtmem_query_ctx_t *qctx;	/* query-lifetime runtime memory context */
};

extern QMGR_QUERY_ENTRY *qmgr_get_query_entry (THREAD_ENTRY * thread_p, QUERY_ID query_id, int trans_ind);
extern rtmem_query_ctx_t *qmgr_get_query_ctx (THREAD_ENTRY * thread_p, QUERY_ID query_id);
extern int qmgr_allocate_tran_entries (THREAD_ENTRY * thread_p, int trans_cnt);
extern void qmgr_dump (void);
extern int qmgr_initialize (THREAD_ENTRY * thread_p);
extern void qmgr_finalize (THREAD_ENTRY * thread_p);
extern void qmgr_clear_trans_wakeup (THREAD_ENTRY * thread_p, int tran_index, bool tran_died, bool is_abort);
extern int qmgr_fix_xasl_for_execute (THREAD_ENTRY * thread_p, const XASL_ID * xasl_id_p,
				      XASL_CACHE_ENTRY ** xasl_cache_entry_p, XASL_CLONE * xclone_p);
extern QFILE_LIST_ID *qmgr_execute_fixed_query (THREAD_ENTRY * thread_p, const XASL_ID * xasl_id_p,
						XASL_CACHE_ENTRY * xasl_cache_entry_p, XASL_CLONE * xclone_p,
						QUERY_ID * query_id_p, int dbval_count, void *dbval_p,
						QUERY_FLAG * flag_p, CACHE_TIME * client_cache_time_p,
						CACHE_TIME * server_cache_time_p, int query_timeout);
extern void qmgr_forget_list_cache_entry (THREAD_ENTRY * thread_p, const QFILE_LIST_CACHE_ENTRY * list_ent);
extern bool qmgr_is_related_class_modified (THREAD_ENTRY * thread_p, XASL_CACHE_ENTRY * xasl_cache, int tran_index);
#if defined(ENABLE_UNUSED_FUNCTION)
extern QMGR_TRAN_STATUS qmgr_get_tran_status (THREAD_ENTRY * thread_p, int tran_index);
extern void qmgr_set_tran_status (THREAD_ENTRY * thread_p, int tran_index, QMGR_TRAN_STATUS trans_status);
extern int qmgr_get_query_error_with_entry (QMGR_QUERY_ENTRY * query_entryp);
#endif /* ENABLE_UNUSED_FUNCTION */
extern void qmgr_add_modified_class (THREAD_ENTRY * thread_p, const OID * class_oid);
extern PAGE_PTR qmgr_get_old_page (THREAD_ENTRY * thread_p, VPID * vpidp, QMGR_TEMP_FILE * tfile_vfidp);
extern void qmgr_free_old_page (THREAD_ENTRY * thread_p, PAGE_PTR page_ptr, QMGR_TEMP_FILE * tfile_vfidp);
extern PAGE_PTR qmgr_get_old_page_read_only (THREAD_ENTRY * thread_p, VPID * vpidp, QMGR_TEMP_FILE * tfile_vfidp);
extern void qmgr_set_dirty_page (THREAD_ENTRY * thread_p, PAGE_PTR page_ptr, int free_page, LOG_DATA_ADDR * addrp,
				 QMGR_TEMP_FILE * tfile_vfidp);
extern PAGE_PTR qmgr_get_new_page (THREAD_ENTRY * thread_p, VPID * vpidp, QMGR_TEMP_FILE * tfile_vfidp);
extern QMGR_TEMP_FILE *qmgr_create_new_temp_file (THREAD_ENTRY * thread_p, QUERY_ID query_id,
						  QMGR_TEMP_FILE_MEMBUF_TYPE membuf_type);
extern QMGR_TEMP_FILE *qmgr_create_result_file (THREAD_ENTRY * thread_p, QUERY_ID query_id);
extern int qmgr_free_list_temp_file (THREAD_ENTRY * thread_p, QUERY_ID query_id, QMGR_TEMP_FILE * tfile_vfidp);
extern int qmgr_free_temp_file_list (THREAD_ENTRY * thread_p, QMGR_TEMP_FILE * tfile_vfidp, QUERY_ID query_id,
				     bool is_error);

#if defined (SERVER_MODE)
extern bool qmgr_is_query_interrupted (THREAD_ENTRY * thread_p, QUERY_ID query_id);
#endif /* SERVER_MODE */

extern void qmgr_set_query_error (THREAD_ENTRY * thread_p, QUERY_ID query_id);
extern void qmgr_setup_empty_list_file (char *page_buf);
extern int qmgr_get_key_buffer_pages (void);
extern int qmgr_get_sql_id (THREAD_ENTRY * thread_p, char **sql_id_buf, char *query, size_t sql_len);
extern struct drand48_data *qmgr_get_rand_buf (THREAD_ENTRY * thread_p);
extern QUERY_ID qmgr_get_current_query_id (THREAD_ENTRY * thread_p);
extern char *qmgr_get_query_sql_user_text (THREAD_ENTRY * thread_p, QUERY_ID query_id, int tran_index);
extern QMGR_TRAN_STATUS qmgr_check_dblink_trans (THREAD_ENTRY * thread_p, bool is_abort);
extern int qmgr_dblink_find_conn_handle (THREAD_ENTRY * thread_p, char *conn_url, char *user_name, char *password,
					 bool set_participant);
extern int qmgr_dblink_add_conn_handle (THREAD_ENTRY * thread_p, int conn_handle, char *conn_url, char *user_name,
					char *password, bool set_participant);
extern DBLINK_CONN_ENTRY *qmgr_dblink_get_conn_entry (THREAD_ENTRY * thread_p, bool * is_autocommit);
extern int qmgr_dblink_clear_conn_entry (THREAD_ENTRY * thread_p, bool is_commit);
extern int qmgr_dblink_remove_conn_entry (THREAD_ENTRY * thread_p, int conn_handle);
extern void qmgr_dblink_set_sink_aborted (THREAD_ENTRY * thread_p);
extern bool qmgr_dblink_is_sink_aborted (THREAD_ENTRY * thread_p);
extern void qmgr_dblink_partial_abort (THREAD_ENTRY * thread_p, const LOG_LSA * savept_lsa);
extern bool qmgr_dblink_is_partial_abort_kept (THREAD_ENTRY * thread_p);
extern void qmgr_dblink_set_conn_dml (THREAD_ENTRY * thread_p, int conn_handle, bool has_dml);
extern bool qmgr_dblink_conn_has_dml (THREAD_ENTRY * thread_p, int conn_handle);
extern void qmgr_dblink_set_request_conn (THREAD_ENTRY * thread_p, int conn_handle);
extern void qmgr_dblink_cancel_request (int tran_index, bool is_kill);
extern bool qmgr_dblink_is_remote_unresponsive (THREAD_ENTRY * thread_p);
extern int qmgr_dblink_find_rewind_conn (THREAD_ENTRY * thread_p, const char *conn_url, const char *user_name,
					 const char *password);
extern int qmgr_dblink_add_rewind_conn (THREAD_ENTRY * thread_p, int conn_handle, const char *conn_url,
					const char *user_name, const char *password);
extern bool qmgr_dblink_release_rewind_conn (THREAD_ENTRY * thread_p, int conn_handle);
#endif /* _QUERY_MANAGER_H_ */
