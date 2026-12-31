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
 * query_manager.c - Query manager module
 */

#ident "$Id$"

#include "config.h"

#include <stdio.h>
#include <string.h>
#include <assert.h>

#include "query_manager.h"

#include "file_manager.h"
#include "compile_context.h"
#include "log_append.hpp"
#include "object_primitive.h"
#include "intl_support.h"
#include "object_representation.h"
#include "xserver_interface.h"
#include "query_executor.h"
#include "stream_to_xasl.h"
#include "session.h"
#include "filter_pred_cache.h"
#include "crypt_opfunc.h"
#if defined(ENABLE_SYSTEMTAP)
#include "probes.h"
#endif /* ENABLE_SYSTEMTAP */
#include "thread_entry.hpp"
#include "xasl_cache.h"
#include "xasl_stream.hpp"
#include "xasl_unpack_info.hpp"
#include "dblink_scan.h"
#include "internal_lob_file.hpp"
// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

#if defined(CS_MODE)
#error Belongs to not client module
#endif

#if !defined (SERVER_MODE)

#define pthread_mutex_init(a, b)
#define pthread_mutex_destroy(a)
#define pthread_mutex_lock(a)	0
#define pthread_mutex_unlock(a)
extern int method_Num_method_jsp_calls;
#define IS_IN_METHOD_OR_JSP_CALL() (method_Num_method_jsp_calls > 0)

#endif

#define QMGR_TEMP_FILE_FREE_LIST_SIZE   100

#define QMGR_NUM_TEMP_FILE_LISTS        (TEMP_FILE_MEMBUF_NUM_TYPES)

#define QMGR_SQL_ID_LENGTH      13

/* We have two valid types of membuf used by temporary file. */
#define QMGR_IS_VALID_MEMBUF_TYPE(m)    ((m) == TEMP_FILE_MEMBUF_NORMAL || (m) == TEMP_FILE_MEMBUF_KEY_BUFFER)

enum qmgr_page_type
{
  QMGR_UNKNOWN_PAGE,
  QMGR_MEMBUF_PAGE,
  QMGR_TEMP_FILE_PAGE
};
typedef enum qmgr_page_type QMGR_PAGE_TYPE;

/*
 *       		     ALLOCATION STRUCTURES
 *
 * A resource mechanism used to effectively handle memory allocation for the
 * query entry structures.
 */

#define OID_BLOCK_ARRAY_SIZE    10
typedef struct oid_block_list
{
  struct oid_block_list *next;
  int last_oid_idx;
  OID oid_array[OID_BLOCK_ARRAY_SIZE];
} OID_BLOCK_LIST;

typedef struct qmgr_tran_entry QMGR_TRAN_ENTRY;
struct qmgr_tran_entry
{
  QMGR_TRAN_STATUS trans_stat;	/* transaction status */
  int query_id_generator;	/* global query identifier count */

  int num_query_entries;	/* number of allocated query entries */

  QMGR_QUERY_ENTRY *query_entry_list_p;	/* linked list of query entries */
  QMGR_QUERY_ENTRY *free_query_entry_list_p;	/* free query entry list */

  DBLINK_CONN_ENTRY *dblink_entry;	/* for dblink tranaction */
  DBLINK_REWIND_CONN *dblink_rewind_entry;	/* connections shared by the cursor rewind scans */

  OID_BLOCK_LIST *modified_classes_p;	/* array of class OIDs */
  pthread_mutex_t mutex;

  bool is_dblink_autocommit;	/* for dblink autocommit check */
  bool is_dblink_sink_aborted;	/* a remote DML sink statement failed on a connection without savepoint
				 * support, so its whole remote transaction (including work done by earlier
				 * statements) was rolled back. Committing would silently confirm that loss,
				 * so the local transaction must be refused at commit time. */
  int dblink_request_conn;	/* the DBLink connection a request of this transaction waits on, -1 if none.
				 * Read and written under mutex, so that a cancel never reaches the handle
				 * after the request is over and the handle is closed or reused. */
  bool is_dblink_request_cancelled;	/* the request was cancelled, under mutex too */
  bool is_dblink_unresponsive;	/* a cancelled request got no answer and its connection was given up: the rollback
				 * of the other connections does not wait for long either. Cleared when they are ended */
  bool is_dblink_killed;	/* the transaction was killed, under mutex too: no later request waits for long */
};

typedef struct qmgr_temp_file_list QMGR_TEMP_FILE_LIST;
struct qmgr_temp_file_list
{
  pthread_mutex_t mutex;
  QMGR_TEMP_FILE *list;
  int count;
};

/* the query execution info of tdes kept while a stored procedure called in a query runs a query */
typedef struct qmgr_outer_query_exec_info QMGR_OUTER_QUERY_EXEC_INFO;
struct qmgr_outer_query_exec_info
{
  INT64 start_time;
  INT64 deadline;
};

/*
 * Global query table variable used to keep track of query entries.
 */
typedef struct qmgr_query_table QMGR_QUERY_TABLE;
struct qmgr_query_table
{
  QMGR_TRAN_ENTRY *tran_entries_p;	/* list of transaction entries */
  int num_trans;		/* size of trans_ind[] */

  /* allocation structure resource */
  OID_BLOCK_LIST *free_oid_block_list_p;	/* free OID block list */

  /* temp file free list info */
  QMGR_TEMP_FILE_LIST temp_file_list[QMGR_NUM_TEMP_FILE_LISTS];
};

QMGR_QUERY_TABLE qmgr_Query_table = { NULL, 0, NULL,
  {{PTHREAD_MUTEX_INITIALIZER, NULL, 0}, {PTHREAD_MUTEX_INITIALIZER, NULL, 0}}
};

#if !defined(SERVER_MODE)
static struct drand48_data qmgr_rand_buf;
#endif

static QMGR_PAGE_TYPE qmgr_get_page_type (PAGE_PTR page_p, QMGR_TEMP_FILE * temp_file_p);
static bool qmgr_is_allowed_result_cache (QUERY_FLAG flag);
static bool qmgr_can_get_from_cache (QUERY_FLAG flag);
static bool qmgr_can_get_result_from_cache (QUERY_FLAG flag);
static void qmgr_put_page_header (PAGE_PTR page_p, QFILE_PAGE_HEADER * header_p);

static QMGR_QUERY_ENTRY *qmgr_allocate_query_entry (THREAD_ENTRY * thread_p, QMGR_TRAN_ENTRY * tran_entry_p);
static void qmgr_free_query_entry (THREAD_ENTRY * thread_p, QMGR_TRAN_ENTRY * tran_entry_p, QMGR_QUERY_ENTRY * q_ptr);
static void qmgr_deallocate_query_entries (QMGR_QUERY_ENTRY * q_ptr);
static void qmgr_deallocate_oid_blocks (OID_BLOCK_LIST * oid_block);
static void qmgr_add_query_entry (THREAD_ENTRY * thread_p, QMGR_QUERY_ENTRY * q_ptr, int trans_ind);
static QMGR_QUERY_ENTRY *qmgr_find_query_entry (QMGR_QUERY_ENTRY * query_list_p, QUERY_ID query_id);
static void qmgr_delete_query_entry (THREAD_ENTRY * thread_p, QUERY_ID query_id, int trans_ind);
static void qmgr_free_tran_entries (void);

static bool qmgr_record_modified_classes (THREAD_ENTRY * thread_p, int tran_index, QMGR_TRAN_ENTRY * tran_entry_p);
static void qmgr_clear_relative_cache_entries (THREAD_ENTRY * thread_p, QMGR_TRAN_ENTRY * tran_entry_p);
static OID_BLOCK_LIST *qmgr_allocate_oid_block (THREAD_ENTRY * thread_p);
static void qmgr_free_oid_block (THREAD_ENTRY * thread_p, OID_BLOCK_LIST * oid_block);
static int qmgr_init_external_file_page (THREAD_ENTRY * thread_p, PAGE_PTR page, void *args);
static PAGE_PTR qmgr_get_external_file_page (THREAD_ENTRY * thread_p, VPID * vpid, QMGR_TEMP_FILE * vfid);
static int qmgr_free_query_temp_file_helper (THREAD_ENTRY * thread_p, QMGR_QUERY_ENTRY * query_p);
static int qmgr_free_query_temp_file (THREAD_ENTRY * thread_p, QMGR_QUERY_ENTRY * qptr, int tran_idx);
static QMGR_TEMP_FILE *qmgr_allocate_tempfile_with_buffer (int num_buffer_pages);

#if defined (SERVER_MODE)
static XASL_NODE *qmgr_find_leaf (XASL_NODE * xasl);
static QFILE_LIST_ID *qmgr_process_query (THREAD_ENTRY * thread_p, XASL_NODE * xasl_tree, char *xasl_stream,
					  int xasl_stream_size, int dbval_count, const DB_VALUE * dbvals_p,
					  QUERY_FLAG flag, QMGR_QUERY_ENTRY * query_p, QMGR_TRAN_ENTRY * tran_entry_p);
static void qmgr_get_query_exec_info (int tran_index, QMGR_OUTER_QUERY_EXEC_INFO * outer_info);
static void qmgr_reset_query_exec_info (int tran_index, const QMGR_OUTER_QUERY_EXEC_INFO * outer_info);
static void qmgr_deallocate_dblink_rewind_entries (DBLINK_REWIND_CONN * rewind_p);
static bool qmgr_has_query_in_progress (const QMGR_TRAN_ENTRY * tran_entry_p);
static bool qmgr_is_list_cache_entry_held_by_other_query (QMGR_TRAN_ENTRY * tran_entry_p,
							  const QMGR_QUERY_ENTRY * query_p,
							  const QFILE_LIST_CACHE_ENTRY * list_ent);
static void qmgr_set_query_exec_info_to_tdes (int tran_index, int query_timeout, const XASL_ID * xasl_id);
#endif

static void qmgr_initialize_temp_file_list (QMGR_TEMP_FILE_LIST * temp_file_list_p,
					    QMGR_TEMP_FILE_MEMBUF_TYPE membuf_type);
static void qmgr_finalize_temp_file_list (QMGR_TEMP_FILE_LIST * temp_file_list_p);
static QMGR_TEMP_FILE *qmgr_get_temp_file_from_list (QMGR_TEMP_FILE_LIST * temp_file_list_p);
static void qmgr_put_temp_file_into_list (QMGR_TEMP_FILE * temp_file_p);

#if defined (SERVER_MODE)
static void qmgr_keep_bind_values_for_logs (THREAD_ENTRY * thread_p, int count, const DB_VALUE * vals, const char *data,
					    const int *ends);
#endif
static QFILE_LIST_ID *qmgr_execute_query_internal (THREAD_ENTRY * thread_p, const XASL_ID * xasl_id_p,
						   QUERY_ID * query_id_p, int dbval_count, void *dbval_p,
						   QUERY_FLAG * flag_p, CACHE_TIME * client_cache_time_p,
						   CACHE_TIME * server_cache_time_p, int query_timeout,
						   xasl_cache_ent ** ret_cache_entry_p,
						   XASL_CACHE_ENTRY * fixed_entry_p, XASL_CLONE * fixed_clone_p);

/*
 * qmgr_get_page_type () -
 *
 *   return: QMGR_PAGE_TYPE
 *
 *   page_p(in):
 *   temp_file_p(in):
 */
static QMGR_PAGE_TYPE
qmgr_get_page_type (PAGE_PTR page_p, QMGR_TEMP_FILE * temp_file_p)
{
  PAGE_PTR begin_page = NULL, end_page = NULL;

  if (temp_file_p != NULL && temp_file_p->membuf_last >= 0 && temp_file_p->membuf && page_p >= temp_file_p->membuf[0]
      && page_p <= temp_file_p->membuf[temp_file_p->membuf_last])
    {
      return QMGR_MEMBUF_PAGE;
    }

  begin_page = (PAGE_PTR) ((PAGE_PTR) temp_file_p->membuf
			   + DB_ALIGN (sizeof (PAGE_PTR) * temp_file_p->membuf_npages, MAX_ALIGNMENT));
  end_page = begin_page + temp_file_p->membuf_npages * DB_PAGESIZE;
  if (begin_page <= page_p && page_p <= end_page)
    {
      /* defense code */
      assert (false);
      return QMGR_UNKNOWN_PAGE;
    }

  return QMGR_TEMP_FILE_PAGE;
}

bool
qmgr_is_allowed_result_cache (QUERY_FLAG flag)
{
  static int query_cache_mode = prm_get_integer_value (PRM_ID_LIST_QUERY_CACHE_MODE);

  if (QFILE_IS_LIST_CACHE_DISABLED)
    {
      return false;
    }

  if (query_cache_mode == QFILE_LIST_QUERY_CACHE_MODE_OFF
      || query_cache_mode == QFILE_LIST_QUERY_CACHE_MODE_SELECTIVELY_OFF
      || (query_cache_mode == QFILE_LIST_QUERY_CACHE_MODE_SELECTIVELY_ON && !(flag & RESULT_CACHE_REQUIRED)))
    {
      return false;
    }

  return true;
}

static void
qmgr_put_page_header (PAGE_PTR page_p, QFILE_PAGE_HEADER * header_p)
{
  OR_PUT_INT ((page_p) + QFILE_TUPLE_COUNT_OFFSET, (header_p)->pg_tplcnt);
  OR_PUT_INT ((page_p) + QFILE_PREV_PAGE_ID_OFFSET, (header_p)->prev_pgid);
  OR_PUT_INT ((page_p) + QFILE_NEXT_PAGE_ID_OFFSET, (header_p)->next_pgid);
  OR_PUT_INT ((page_p) + QFILE_LAST_TUPLE_OFFSET, (header_p)->lasttpl_off);
  OR_PUT_INT ((page_p) + QFILE_OVERFLOW_PAGE_ID_OFFSET, (header_p)->ovfl_pgid);
  OR_PUT_SHORT ((page_p) + QFILE_PREV_VOL_ID_OFFSET, (header_p)->prev_volid);
  OR_PUT_SHORT ((page_p) + QFILE_NEXT_VOL_ID_OFFSET, (header_p)->next_volid);
  OR_PUT_SHORT ((page_p) + QFILE_OVERFLOW_VOL_ID_OFFSET, (header_p)->ovfl_volid);
#if !defined(NDEBUG)
  /* suppress valgrind UMW error */
  memset (page_p + QFILE_RESERVED_OFFSET, 0, QFILE_PAGE_HEADER_SIZE - QFILE_RESERVED_OFFSET);
#endif
}

static void
qmgr_mark_query_as_completed (QMGR_QUERY_ENTRY * query_p)
{
  query_p->query_status = QUERY_COMPLETED;
}

/*
 * qmgr_allocate_query_entry () -
 *   return: QMGR_QUERY_ENTRY * or NULL
 *
 * Note: Allocate a query_entry structure from the free
 * list of query_entry structures if any, or by malloc to allocate a new
 * a structure.
 */
static QMGR_QUERY_ENTRY *
qmgr_allocate_query_entry (THREAD_ENTRY * thread_p, QMGR_TRAN_ENTRY * tran_entry_p)
{
  QMGR_QUERY_ENTRY *query_p;
  QUERY_ID hint_query_id;
  int i;
  bool usable = false;

  static int prm_max_entry = prm_get_integer_value (PRM_ID_QMGR_MAX_QUERY_PER_TRAN);

  /*
   * The maximum number of query entries is increased by 1.5 times
   * to reflect internal queries such as authorization checks.
   */
  static int max_query_entry = prm_max_entry + ((prm_max_entry < 2) ? 1 : prm_max_entry / 2);
  pthread_mutex_lock (&tran_entry_p->mutex);
  query_p = tran_entry_p->free_query_entry_list_p;

  if (query_p)
    {
      tran_entry_p->free_query_entry_list_p = query_p->next;
      pthread_mutex_unlock (&tran_entry_p->mutex);
      query_p->alloc_no++;
    }
  else
    {
      pthread_mutex_unlock (&tran_entry_p->mutex);
      if (max_query_entry <= tran_entry_p->num_query_entries)
	{
	  return NULL;
	}
      else
	{
	  query_p = (QMGR_QUERY_ENTRY *) malloc (sizeof (QMGR_QUERY_ENTRY));
	  if (query_p == NULL)
	    {
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (QMGR_QUERY_ENTRY));
	      return NULL;
	    }

	  query_p->list_id = NULL;
	  query_p->alloc_no = 1;

	  tran_entry_p->num_query_entries++;
	}
    }

  /* assign query id */
  hint_query_id = 0;
  for (i = 0; i < max_query_entry; i++)
    {
      if (tran_entry_p->query_id_generator >= SHRT_MAX - 2)	/* overflow happened */
	{
	  tran_entry_p->query_id_generator = 0;
	}
      query_p->query_id = ++tran_entry_p->query_id_generator;

      usable = session_is_queryid_idle (thread_p, query_p->query_id, &hint_query_id);
      if (usable == true)
	{
	  /* it is usable */
	  break;
	}

      if (i == 0)
	{
	  /* optimization: The second try uses the current max query_id as hint.
	   * This may help us to quickly locate an available id.
	   */
	  assert (hint_query_id != 0);
	  tran_entry_p->query_id_generator = (int) hint_query_id;
	}
    }
  assert (usable == true);

  /* initialize per query temp file VFID structure */
  query_p->next = NULL;
  query_p->temp_vfid = NULL;
  query_p->num_tmp = 0;
  query_p->total_count = 0;
  XASL_ID_SET_NULL (&query_p->xasl_id);
  query_p->xasl_ent = NULL;
  query_p->list_id = NULL;
  query_p->list_ent = NULL;
  query_p->errid = NO_ERROR;
  query_p->er_msg = NULL;
  query_p->query_flag = 0;
  query_p->is_holdable = false;
  query_p->includes_tde_class = false;
  query_p->xasl_unpack_info = NULL;
#if defined (SERVER_MODE)
  {
    SESSION_ID sid = DB_EMPTY_SESSION;
    (void) session_get_session_id (thread_p, &sid);
    query_p->qctx = rtmem_qctx_create_with_session_account (LOG_FIND_THREAD_TRAN_INDEX (thread_p), sid);
  }
#else
  query_p->qctx = rtmem_qctx_create_with_account (LOG_FIND_THREAD_TRAN_INDEX (thread_p));
#endif
  if (query_p->qctx == NULL)
    {
      qmgr_free_query_entry (thread_p, tran_entry_p, query_p);
      return NULL;
    }

#if defined (NDEBUG)
  /* just a safe guard for a release build. I don't expect it will be hit. */
  if (usable == false)
    {
      qmgr_free_query_entry (thread_p, tran_entry_p, query_p);
      return NULL;
    }
#endif /* NDEBUG */

  return query_p;
}

/*
 * qmgr_free_query_entry () -
 *   return:
 *   q_ptr(in)  : Query entry structure to be freed
 *
 * Note: Free the query_entry structure by putting it to the free
 * query_entry structure list if there are not many in the list,
 * or by calling db_free.
 */
static void
qmgr_free_query_entry (THREAD_ENTRY * thread_p, QMGR_TRAN_ENTRY * tran_entry_p, QMGR_QUERY_ENTRY * query_p)
{
#if defined (SERVER_MODE)
  if (query_p->er_msg)
    {
      free_and_init (query_p->er_msg);
    }
#endif

  if (query_p->list_id)
    {
      QFILE_FREE_AND_INIT_LIST_ID (query_p->list_id);
    }

  if (query_p->qctx != NULL)
    {
      bool abnormal = (query_p->errid != NO_ERROR) || (query_p->query_status != QUERY_COMPLETED);
      rtmem_qctx_destroy (query_p->qctx, abnormal);
      query_p->qctx = NULL;
    }

  query_p->next = NULL;

  pthread_mutex_lock (&tran_entry_p->mutex);
  query_p->next = tran_entry_p->free_query_entry_list_p;
  tran_entry_p->free_query_entry_list_p = query_p;
  pthread_mutex_unlock (&tran_entry_p->mutex);
}

/*
 * qmgr_deallocate_oid_blocks () -
 *   return:
 *   oid_blocks(in)  : oid_block pointer
 *
 * Note: Free the area allocated for the oid_blocks
 */
static void
qmgr_deallocate_oid_blocks (OID_BLOCK_LIST * oid_block)
{
  OID_BLOCK_LIST *oid;

  while (oid_block)
    {
      oid = oid_block;
      oid_block = oid_block->next;

      free (oid);
    }
}

/*
 * qmgr_deallocate_query_entries () -
 *   return:
 *   q_ptr(in)  : Query Entry Pointer
 *
 * Note: Free the area allocated for the query entry list
 */
static void
qmgr_deallocate_query_entries (QMGR_QUERY_ENTRY * query_p)
{
  QMGR_QUERY_ENTRY *p;

  while (query_p)
    {
      p = query_p;
      query_p = query_p->next;

#if defined (SERVER_MODE)
      if (p->er_msg)
	{
	  free_and_init (p->er_msg);
	}
#endif

      if (p->list_id)
	{
	  QFILE_FREE_AND_INIT_LIST_ID (p->list_id);
	}

      if (p->qctx != NULL)
	{
	  rtmem_qctx_destroy (p->qctx, true);
	  p->qctx = NULL;
	}

      free_and_init (p);
    }
}

/*
 * qmgr_deallocate_dblink_entries () -
 *   return:
 *   dblink_p(in)  : dblink entry pointer
 *
 * Note: Free the area allocated for the dblink entry list
 */
static void
qmgr_deallocate_dblink_entries (DBLINK_CONN_ENTRY * dblink_p)
{
  DBLINK_CONN_ENTRY *p;

  while (dblink_p)
    {
      p = dblink_p;
      dblink_p = dblink_p->next;
      dblink_free_conn_entry (p);
    }
}

/*
 * qmgr_deallocate_dblink_rewind_entries () - free the entries of a cursor rewind connection list
 *   return: void
 *   rewind_p(in): the list
 */
static void
qmgr_deallocate_dblink_rewind_entries (DBLINK_REWIND_CONN * rewind_p)
{
  DBLINK_REWIND_CONN *p;

  while (rewind_p)
    {
      p = rewind_p;
      rewind_p = rewind_p->next;
      free (p);
    }
}

/*
 * qmgr_add_query_entry () -
 *   return:
 *   q_ptr(in)  : Query Entry Pointer
 *   trans_ind(in)      : this transaction index
 *
 * Note: Add the given query entry to the list of query entries for the
 * current transaction.
 */
static void
qmgr_add_query_entry (THREAD_ENTRY * thread_p, QMGR_QUERY_ENTRY * query_p, int tran_index)
{
  QMGR_TRAN_ENTRY *tran_entry_p;

  if (tran_index == NULL_TRAN_INDEX)
    {
      tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
    }
  tran_entry_p = &qmgr_Query_table.tran_entries_p[tran_index];

  pthread_mutex_lock (&tran_entry_p->mutex);

  if (tran_entry_p->trans_stat == QMGR_TRAN_NULL || tran_entry_p->trans_stat == QMGR_TRAN_TERMINATED)
    {
      tran_entry_p->trans_stat = QMGR_TRAN_RUNNING;
      tran_entry_p->query_entry_list_p = query_p;
    }
  else
    {
      query_p->next = tran_entry_p->query_entry_list_p;
      tran_entry_p->query_entry_list_p = query_p;
    }

  pthread_mutex_unlock (&tran_entry_p->mutex);
}

static QMGR_QUERY_ENTRY *
qmgr_find_query_entry (QMGR_QUERY_ENTRY * query_list_p, QUERY_ID query_id)
{
  QMGR_QUERY_ENTRY *query_p;

  query_p = query_list_p;
  while (query_p && query_p->query_id != query_id)
    {
      query_p = query_p->next;
    }

  return query_p;
}

/*
 * qmgr_get_query_entry () -
 *   return: QMGR_QUERY_ENTRY *
 *   query_id(in)       : query identifier
 *   trans_ind(in)      : this transaction index(NULL_TRAN_INDEX for unknown)
 *
 * Note: Return the query entry pointer for the given query identifier
 * or NULL if the query entry is not found.
 */
QMGR_QUERY_ENTRY *
qmgr_get_query_entry (THREAD_ENTRY * thread_p, QUERY_ID query_id, int tran_index)
{
  QMGR_QUERY_ENTRY *query_p = NULL;
  QMGR_TRAN_ENTRY *tran_entry_p;

  /*
   * The code for finding the query_entry pointer is in-lined in
   * xqmgr_end_query and qmgr_is_query_interrupted to avoid calling this function.
   */

  if (qmgr_Query_table.tran_entries_p == NULL)
    {
      return query_p;
    }

  if (tran_index == NULL_TRAN_INDEX)
    {
      tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
    }

  tran_entry_p = &qmgr_Query_table.tran_entries_p[tran_index];

  pthread_mutex_lock (&tran_entry_p->mutex);
  query_p = qmgr_find_query_entry (tran_entry_p->query_entry_list_p, query_id);
  pthread_mutex_unlock (&tran_entry_p->mutex);
  if (query_p != NULL)
    {
      return query_p;
    }

  /* Maybe it is a holdable result and we'll find it in the session state object. In order to be able to use this
   * result, we need to create a new entry for this query in the transaction query entries and copy result information
   * from the session. */
  query_p = qmgr_allocate_query_entry (thread_p, tran_entry_p);
  if (query_p == NULL)
    {
      return NULL;
    }

  query_p->query_id = query_id;
  if (xsession_load_query_entry_info (thread_p, query_p) != NO_ERROR)
    {
      qmgr_free_query_entry (thread_p, tran_entry_p, query_p);
      query_p = NULL;
      return NULL;
    }

  /* add it to this transaction also */
  qmgr_add_query_entry (thread_p, query_p, tran_index);

  return query_p;
}

/*
 * qmgr_delete_query_entry () -
 *   return:
 *   query_id(in)       : query identifier
 *   trans_ind(in)      : this transaction index(NULL_TRAN_INDEX for unknown)
 *
 * Note: Delete the query entry for the given query identifier from the
 * query entry list for the current transaction.
 */
static void
qmgr_delete_query_entry (THREAD_ENTRY * thread_p, QUERY_ID query_id, int tran_index)
{
  QMGR_QUERY_ENTRY *query_p = NULL, *prev_query_p = NULL;
  QMGR_TRAN_ENTRY *tran_entry_p;

  if (qmgr_Query_table.tran_entries_p == NULL)
    {
      return;
    }

  if (tran_index == NULL_TRAN_INDEX)
    {
      tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
    }

  tran_entry_p = &qmgr_Query_table.tran_entries_p[tran_index];

  pthread_mutex_lock (&tran_entry_p->mutex);

  prev_query_p = NULL;
  query_p = tran_entry_p->query_entry_list_p;

  while (query_p && query_p->query_id != query_id)
    {
      prev_query_p = query_p;
      query_p = query_p->next;
    }

  if (query_p == NULL)
    {
      pthread_mutex_unlock (&tran_entry_p->mutex);
      return;
    }

  if (prev_query_p == NULL)
    {
      /* entry is the first entry */
      tran_entry_p->query_entry_list_p = query_p->next;

      if (tran_entry_p->query_entry_list_p == NULL)
	{
	  tran_entry_p->trans_stat = QMGR_TRAN_TERMINATED;
	}
    }
  else
    {
      prev_query_p->next = query_p->next;
    }

  pthread_mutex_unlock (&tran_entry_p->mutex);

  qmgr_free_query_entry (thread_p, tran_entry_p, query_p);
}

/*
 * qmgr_is_list_cache_entry_held_by_other_query () - check whether a query entry of the transaction other than
 *						      the given one still holds the list cache entry
 *   return: true if another query entry holds list_ent
 *   tran_entry_p(in): transaction entry
 *   query_p(in): query entry to leave out (may be NULL)
 *   list_ent(in): list cache entry
 *
 * Note: A list cache entry records its users per transaction, but every query entry that took a cached result holds
 *       its own pointer to the entry. The transaction ends its use of the entry only with the last query entry
 *       that holds it; ending it earlier can delete the entry under the other query entries.
 */
static bool
qmgr_is_list_cache_entry_held_by_other_query (QMGR_TRAN_ENTRY * tran_entry_p, const QMGR_QUERY_ENTRY * query_p,
					      const QFILE_LIST_CACHE_ENTRY * list_ent)
{
  QMGR_QUERY_ENTRY *other_p;
  bool is_held = false;

  pthread_mutex_lock (&tran_entry_p->mutex);
  for (other_p = tran_entry_p->query_entry_list_p; other_p != NULL; other_p = other_p->next)
    {
      if (other_p != query_p && other_p->xasl_ent != NULL && other_p->list_ent == list_ent)
	{
	  is_held = true;
	  break;
	}
    }
  pthread_mutex_unlock (&tran_entry_p->mutex);

  return is_held;
}

/*
 * qmgr_forget_list_cache_entry () - make the query entries of the current transaction forget a list cache entry
 *   return: void
 *   list_ent(in): list cache entry
 *
 * Note: Called by the result cache invalidation, which drops the current transaction from the users of the entry
 *       and may delete the entry. The query entries of the transaction must not end the use of the entry again.
 *       Must be called within CSECT_QPROC_LIST_CACHE.
 */
void
qmgr_forget_list_cache_entry (THREAD_ENTRY * thread_p, const QFILE_LIST_CACHE_ENTRY * list_ent)
{
  QMGR_TRAN_ENTRY *tran_entry_p;
  QMGR_QUERY_ENTRY *query_p;
  int tran_index;

  if (qmgr_Query_table.tran_entries_p == NULL || list_ent == NULL)
    {
      return;
    }

  tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
  if (tran_index < 0 || tran_index >= qmgr_Query_table.num_trans)
    {
      return;
    }

  tran_entry_p = &qmgr_Query_table.tran_entries_p[tran_index];

  pthread_mutex_lock (&tran_entry_p->mutex);
  for (query_p = tran_entry_p->query_entry_list_p; query_p != NULL; query_p = query_p->next)
    {
      if (query_p->list_ent == list_ent)
	{
	  query_p->list_ent = NULL;
	}
    }
  pthread_mutex_unlock (&tran_entry_p->mutex);
}

static void
qmgr_initialize_tran_entry (QMGR_TRAN_ENTRY * tran_entry_p)
{
  tran_entry_p->trans_stat = QMGR_TRAN_NULL;
  tran_entry_p->query_id_generator = 0;
  tran_entry_p->num_query_entries = 0;
  tran_entry_p->query_entry_list_p = NULL;
  tran_entry_p->free_query_entry_list_p = NULL;
  tran_entry_p->dblink_entry = NULL;
  tran_entry_p->dblink_rewind_entry = NULL;
  tran_entry_p->modified_classes_p = NULL;
  tran_entry_p->is_dblink_autocommit = true;
  tran_entry_p->is_dblink_sink_aborted = false;
  tran_entry_p->dblink_request_conn = -1;
  tran_entry_p->is_dblink_request_cancelled = false;
  tran_entry_p->is_dblink_unresponsive = false;
  tran_entry_p->is_dblink_killed = false;
  pthread_mutex_init (&tran_entry_p->mutex, NULL);
}

/*
 * qmgr_allocate_tran_entries () -
 *   return: int (NO_ERROR or ER_FAILED)
 *   num_new_entries(in)      : Number of transactions
 *
 * Note: Allocates(Reallocates) the area pointed by the query manager
 * transaction index pointer
 */
int
qmgr_allocate_tran_entries (THREAD_ENTRY * thread_p, int num_new_entries)
{
  QMGR_TRAN_ENTRY *tran_entry_p;
  int i, num_current_entries;
  size_t tran_entry_size;

#if defined (SERVER_MODE)
  num_new_entries = MAX (num_new_entries, MAX_NTRANS);
#endif

  /* enter critical section, this prevents another to perform malloc/init */
  if (csect_enter (thread_p, CSECT_QPROC_QUERY_TABLE, INF_WAIT) != NO_ERROR)
    {
      return ER_FAILED;
    }

  num_current_entries = qmgr_Query_table.num_trans;

  if (num_new_entries <= num_current_entries)
    {
      /* enough */
      csect_exit (thread_p, CSECT_QPROC_QUERY_TABLE);
      return NO_ERROR;
    }

  tran_entry_size = num_new_entries * sizeof (QMGR_TRAN_ENTRY);
  if (qmgr_Query_table.tran_entries_p == NULL)
    {
      qmgr_Query_table.tran_entries_p = (QMGR_TRAN_ENTRY *) malloc (tran_entry_size);
    }
  else
    {
      qmgr_Query_table.tran_entries_p = (QMGR_TRAN_ENTRY *) realloc (qmgr_Query_table.tran_entries_p, tran_entry_size);
    }

  if (qmgr_Query_table.tran_entries_p == NULL)
    {
      csect_exit (thread_p, CSECT_QPROC_QUERY_TABLE);

      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, tran_entry_size);
      return ER_FAILED;
    }

  /* initialize newly allocated areas */
  tran_entry_p = (QMGR_TRAN_ENTRY *) qmgr_Query_table.tran_entries_p + num_current_entries;
  for (i = qmgr_Query_table.num_trans; i < num_new_entries; i++, tran_entry_p++)
    {
      qmgr_initialize_tran_entry (tran_entry_p);
    }

  qmgr_Query_table.num_trans = num_new_entries;

  csect_exit (thread_p, CSECT_QPROC_QUERY_TABLE);

  return NO_ERROR;
}

/*
 * qmgr_free_tran_entries () -
 *   return:
 *
 * Note: frees the area pointed by the query manager transaction index pointer.
 */
static void
qmgr_free_tran_entries (void)
{
  QMGR_TRAN_ENTRY *tran_entry_p;
  int i;

  if (qmgr_Query_table.tran_entries_p == NULL)
    {
      return;
    }

  tran_entry_p = qmgr_Query_table.tran_entries_p;
  for (i = 0; i < qmgr_Query_table.num_trans; i++)
    {
      qmgr_deallocate_query_entries (tran_entry_p->query_entry_list_p);
      qmgr_deallocate_query_entries (tran_entry_p->free_query_entry_list_p);
      qmgr_deallocate_oid_blocks (tran_entry_p->modified_classes_p);
      qmgr_deallocate_dblink_entries (tran_entry_p->dblink_entry);
      qmgr_deallocate_dblink_rewind_entries (tran_entry_p->dblink_rewind_entry);

      pthread_mutex_destroy (&tran_entry_p->mutex);

      tran_entry_p++;
    }

  free_and_init (qmgr_Query_table.tran_entries_p);
  qmgr_Query_table.num_trans = 0;
}

#if defined (CUBRID_DEBUG)
static const char *
qmgr_get_tran_status_string (QMGR_TRAN_STATUS stat)
{
  switch (stat)
    {
    case QMGR_TRAN_NULL:
      return "QMGR_TRAN_NULL";
    case QMGR_TRAN_RUNNING:
      return "QMGR_TRAN_NULL";
    case QMGR_TRAN_DELAYED_START:
      return "QMGR_TRAN_DELAYED_START";
    case QMGR_TRAN_WAITING:
      return "QMGR_TRAN_WAITING";
    case QMGR_TRAN_RESUME_TO_DEALLOCATE:
      return "QMGR_TRAN_RESUME_TO_DEALLOCATE";
    case QMGR_TRAN_RESUME_DUE_DEADLOCK:
      return "QMGR_TRAN_RESUME_DUE_DEADLOCK";
    case QMGR_TRAN_TERMINATED:
      return "QMGR_TRAN_TERMINATED";
    default:
      return "QMGR_UNKNOWN";
    }
}

static void
qmgr_dump_query_entry (QMGR_QUERY_ENTRY * query_p)
{
  QMGR_TEMP_FILE *temp_vfid_p;
  QFILE_LIST_ID *list_id_p;
  int i;

  fprintf (stdout, "\t\tQuery Entry Structures:\n");
  fprintf (stdout, "\t\tquery_id: %lld\n", (long long) query_p->query_id);
  fprintf (stdout, "\t\txasl_id: {{%08x | %08x | %08x | %08x | %08x}, {%d sec %d usec}}\n",
	   SHA1_AS_ARGS (&query_p->xasl_id.sha1), CACHE_TIME_AS_ARGS (&query_p->xasl_id.time_stored));
  fprintf (stdout, "\t\tlist_id: %p\n", (void *) query_p->list_id);

  if (query_p->list_id)
    {
      list_id_p = query_p->list_id;
      fprintf (stdout,
	       "\t\t{type_list: {%d, %p}, tuple_cnt: %lld, page_cnt: %d,\n"
	       "\t first_vpid: {%d, %d}, last_vpid: {%d, %d},\n"
	       "\t last_pgptr: %p, last_offset: %d, lasttpl_len: %d}\n", list_id_p->type_list.type_cnt,
	       (void *) list_id_p->type_list.domp, (long long) list_id_p->tuple_cnt, list_id_p->page_cnt,
	       list_id_p->first_vpid.pageid, list_id_p->first_vpid.volid, list_id_p->last_vpid.pageid,
	       list_id_p->last_vpid.volid, list_id_p->last_pgptr, list_id_p->last_offset, list_id_p->lasttpl_len);
    }

  if (query_p->temp_vfid)
    {
      temp_vfid_p = query_p->temp_vfid;

      do
	{
	  fprintf (stdout, "\t\tfile_vfid: %p\n", (void *) &temp_vfid_p);

	  temp_vfid_p = temp_vfid_p->next;
	}
      while (temp_vfid_p != query_p->temp_vfid);
    }

  fprintf (stdout, "\t\tnext: %p\n\n", (void *) query_p->next);
}

/*
 * qmgr_dump () -
 *   return:
 *
 * Note: Dump query manager table for debugging purposes.
 */
void
qmgr_dump (void)
{
  QMGR_TRAN_ENTRY *tran_entry_p;
  QMGR_QUERY_ENTRY *query_p;
  int waiting_count, running_count;
  int i;

  /* Get statistics from query manager table */
  waiting_count = running_count = 0;

  tran_entry_p = qmgr_Query_table.tran_entries_p;
  for (i = 0; i < qmgr_Query_table.num_trans; i++)
    {
      if (tran_entry_p->trans_stat == QMGR_TRAN_WAITING)
	{
	  waiting_count++;
	}
      else if (tran_entry_p->trans_stat == QMGR_TRAN_RUNNING)
	{
	  running_count++;
	}

      tran_entry_p++;
    }

  fprintf (stdout, "\n\tQUERY MANAGER TRANSACTION STRUCTURES: \n");
  fprintf (stdout, "\t===================================== \n");
  fprintf (stdout, "\tTrans_cnt: %d\n", qmgr_Query_table.num_trans);
  fprintf (stdout, "\tWait_trans_cnt: %d\n", waiting_count);
  fprintf (stdout, "\tRun_trans_cnt: %d\n", running_count);
  fprintf (stdout, "\n\tTransaction index array: \n");
  fprintf (stdout, "\t------------------------ \n");

  tran_entry_p = qmgr_Query_table.tran_entries_p;
  for (i = 0; i < qmgr_Query_table.num_trans; i++)
    {
      fprintf (stdout, "\tTrans_ind: %d\n", i);
      fprintf (stdout, "\tTrans_stat: %s\n", qmgr_get_tran_status_string (tran_entry_p->trans_stat));

      fprintf (stdout, "\tTrans_query_entries:\n");

      for (query_p = tran_entry_p->query_entry_list_p; query_p; query_p = query_p->next)
	{
	  qmgr_dump_query_entry (query_p);
	}

      fprintf (stdout, "\t------------------------ \n");
      tran_entry_p++;
    }
}
#endif

/*
 * qmgr_initialize () -
 *   return: int (NO_ERROR or ER_FAILED)
 *
 * Note: Initializes the query manager and the query file manager
 * global variables.
 */
int
qmgr_initialize (THREAD_ENTRY * thread_p)
{
  int total_tran_indices;
#if !defined(SERVER_MODE)
  struct timeval t;
#endif

  if (csect_enter (thread_p, CSECT_QPROC_QUERY_TABLE, INF_WAIT) != NO_ERROR)
    {
      return ER_FAILED;
    }

  if (qmgr_Query_table.tran_entries_p == NULL)
    {
      total_tran_indices = logtb_get_number_of_total_tran_indices ();
      if (qmgr_allocate_tran_entries (thread_p, total_tran_indices) != NO_ERROR)
	{
	  csect_exit (thread_p, CSECT_QPROC_QUERY_TABLE);
	  return ER_FAILED;
	}
    }

  if (qmgr_Query_table.temp_file_list[TEMP_FILE_MEMBUF_NORMAL].list != NULL)
    {
      qmgr_finalize_temp_file_list (&qmgr_Query_table.temp_file_list[TEMP_FILE_MEMBUF_NORMAL]);
    }
  qmgr_initialize_temp_file_list (&qmgr_Query_table.temp_file_list[TEMP_FILE_MEMBUF_NORMAL], TEMP_FILE_MEMBUF_NORMAL);

  if (qmgr_Query_table.temp_file_list[TEMP_FILE_MEMBUF_KEY_BUFFER].list != NULL)
    {
      qmgr_finalize_temp_file_list (&qmgr_Query_table.temp_file_list[TEMP_FILE_MEMBUF_KEY_BUFFER]);
    }
  qmgr_initialize_temp_file_list (&qmgr_Query_table.temp_file_list[TEMP_FILE_MEMBUF_KEY_BUFFER],
				  TEMP_FILE_MEMBUF_KEY_BUFFER);

  csect_exit (thread_p, CSECT_QPROC_QUERY_TABLE);

  qfile_initialize ();

  srand48 ((long) time (NULL));

#if !defined(SERVER_MODE)
  gettimeofday (&t, NULL);
  srand48_r ((long) t.tv_usec, &qmgr_rand_buf);
#endif

  return scan_initialize ();
}

/*
 * qmgr_finalize () -
 *   return:
 *
 * Note: Finalizes the query manager functioning by deallocating the
 * memory area pointed by transaction index list pointer.
 */
void
qmgr_finalize (THREAD_ENTRY * thread_p)
{
  int i;

  scan_finalize ();
  qfile_finalize ();

  if (csect_enter (thread_p, CSECT_QPROC_QUERY_TABLE, INF_WAIT) != NO_ERROR)
    {
      return;
    }

  qmgr_free_tran_entries ();

  assert (qmgr_Query_table.tran_entries_p == NULL && qmgr_Query_table.num_trans == 0);

  for (i = 0; i < QMGR_NUM_TEMP_FILE_LISTS; i++)
    {
      qmgr_finalize_temp_file_list (&qmgr_Query_table.temp_file_list[i]);
    }

  csect_exit (thread_p, CSECT_QPROC_QUERY_TABLE);
}

/*
 * xqmgr_prepare_query () - Prepares a query for later (and repetitive) execution
 *   return	     : Error code.
 *   thread_p (in)   : thread entry.
 *   context (in)    : query string; used for hash key of the XASL cache
 *   stream (in/out) : XASL stream, size, xasl_id & xasl_header info; set to NULL if you want to look up the XASL cache
 *
 * Note: Store the given XASL stream into the XASL file and return its file id.
 * The XASL file is a temporay file, ..
 * If NULL is given as the input argument xasl_stream, this function will look up the XASL cache,
 * and return the cached XASL file id if found. If not found, NULL will be returned.
 */
int
xqmgr_prepare_query (THREAD_ENTRY * thread_p, COMPILE_CONTEXT * context, xasl_stream * stream)
{
  XASL_CACHE_ENTRY *cache_entry_p = NULL;
  char *p;
  int header_size;
  int i;
  OID creator_oid, *class_oid_list_p = NULL;
  int n_oid_list, *tcard_list_p = NULL;
  int *class_locks = NULL;
  int dbval_cnt;
  int error_code = NO_ERROR;
  xasl_cache_rt_check_result recompile_due_to_threshold = XASL_CACHE_RECOMPILE_NOT_NEEDED;

  /* If xasl_stream is NULL, it means that the client requested looking up the XASL cache to know there's a reusable
   * execution plan (XASL) for this query. The XASL is stored as a file so that the XASL file id (XASL_ID) will be
   * returned if found in the cache.
   */

  if (stream->buffer == NULL && context->recompile_xasl)
    {
      /* Recompile requested by no xasl_stream is provided. */
      assert_release (false);
      return ER_FAILED;
    }

  XASL_ID_SET_NULL (stream->xasl_id);
  if (!context->recompile_xasl)
    {
      error_code =
	xcache_find_sha1 (thread_p, &context->sha1, XASL_CACHE_SEARCH_FOR_PREPARE, &cache_entry_p,
			  &recompile_due_to_threshold);
      if (error_code != NO_ERROR)
	{
	  ASSERT_ERROR ();
	  return error_code;
	}
      if (cache_entry_p != NULL)
	{
	  if (recompile_due_to_threshold != XASL_CACHE_RECOMPILE_NOT_NEEDED)
	    {
	      assert (recompile_due_to_threshold == XASL_CACHE_RECOMPILE_PREPARE);
	      XASL_ID_COPY (stream->xasl_id, &cache_entry_p->xasl_id);
	      xcache_unfix (thread_p, cache_entry_p);
	      context->recompile_xasl = true;
	      return NO_ERROR;
	    }
	  else
	    {
	      /* Found entry. */
	      XASL_ID_COPY (stream->xasl_id, &cache_entry_p->xasl_id);
	      if (stream->buffer == NULL && stream->xasl_header != NULL)
		{
		  /* also header was requested. */
		  qfile_load_xasl_node_header (thread_p, cache_entry_p->stream.buffer, stream->xasl_header);
		}
	      if (stream->buffer == NULL && stream->stmt_info != NULL && cache_entry_p->stream.buffer != NULL)
		{
		  xasl_stream_get_stmt_info (cache_entry_p->stream.buffer, *stream->stmt_info);
		}
	      xcache_unfix (thread_p, cache_entry_p);
	      goto exit_on_end;
	    }
	}
      if (stream->buffer == NULL)
	{
	  /* No entry found. */
	  if (recompile_due_to_threshold != XASL_CACHE_RECOMPILE_NOT_NEEDED)
	    {
	      /* We need to force recompile. */
	      assert (recompile_due_to_threshold == XASL_CACHE_RECOMPILE_PREPARE);
	      context->recompile_xasl = true;
	    }
	  return NO_ERROR;
	}
    }
  /* Add new entry to xasl cache. */
  assert (cache_entry_p == NULL);
  assert (stream->buffer != NULL);

  /* get some information from the XASL stream */
  p = or_unpack_int ((char *) stream->buffer, &header_size);
  p = or_unpack_int (p, &dbval_cnt);
  p = or_unpack_oid (p, &creator_oid);
  p = or_unpack_int (p, &n_oid_list);

  if (n_oid_list > 0)
    {
      class_oid_list_p = (OID *) db_private_alloc (thread_p, sizeof (OID) * n_oid_list);
      class_locks = (int *) db_private_alloc (thread_p, sizeof (LOCK) * n_oid_list);
      tcard_list_p = (int *) db_private_alloc (thread_p, sizeof (int) * n_oid_list);
      if (class_oid_list_p == NULL || class_locks == NULL || tcard_list_p == NULL)
	{
	  ASSERT_ERROR_AND_SET (error_code);
	  goto exit_on_error;
	}

      for (i = 0; i < n_oid_list; i++)
	{
	  p = or_unpack_oid (p, &class_oid_list_p[i]);
	}
      for (i = 0; i < n_oid_list; i++)
	{
	  p = or_unpack_int (p, &class_locks[i]);
	}
      for (i = 0; i < n_oid_list; i++)
	{
	  p = or_unpack_int (p, &tcard_list_p[i]);
	}
    }
  else
    {
      class_oid_list_p = NULL;
      class_locks = NULL;
      tcard_list_p = NULL;
    }

  error_code =
    xcache_insert (thread_p, context, stream, n_oid_list, class_oid_list_p, class_locks, tcard_list_p, &cache_entry_p);
  if (error_code != NO_ERROR)
    {
      ASSERT_ERROR ();
      goto exit_on_error;
    }
  if (cache_entry_p == NULL)
    {
      assert (false);
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
      error_code = ER_FAILED;
      goto exit_on_error;
    }
  XASL_ID_COPY (stream->xasl_id, &cache_entry_p->xasl_id);
  xcache_unfix (thread_p, cache_entry_p);

exit_on_end:

  if (class_oid_list_p)
    {
      db_private_free_and_init (thread_p, class_oid_list_p);
    }
  if (class_locks)
    {
      db_private_free_and_init (thread_p, class_locks);
    }
  if (tcard_list_p)
    {
      db_private_free_and_init (thread_p, tcard_list_p);
    }

  return error_code;

exit_on_error:

  assert (error_code != NO_ERROR);
  ASSERT_ERROR ();
  goto exit_on_end;
}

/*
 * qmgr_process_query () - Execute a prepared query as sync mode
 *   return		   : query result file id
 *   thread_p (in)         : Thread entry.
 *   xasl_tree (in)        : XASL tree already unpacked or NULL.
 *   xasl_stream (in)      : XASL stream.
 *   xasl_stream_size (in) : XASL stream size.
 *   dbval_count (in)	   : number of host variables
 *   dbvals_p (in)	   : array of host variables (query input parameters)
 *   flag (in)		   : flag
 *   query_p (in)	   : QMGR_QUERY_ENTRY *
 *   tran_entry_p (in)	   : QMGR_TRAN_ENTRY *
 *
 * Note1: The query result is returned through a list id (actually the list
 * file). Query id is put for further reference to this query entry.
 * If there's an error, NULL will be returned.
 *
 * Note2: It is the caller's responsibility to free output QFILE_LIST_ID
 * by calling QFILE_FREE_AND_INIT_LIST_ID().
 */
static QFILE_LIST_ID *
qmgr_process_query (THREAD_ENTRY * thread_p, XASL_NODE * xasl_tree, char *xasl_stream, int xasl_stream_size,
		    int dbval_count, const DB_VALUE * dbvals_p, QUERY_FLAG flag, QMGR_QUERY_ENTRY * query_p,
		    QMGR_TRAN_ENTRY * tran_entry_p)
{
  XASL_NODE *xasl_p;
  XASL_UNPACK_INFO *xasl_buf_info;
  QFILE_LIST_ID *list_id;

  assert (query_p != NULL);
  assert (tran_entry_p != NULL);

  xasl_p = NULL;
  xasl_buf_info = NULL;
  list_id = NULL;

  if (xasl_tree != NULL)
    {
      /* check the number of the host variables for this XASL */
      if (xasl_tree->dbval_cnt > dbval_count)
	{
	  er_log_debug (ARG_FILE_LINE, "qmgr_process_query: dbval_cnt mismatch %d vs %d\n", xasl_tree->dbval_cnt,
			dbval_count);
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_INVALID_XASLNODE, 0);
	  goto exit_on_error;
	}

      /* Adjust XASL flag for query result cache. For the last list file(QFILE_LIST_ID) as the query result, the
       * permanent query result file(FILE_QUERY_AREA) rather than temporary file(FILE_TEMP) will be created if and only
       * if XASL_TO_BE_CACHED flag is set. */
      if (qmgr_is_allowed_result_cache (flag))
	{
	  XASL_SET_FLAG (xasl_tree, XASL_TO_BE_CACHED);
	}
      xasl_p = xasl_tree;
    }
  else
    {
      if (stx_map_stream_to_xasl (thread_p, &xasl_p, false, xasl_stream, xasl_stream_size, &xasl_buf_info) != NO_ERROR)
	{
	  goto exit_on_error;
	}
    }

  set_xasl_unpack_info_ptr (thread_p, xasl_buf_info);
  /* the stream a parallel worker unpacks again: the thread's unpack info pointer names whatever this thread unpacks
   * at the moment -- a partition expression the pruning unpacks and frees while the workers start (CBRD-28602) */
  query_p->xasl_unpack_info = xasl_buf_info;

  query_p->includes_tde_class = XASL_IS_FLAGED (xasl_p, XASL_INCLUDES_TDE_CLASS);

  tde_er_log ("qmgr_process_query(): includes_tde_class = %d\n", query_p->includes_tde_class);

  if (flag & RETURN_GENERATED_KEYS)
    {
      XASL_SET_FLAG (xasl_p, XASL_RETURN_GENERATED_KEYS);
    }

  /* a cached result is shared with other sessions, so it never holds a session's stream marker */
  if (!qexec_set_internal_lob_stream_output (xasl_p, (query_p->query_flag & INTERNAL_LOB_STREAM_TO_CLIENT)
					     && !qmgr_is_allowed_result_cache (flag)))
    {
      query_p->query_flag &= ~INTERNAL_LOB_STREAM_TO_CLIENT;
    }

  /* execute the query with the value list, if any */
  query_p->list_id = qexec_execute_query (thread_p, xasl_p, dbval_count, dbvals_p, query_p->query_id);
  thread_p->no_logging = false;
  thread_p->no_supplemental_log = false;

  /* Note: qexec_execute_query() returns listid (NOT NULL) even if an error was occurred. We should check the error
   * condition and free listid. */
  if (query_p->errid < 0)
    {				/* error has occurred */
      if (query_p->list_id)
	{
	  QFILE_FREE_AND_INIT_LIST_ID (query_p->list_id);
	}
      /* error occurred during executing the query */
      goto exit_on_error;
    }

  assert (query_p->list_id != NULL);

  /* allocate new QFILE_LIST_ID to be returned as the result and copy from the query result; the caller is responsible
   * to free this */
  list_id = qfile_clone_list_id (query_p->list_id, false, QFILE_SKIP_DEPENDENT);
  if (list_id == NULL)
    {
      goto exit_on_error;
    }
  assert (list_id->sort_list == NULL);

  list_id->last_pgptr = NULL;

end:

  if (xasl_buf_info)
    {
      /* a one-shot XASL (not a cached clone): release what qexec_execute_query () keeps for a
       * clone's next execution -- the compiled expression programs -- before the tree goes.
       * This is the same two-pass contract xcache_clone_decache () applies to a clone (the
       * final clear at the end of the execution, then a full clear with XASL_DECACHE_CLONE
       * set when the clone is retired), so qexec_clear_xasl () has to be safe to re-enter on a
       * cleared tree.  A one-shot tree was unpacked with use_xasl_clone off, so it carries no
       * CLEAR_AT_CLONE_DECACHE marks and its first clear was already final: the flagged pass
       * releases the programs, but it still runs every scan's clear again with is_final, and
       * each of those has to skip what the first pass released (a JSON_TABLE scan did not --
       * CBRD-27947). */
      if (xasl_p != NULL)
	{
	  XASL_SET_FLAG (xasl_p, XASL_DECACHE_CLONE);
	  (void) qexec_clear_xasl (thread_p, xasl_p, true, false);
	}
      /* free the XASL tree: the workers that unpacked it again ended with the clear above */
      query_p->xasl_unpack_info = NULL;
      free_xasl_unpack_info (thread_p, xasl_buf_info);
    }

  return list_id;

exit_on_error:

  assert (list_id == NULL);
  goto end;
}

#if defined (SERVER_MODE)
/*
 * qmgr_check_client_internal_lob_values () - Check the internal LOB values a client bound to this statement.
 *   return: error code
 *
 * A locator gets the same class-lock check as a read and may not be an adopted one; a value naming a file is made
 * only in SA mode, so a client may not bind one.
 */
static int
qmgr_check_client_internal_lob_values (THREAD_ENTRY * thread_p, int dbval_count, const DB_VALUE * dbvals)
{
  INTERNAL_LOB_LOCATOR locator;
  int marker;
  int error;

  for (int i = 0; i < dbval_count; i++)
    {
      marker = db_value_get_internal_lob_marker (&dbvals[i]);
      if (marker == DB_VALUE_INTERNAL_LOB_MARKER_FILE_SOURCE || marker == DB_VALUE_INTERNAL_LOB_MARKER_PENDING)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_INTERNAL_LOB_LOCATOR_NOT_AUTHORIZED, 0);
	  return ER_INTERNAL_LOB_LOCATOR_NOT_AUTHORIZED;
	}

      if (internal_lob_db_value_is_locator (&dbvals[i], &locator))
	{
	  if (locator.adopted)
	    {
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_INTERNAL_LOB_LOCATOR_NOT_AUTHORIZED, 0);
	      return ER_INTERNAL_LOB_LOCATOR_NOT_AUTHORIZED;
	    }
	  error = internal_lob_lock_locator_class (thread_p, locator);
	  if (error != NO_ERROR)
	    {
	      return error;
	    }
	  continue;
	}
    }
  return NO_ERROR;
}
#endif /* SERVER_MODE */

/* the values after one that could not be read or copied: the cleanup clears all of them */
static void
qmgr_make_values_null (DB_VALUE * values, int count)
{
  for (int i = 0; i < count; i++)
    {
      db_make_null (&values[i]);
    }
}

/*
 * qmgr_set_error_of_memory_limit () - a statement that was ended for the runtime memory limit, or that found no memory for a
 *   value (rtmem_set_no_memory ()), has its error, whatever error came after it: a statement told to stop is "interrupted"
 *   then, and the NULL of a refused value may fail in a NOT NULL column
 */
static void
qmgr_set_error_of_memory_limit (THREAD_ENTRY * thread_p, const rtmem_query_account_t * acc)
{
  if (!rtmem_account_ends_statement (acc))
    {
      if (acc != NULL && __atomic_load_n (&acc->no_memory, __ATOMIC_ACQUIRE) != 0U
	  && er_errid () != ER_OUT_OF_VIRTUAL_MEMORY)
	{
	  er_clear ();
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (size_t) 0);
	}
      return;
    }
  size_t used = rtmem_account_get_abort_bytes (acc);
  /* a caller of the refused allocation may have set the same error again, without the reason */
  if (er_errid () != ER_OUT_OF_VIRTUAL_MEMORY || strstr (er_msg (), "runtime_memory_limit") == NULL)
    {
      er_clear ();
      rtmem_set_limit_error (ARG_FILE_LINE, used);
    }
  session_end_pl_call_for_rtmem_limit (thread_p, used);
}

/*
 * xqmgr_execute_query () - Execute a prepared query
 *   return: query result file id
 *   thrd(in)   :
 *   xasl_id(in)        : XASL file id that was a result of prepare_query()
 *   query_idp(out)     : query id to be used for getting results
 *   dbval_count(in)      : number of host variables
 *   dbval_p(in) : array of host variables (query input parameters)
 *   flagp(in)  : flag
 *   clt_cache_time(in) :
 *   srv_cache_time(in) :
 *   query_timeout(in) : query_timeout in millisec.
 *   info(out) : execution info from server
 *
 * Note1: The query result is returned through a list id (actually the list
 * file). Query id is put for further refernece to this query entry.
 * If there's an error, NULL will be returned.
 *
 * Note2: It is the caller's responsibility to free output QFILE_LIST_ID
 * by calling QFILE_FREE_AND_INIT_LIST_ID().
 */
QFILE_LIST_ID *
xqmgr_execute_query (THREAD_ENTRY * thread_p, const XASL_ID * xasl_id_p, QUERY_ID * query_id_p, int dbval_count,
		     void *dbval_p, QUERY_FLAG * flag_p, CACHE_TIME * client_cache_time_p,
		     CACHE_TIME * server_cache_time_p, int query_timeout, xasl_cache_ent ** ret_cache_entry_p)
{
  return qmgr_execute_query_internal (thread_p, xasl_id_p, query_id_p, dbval_count, dbval_p, flag_p,
				      client_cache_time_p, server_cache_time_p, query_timeout, ret_cache_entry_p, NULL,
				      NULL);
}

/*
 * qmgr_fix_xasl_for_execute () - Start the execution of a prepared query: fix its cache entry, lock its classes,
 *				  check the entry and take a clone (xcache_find_xasl_id_for_execute ())
 *   return: error code; ER_QPROC_INVALID_XASLNODE when the plan is gone or stale
 */
int
qmgr_fix_xasl_for_execute (THREAD_ENTRY * thread_p, const XASL_ID * xasl_id_p, XASL_CACHE_ENTRY ** xasl_cache_entry_p,
			   XASL_CLONE * xclone_p)
{
  int error;

  *xasl_cache_entry_p = NULL;
  error = xcache_find_xasl_id_for_execute (thread_p, xasl_id_p, xasl_cache_entry_p, xclone_p);
  if (error != NO_ERROR)
    {
      ASSERT_ERROR ();
      return error;
    }
  if (*xasl_cache_entry_p == NULL)
    {
      /* XASL cache entry not found. */
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_INVALID_XASLNODE, 0);
      perfmon_inc_stat (thread_p, PSTAT_PC_NUM_INVALID_XASL_ID);
      return ER_QPROC_INVALID_XASLNODE;
    }
  if (xclone_p->xasl == NULL || xclone_p->xasl_buf == NULL)
    {
      assert (false);
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_INVALID_XASLNODE, 0);
      perfmon_inc_stat (thread_p, PSTAT_PC_NUM_INVALID_XASL_ID);
      return ER_QPROC_INVALID_XASLNODE;
    }
  return NO_ERROR;
}

/*
 * qmgr_execute_fixed_query () - Execute a prepared query whose entry and clone qmgr_fix_xasl_for_execute () gave
 *				 the caller, possibly in an earlier request
 *   return: as xqmgr_execute_query ()
 *
 * Note: The clone is retired here; the entry stays fixed for the caller to unfix.
 */
QFILE_LIST_ID *
qmgr_execute_fixed_query (THREAD_ENTRY * thread_p, const XASL_ID * xasl_id_p, XASL_CACHE_ENTRY * xasl_cache_entry_p,
			  XASL_CLONE * xclone_p, QUERY_ID * query_id_p, int dbval_count, void *dbval_p,
			  QUERY_FLAG * flag_p, CACHE_TIME * client_cache_time_p, CACHE_TIME * server_cache_time_p,
			  int query_timeout)
{
  xasl_cache_ent *ret_cache_entry_p = NULL;

  assert (xasl_cache_entry_p != NULL && xclone_p->xasl != NULL && xclone_p->xasl_buf != NULL);

  return qmgr_execute_query_internal (thread_p, xasl_id_p, query_id_p, dbval_count, dbval_p, flag_p,
				      client_cache_time_p, server_cache_time_p, query_timeout, &ret_cache_entry_p,
				      xasl_cache_entry_p, xclone_p);
}

/* xqmgr_execute_query (), or with fixed_entry_p, qmgr_execute_fixed_query () */
static QFILE_LIST_ID *
qmgr_execute_query_internal (THREAD_ENTRY * thread_p, const XASL_ID * xasl_id_p, QUERY_ID * query_id_p,
			     int dbval_count, void *dbval_p, QUERY_FLAG * flag_p, CACHE_TIME * client_cache_time_p,
			     CACHE_TIME * server_cache_time_p, int query_timeout, xasl_cache_ent ** ret_cache_entry_p,
			     XASL_CACHE_ENTRY * fixed_entry_p, XASL_CLONE * fixed_clone_p)
{
  XASL_CACHE_ENTRY *xasl_cache_entry_p = NULL;
  XASL_CLONE xclone = XASL_CLONE_INITIALIZER;
  QFILE_LIST_CACHE_ENTRY *list_cache_entry_p;
  DB_VALUE *dbvals_p;
#if defined (SERVER_MODE)
  DB_VALUE *dbval;
  HL_HEAPID old_pri_heap_id;
  char *data;
  int *ends = NULL;		/* where each value ends in data */
  QMGR_OUTER_QUERY_EXEC_INFO outer_info;
#endif
  int i;
  DB_VALUE_ARRAY params;
  QMGR_QUERY_ENTRY *query_p;
  rtmem_query_ctx_t *exec_qctx = NULL;
  workmem_query_account_t *prev_account = NULL;
  int tran_index = -1;
  QMGR_TRAN_ENTRY *tran_entry_p = NULL;
  QFILE_LIST_ID *list_id_p, *tmp_list_id_p;
  bool cached_result;
  bool saved_is_stats_on;
  bool xasl_trace;
  bool is_xasl_pinned_reference;
  bool do_not_cache = false;
  bool skip_pre_execution = false;

  static int qmgr_max_query_entry_per_tran = prm_get_integer_value (PRM_ID_QMGR_MAX_QUERY_PER_TRAN);

  cached_result = false;
  query_p = NULL;
  *query_id_p = -1;
  list_id_p = NULL;
  xasl_cache_entry_p = NULL;
  list_cache_entry_p = NULL;

  dbvals_p = NULL;
#if defined (SERVER_MODE)
  data = (char *) dbval_p;
  old_pri_heap_id = 0;
#endif

#if defined (SERVER_MODE)
  assert (thread_get_recursion_depth (thread_p) == 0);
#elif defined (SA_MODE)
  assert (thread_get_recursion_depth (thread_p) == 0 || IS_IN_METHOD_OR_JSP_CALL ());
#endif

  tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
#if defined (SERVER_MODE)
  /* keep the execution info of the outer statement, given back at end */
  qmgr_get_query_exec_info (tran_index, &outer_info);
#endif

  saved_is_stats_on = perfmon_server_is_stats_on (thread_p);

  xasl_trace = IS_XASL_TRACE_TEXT (*flag_p) || IS_XASL_TRACE_JSON (*flag_p);
  thread_p->trace_plan_detail = IS_XASL_TRACE_PLAN_DETAIL (*flag_p);

  is_xasl_pinned_reference = IS_XASL_CACHE_PINNED_REFERENCE (*flag_p);

  if (DO_NOT_COLLECT_EXEC_STATS (*flag_p))
    {
      if (saved_is_stats_on == true)
	{
	  perfmon_stop_watch (thread_p);
	}
    }
  else if (xasl_trace == true)
    {
      /* no perfmon watch: the statistics a trace reads count in this transaction only (perfmon_inc_stat_for_trace),
       * so tracing does not make every thread of the server collect statistics */
      thread_trace_on (thread_p);

      if (IS_XASL_TRACE_TEXT (*flag_p))
	{
	  thread_set_trace_format (thread_p, QUERY_TRACE_TEXT);
	}
      else if (IS_XASL_TRACE_JSON (*flag_p))
	{
	  thread_set_trace_format (thread_p, QUERY_TRACE_JSON);
	}
    }
  else
    {
      thread_trace_off (thread_p);
    }

  if (fixed_entry_p != NULL)
    {
      /* fixed, locked and checked by qmgr_fix_xasl_for_execute (); the clone is ours to retire from here on */
      xasl_cache_entry_p = fixed_entry_p;
      xclone = *fixed_clone_p;
      fixed_clone_p->xasl = NULL;
      fixed_clone_p->xasl_buf = NULL;
    }
  else if (qmgr_fix_xasl_for_execute (thread_p, xasl_id_p, &xasl_cache_entry_p, &xclone) != NO_ERROR)
    {
      return NULL;
    }

  if (ret_cache_entry_p)
    {
      *ret_cache_entry_p = xasl_cache_entry_p;
    }

  if (IS_TRIGGER_INVOLVED (*flag_p))
    {
      session_set_trigger_state (thread_p, true);
      thread_p->trigger_involved = true;
    }

  /* for result-cache only */
  params.size = dbval_count;
  params.vals = NULL;

#if defined (SERVER_MODE)
  if (dbval_count)
    {
      char *ptr;

      assert (data != NULL);

      dbvals_p = (DB_VALUE *) db_private_alloc (thread_p, (sizeof (DB_VALUE) + sizeof (int)) * dbval_count);
      if (dbvals_p == NULL)
	{
	  goto exit_on_error;
	}

      ends = (int *) (dbvals_p + dbval_count);

      /* unpack DB_VALUEs from the received data */
      ptr = data;
      for (i = 0, dbval = dbvals_p; i < dbval_count; i++, dbval++)
	{
	  ptr = or_unpack_db_value (ptr, dbval);
	  if (ptr == NULL)
	    {
	      qmgr_make_values_null (dbval, dbval_count - i);
	      goto exit_on_error;
	    }
	  ends[i] = CAST_BUFLEN (ptr - data);
	}
      if (qmgr_check_client_internal_lob_values (thread_p, dbval_count, dbvals_p) != NO_ERROR)
	{
	  goto exit_on_error;
	}
    }
#else
  dbvals_p = (DB_VALUE *) dbval_p;
#endif

  /* If it is not inhibited from getting the cached result, inspect the list cache (query result cache) and get the
   * list file id(QFILE_LIST_ID) to be returned to the client if it is in there. The list cache will be searched with
   * the XASL cache entry of the target query that is obtained from the XASL_ID, because all results of the query with
   * different parameters (host variables - DB_VALUES) are linked at the XASL cache entry.
   */
#if defined (SERVER_MODE)
  qmgr_keep_bind_values_for_logs (thread_p, dbval_count, dbvals_p, data, ends);
#endif

  if (qmgr_is_allowed_result_cache (*flag_p))
    {
      if (dbval_count > 0)
	{
	  params.vals = (DB_VALUE *) db_private_alloc (thread_p, sizeof (DB_VALUE) * dbval_count);

	  if (params.vals == NULL)
	    {
	      goto exit_on_error;
	    }

	  for (i = 0; i < dbval_count; i++)
	    {
	      if (pr_clone_value (&dbvals_p[i], &params.vals[i]) != NO_ERROR)
		{
		  /* a NULL would find the result of another value */
		  qmgr_make_values_null (&params.vals[i], dbval_count - i);
		  goto exit_on_error;
		}
	    }
	}

      if (qmgr_is_related_class_modified (thread_p, xasl_cache_entry_p, tran_index))
	{
	  do_not_cache = true;
	}

      if (do_not_cache == false)
	{
	  if (logtb_find_current_isolation (thread_p) >= TRAN_REP_READ || (*flag_p & SUBQUERY_CACHE_PRE_EXECUTION))
	    {
	      /* CBRD-29020: the snapshot a repeatable read transaction keeps is the one its first statement takes, and a
	       * hit does not run the query that would take it: take it before the lookup, which checks the entry
	       * against it. Otherwise the transaction read the cached result, and its next statement a snapshot taken
	       * after a commit to the classes of the query. The run of a cached subquery before its statement takes
	       * the statement's snapshot (only its first request renews it) to see below whether it may store */
	      (void) logtb_get_mvcc_snapshot (thread_p);
	    }

	  /* lookup the list cache with the parameter values (DB_VALUE array) */
	  list_cache_entry_p = qfile_lookup_list_cache_entry (thread_p, xasl_cache_entry_p, &params, &cached_result,
							      NULL);

	  /* If we've got the cached result, return it. */
	  if (cached_result)
	    {
	      /* found the cached result */
	      if (server_cache_time_p != NULL)
		{
		  CACHE_TIME_MAKE (server_cache_time_p, &list_cache_entry_p->time_created);
		}
	    }
	}

      if ((*flag_p & SUBQUERY_CACHE_PRE_EXECUTION) && !cached_result
	  && (do_not_cache || qfile_is_list_cache_store_refused (thread_p, xasl_cache_entry_p, &params)))
	{
	  /* CBRD-29020: the client runs this cached subquery only to store its result, and the result would not be
	   * stored: the statement runs the subquery itself (qexec_execute_subquery_for_result_cache ()), so do not run
	   * it twice. Answer with an empty result, which the client drops */
	  skip_pre_execution = true;
	}
    }

  if (client_cache_time_p)
    {
      CACHE_TIME_RESET (client_cache_time_p);
    }

  /* Make an query entry */
  /* mark that this transaction is running a query */
  tran_entry_p = &qmgr_Query_table.tran_entries_p[tran_index];

#if defined(ENABLE_SYSTEMTAP)
  if (tran_entry_p->trans_stat == QMGR_TRAN_NULL || tran_entry_p->trans_stat == QMGR_TRAN_TERMINATED)
    {
      CUBRID_TRAN_START (tran_index);
    }
#endif /* ENABLE_SYSTEMTAP */

#if defined (SERVER_MODE)
  tran_entry_p->trans_stat = QMGR_TRAN_RUNNING;

  /* allocate a new query entry */
  query_p = qmgr_allocate_query_entry (thread_p, tran_entry_p);

  /* set a timeout if necessary */
  qmgr_set_query_exec_info_to_tdes (tran_index, query_timeout, xasl_id_p);
#else
  /* allocate a new query entry */
  query_p = qmgr_allocate_query_entry (thread_p, tran_entry_p);
#endif

  if (query_p == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QM_QENTRY_RUNOUT, 1, qmgr_max_query_entry_per_tran);
      goto exit_on_error;
    }

  /* initialize query entry */
  XASL_ID_COPY (&query_p->xasl_id, xasl_id_p);
  query_p->xasl_ent = xasl_cache_entry_p;
  if (cached_result)
    {
      query_p->list_ent = list_cache_entry_p;	/* for qfile_end_use_of_list_cache_entry() */
    }
  query_p->query_status = QUERY_IN_PROGRESS;
  query_p->query_flag = *flag_p;
  /* told back only when an output column does stream (qmgr_process_query) */
  *flag_p &= ~INTERNAL_LOB_STREAM_TO_CLIENT;
  if (*flag_p & RESULT_HOLDABLE)
    {
      query_p->is_holdable = true;
    }
  else
    {
      query_p->is_holdable = false;
    }

  /* add the entry to the query table */
  qmgr_add_query_entry (thread_p, query_p, tran_index);

  /* attach query_ctx & bind combined query account for this execution RPC */
  exec_qctx = query_p->qctx;
  if (exec_qctx != NULL)
    {
      rtmem_qctx_attach (exec_qctx);
      prev_account = rtmem_heap_get_account (thread_p->private_heap_id);
      rtmem_heap_bind_account (thread_p->private_heap_id, rtmem_qctx_get_account (exec_qctx));
    }
#if defined (SERVER_MODE)
  xcache_charge_clone (thread_p, &xclone);
#endif /* SERVER_MODE */

  /* to return query id */
  *query_id_p = query_p->query_id;

  /* If we've got the cached result, return it. Else, process the query */
  if (cached_result)
    {
      /* allocate new QFILE_LIST_ID to be stored in the query entry cloning from the QFILE_LIST_ID of the found list
       * cache entry */
      query_p->list_id = qfile_clone_list_id (&list_cache_entry_p->list_id, false, QFILE_PROHIBIT_DEPENDENT);
      if (query_p->list_id == NULL)
	{
	  goto exit_on_error;
	}
      query_p->list_id->query_id = query_p->query_id;

      /* allocate new QFILE_LIST_ID to be returned as the result and copy from the query result; the caller is
       * responsible to free this */
      list_id_p = qfile_clone_list_id (query_p->list_id, false, QFILE_PROHIBIT_DEPENDENT);
      if (list_id_p == NULL)
	{
	  goto exit_on_error;	/* maybe, memory allocation error */
	}
      list_id_p->last_pgptr = NULL;

      /* mark that the query is completed */
      qmgr_mark_query_as_completed (query_p);

      goto end;			/* OK */
    }

  if (skip_pre_execution)
    {
      /* an empty result, as that of a statement that returns no rows (no page, no file) */
      QFILE_LIST_ID empty_list_id;

      memset (&empty_list_id, 0, sizeof (empty_list_id));
      QFILE_CLEAR_LIST_ID (&empty_list_id);
      query_p->list_id = qfile_clone_list_id (&empty_list_id, false, QFILE_PROHIBIT_DEPENDENT);
      if (query_p->list_id == NULL)
	{
	  goto exit_on_error;
	}
      query_p->list_id->query_id = query_p->query_id;

      list_id_p = qfile_clone_list_id (query_p->list_id, false, QFILE_PROHIBIT_DEPENDENT);
      if (list_id_p == NULL)
	{
	  goto exit_on_error;
	}

      qmgr_mark_query_as_completed (query_p);

      goto end;
    }

  /* If the result didn't come from the cache, build the execution plan (XASL tree) from the cached(stored) XASL
   * stream. */

  assert (cached_result == false);

  list_id_p =
    qmgr_process_query (thread_p, xclone.xasl, NULL, 0, dbval_count, dbvals_p, *flag_p, query_p, tran_entry_p);
  if (list_id_p == NULL)
    {
      goto exit_on_error;
    }
  *flag_p |= (query_p->query_flag & INTERNAL_LOB_STREAM_TO_CLIENT);

  /* everything is ok, mark that the query is completed */
  qmgr_mark_query_as_completed (query_p);

  /* If it is allowed to cache the query result or if it is required to cache, put the list file id(QFILE_LIST_ID) into
   * the list cache. Provided are the corresponding XASL cache entry to be linked, and the parameters (host variables -
   * DB_VALUES). */
  if (qmgr_is_allowed_result_cache (*flag_p) && do_not_cache == false && xasl_cache_entry_p->list_ht_no >= 0)
    {
      /* check once more to ensure that the related XASL entry is still valid */
      if (xcache_can_entry_cache_list (xasl_cache_entry_p))
	{
	  if (list_id_p == NULL)
	    {
	      goto end;
	    }

	  if (list_cache_entry_p && !cached_result)
	    {
	      goto end;
	    }

	  /* list_id_p is a QFILE_SKIP_DEPENDENT clone, so a borrowed worker-page chain (qfile_connect_list) is only
	   * visible on the query entry's original list. Cache entries outlive the query while those worker FILE_TEMP
	   * files are retired at query end, so flatten whenever the base is not FILE_QUERY_AREA or a chain exists. */
	  if (list_id_p->tfile_vfid != NULL
	      && (list_id_p->tfile_vfid->temp_file_type != FILE_QUERY_AREA
		  || (query_p->list_id != NULL && query_p->list_id->dependent_list_id != NULL)))
	    {
	      /* duplicate the list file */
	      tmp_list_id_p = qfile_duplicate_list (thread_p, list_id_p, QFILE_FLAG_RESULT_FILE);
	      if (tmp_list_id_p)
		{
		  /* Retire the base and any borrowed worker files through the owner, then hand the duplicate to the
		   * query entry: later page fetches go through query_p->list_id->tfile_vfid, and destroying a
		   * FILE_QUERY_AREA base frees that struct. */
		  qfile_destroy_list (thread_p, query_p->list_id);
		  if (qfile_copy_list_id (query_p->list_id, tmp_list_id_p, false, QFILE_PROHIBIT_DEPENDENT) != NO_ERROR)
		    {
		      QFILE_FREE_AND_INIT_LIST_ID (tmp_list_id_p);
		      goto exit_on_error;
		    }
		  QFILE_FREE_AND_INIT_LIST_ID (list_id_p);
		  list_id_p = tmp_list_id_p;
		}
	    }
	  else
	    {
	      tmp_list_id_p = list_id_p;	/* just for next if condition */
	    }

	  if (tmp_list_id_p == NULL)
	    {
	      goto end;		/* return without inserting into the cache */
	    }

	  /* update the cache entry for the result associated with the used parameter values (DB_VALUE array) if there
	   * is, or make new one
	   */
	  list_cache_entry_p = qfile_update_list_cache_entry (thread_p, &params, list_id_p, xasl_cache_entry_p);

	  if (list_cache_entry_p == NULL)
	    {
	      char *s;

	      s = (params.size > 0) ? pr_valstring (&params.vals[0]) : NULL;
	      er_log_debug (ARG_FILE_LINE,
			    "xqmgr_execute_query: ls_update_xasl failed "
			    "xasl_id { sha1 { %08x | %08x | %08x | %08x | %08x } time_stored { %d sec %d usec } } "
			    "params { %d %s ... }\n",
			    SHA1_AS_ARGS (&xasl_id_p->sha1), CACHE_TIME_AS_ARGS (&xasl_id_p->time_stored),
			    params.size, s ? s : "(null)");
	      if (s)
		{
		  db_private_free (thread_p, s);
		}

	      goto end;
	    }

	  /* record list cache entry into the query entry for qfile_end_use_of_list_cache_entry() */
	  query_p->list_ent = list_cache_entry_p;

	  if (server_cache_time_p != NULL)
	    {
	      CACHE_TIME_MAKE (server_cache_time_p, &list_cache_entry_p->time_created);
	    }
	}
    }

end:

  xcache_retire_clone (thread_p, xasl_cache_entry_p, &xclone);
  if (ret_cache_entry_p != NULL && *ret_cache_entry_p != NULL)
    {
      /* The XASL cache entry is output. */
      assert (*ret_cache_entry_p == xasl_cache_entry_p);
    }
  else if (xasl_cache_entry_p != NULL)
    {
      xcache_unfix (thread_p, xasl_cache_entry_p);
    }

  if (IS_TRIGGER_INVOLVED (*flag_p))
    {
      session_set_trigger_state (thread_p, false);
      thread_p->trigger_involved = false;
    }

#if defined (SERVER_MODE)
  if (dbvals_p)
    {
      for (i = 0, dbval = dbvals_p; i < dbval_count; i++, dbval++)
	{
	  pr_clear_value (dbval);
	}
      db_private_free_and_init (thread_p, dbvals_p);
    }
#endif

  if (DO_NOT_COLLECT_EXEC_STATS (*flag_p) && saved_is_stats_on == true)
    {
      perfmon_start_watch (thread_p);
    }

  /* the trace is in the session by now; a flag left on would make the next requests of this thread count trace
   * statistics. A nested query (a method query in SA_MODE) leaves the flag to the query it runs in */
  if (thread_get_recursion_depth (thread_p) == 0)
    {
      thread_trace_off (thread_p);
    }

#if defined (SERVER_MODE)
  qmgr_reset_query_exec_info (tran_index, &outer_info);
#endif

  if (params.vals)
    {
      for (i = 0; i < dbval_count; i++)
	{
	  pr_clear_value (&params.vals[i]);
	}
      db_private_free_and_init (thread_p, params.vals);
    }

  if (exec_qctx != NULL)
    {
      rtmem_heap_bind_account (thread_p->private_heap_id, prev_account);
      rtmem_qctx_detach (exec_qctx);
      exec_qctx = NULL;
    }

  return list_id_p;

exit_on_error:

  /* end the use of the cached result if any when an error occurred */
  if (cached_result)
    {
      /* tran_entry_p is set right after the lookup that found the cached result */
      if (!qmgr_is_list_cache_entry_held_by_other_query (tran_entry_p, query_p, list_cache_entry_p))
	{
	  (void) qfile_end_use_of_list_cache_entry (thread_p, list_cache_entry_p, false);
	}
      if (query_p != NULL)
	{
	  query_p->list_ent = NULL;
	}
    }

  if (exec_qctx != NULL)
    {
      qmgr_set_error_of_memory_limit (thread_p, rtmem_qctx_get_account (exec_qctx));
      rtmem_qctx_mark_abnormal (exec_qctx);
    }

  if (query_p)
    {
      /* mark that the query is completed and then delete this query entry */
      qmgr_mark_query_as_completed (query_p);

      if (qmgr_free_query_temp_file (thread_p, query_p, tran_index) != NO_ERROR)
	{
	  er_log_debug (ARG_FILE_LINE, "xqmgr_execute_query: qmgr_free_query_temp_file");
	}

      qmgr_delete_query_entry (thread_p, query_p->query_id, tran_index);
    }

  *query_id_p = 0;

  /* free QFILE_LIST_ID */
  if (list_id_p)
    {
      QFILE_FREE_AND_INIT_LIST_ID (list_id_p);
    }

  goto end;
}

#if defined (SERVER_MODE)
/*
 * qmgr_cut_bind_value () - what is kept of a value too long to be kept whole: the first characters of a string, the type
 *			    and size of another value
 *   return: the bytes to keep, head->kept of them
 *   val(in):
 *   packed_size(in):
 *   head(out):
 */
static const char *
qmgr_cut_bind_value (const DB_VALUE * val, int packed_size, LOG_BIND_VALUE * head)
{
  const unsigned char *str, *pos, *next;
  int char_size;

  head->type = DB_VALUE_DOMAIN_TYPE (val);
  head->codeset = 0;
  head->kept = 0;
  head->full = packed_size;
  if (DB_IS_NULL (val) || !TP_IS_CHAR_BIT_TYPE ((DB_TYPE) head->type))
    {
      return NULL;
    }

  str = (const unsigned char *) db_get_string (val);
  head->full = db_get_string_size (val);
  head->kept = MIN (head->full, LOG_BIND_VALUE_MAX_KEPT);
  if (TP_IS_CHAR_TYPE ((DB_TYPE) head->type))
    {
      head->codeset = db_get_string_codeset (val);
      if (head->full > head->kept)
	{
	  /* no part of a character at the end */
	  for (pos = str; (next = intl_next_char (pos, (INTL_CODESET) head->codeset, &char_size)) - str <= head->kept;)
	    {
	      pos = next;
	    }
	  head->kept = CAST_BUFLEN (pos - str);
	}
    }
  return (const char *) str;
}

/*
 * qmgr_keep_bind_values_for_logs () - keep the bind values of a statement for the event log of a lock wait or a deadlock
 *   count(in): number of bind values
 *   vals(in): the values
 *   data(in): the same values as the client packed them
 *   ends(in): where each of them ends in data
 *
 * Note: The log may print them until the transaction ends. Each value is kept up to LOG_BIND_VALUE_MAX_KEPT and the
 *	 statement up to LOG_BIND_STATEMENT_MAX_KEPT. Without memory the log has no values and the statement goes on.
 */
static void
qmgr_keep_bind_values_for_logs (THREAD_ENTRY * thread_p, int count, const DB_VALUE * vals, const char *data,
				const int *ends)
{
  LOG_TDES *tdes = LOG_FIND_CURRENT_TDES (thread_p);
  LOG_BIND_VALUES *block, *smaller;
  LOG_BIND_VALUE head;
  const char *bytes;
  int size, max_size, start, i;

  if (tdes == NULL || tdes->num_exec_queries++ >= MAX_NUM_EXEC_QUERY_HISTORY)
    {
      return;
    }
  if (count == 0 || (tdes->bind_bytes > LOG_BIND_STATEMENT_MAX_KEPT && rtmem_is_under_pressure ()))
    {
      return;
    }

  size = DB_ALIGN (sizeof (LOG_BIND_VALUES), MAX_ALIGNMENT);
  max_size = (int) MIN (size + (INT64) ends[count - 1] + count * (INT64) (sizeof (head) + MAX_ALIGNMENT),
			LOG_BIND_STATEMENT_MAX_KEPT);
  block = (LOG_BIND_VALUES *) malloc (max_size);
  if (block == NULL)
    {
      return;
    }

  for (i = 0; i < count; i++)
    {
      start = (i == 0) ? 0 : DB_ALIGN (ends[i - 1], MAX_ALIGNMENT);
      if (ends[i] - start <= LOG_BIND_VALUE_MAX_KEPT)
	{
	  head.type = DB_TYPE_NULL;
	  head.codeset = 0;
	  head.kept = head.full = ends[i] - start;
	  bytes = data + start;
	}
      else
	{
	  bytes = qmgr_cut_bind_value (&vals[i], ends[i] - start, &head);
	}

      if (size + (int) sizeof (head) + (int) DB_ALIGN (head.kept, MAX_ALIGNMENT) > max_size)
	{
	  break;
	}
      memcpy ((char *) block + size, &head, sizeof (head));
      if (head.kept > 0)
	{
	  memcpy ((char *) block + size + sizeof (head), bytes, head.kept);
	}
      size += (int) sizeof (head) + DB_ALIGN (head.kept, MAX_ALIGNMENT);
    }
  block->count = count;
  block->n_kept = i;

  if (size < max_size / 2)
    {
      smaller = (LOG_BIND_VALUES *) realloc (block, size);
      block = (smaller != NULL) ? smaller : block;
    }
  tdes->bind_history[tdes->num_exec_queries - 1] = block;

  /* every thread of the server writes to the counters behind the account: a short transaction does not reach them */
  tdes->bind_bytes += size;
  if (tdes->bind_bytes - tdes->bind_bytes_counted > LOG_BIND_STATEMENT_MAX_KEPT)
    {
      if (tdes->bind_account == NULL)
	{
	  tdes->bind_account = session_get_or_create_rtmem_account (thread_p);
	}
      if (tdes->bind_account != NULL)
	{
	  rtmem_account_add_external_untunable (tdes->bind_account, tdes->bind_bytes - tdes->bind_bytes_counted);
	  tdes->bind_bytes_counted = tdes->bind_bytes;
	}
    }
}
#endif /* SERVER_MODE */

/*
 * xqmgr_prepare_and_execute_query () -
 *   return: Query result file identifier, or NULL
 *   thrd(in)   :
 *   xasl_stream(in)       : XASL tree pointer in unprepared form
 *   xasl_stream_size(in)      : memory area size pointed by the xasl_stream
 *   query_id(in)       :
 *   dbval_count(in)      : Number of positional values
 *   dbval_p(in)      : List of positional values
 *   flag(in)   :
 *   query_timeout(in): set a timeout only if it is positive
 *
 * Note: The specified query is executed and the query result structure
 * which will be basically used for client side cursor operations
 * is returned. If val_cnt > 0, the list of given positional
 * values are used during query execution.
 * The query plan is dropped after the execution.
 * If there is an error, NULL is returned.
 */
QFILE_LIST_ID *
xqmgr_prepare_and_execute_query (THREAD_ENTRY * thread_p, char *xasl_stream, int xasl_stream_size,
				 QUERY_ID * query_id_p, int dbval_count, void *dbval_p, QUERY_FLAG * flag_p,
				 int query_timeout)
{
#if defined (SERVER_MODE)
  DB_VALUE *dbval;
  HL_HEAPID old_pri_heap_id;
  char *data;
  int i;
  QMGR_OUTER_QUERY_EXEC_INFO outer_info;
#endif
  DB_VALUE *dbvals_p;
  QMGR_QUERY_ENTRY *query_p;
  rtmem_query_ctx_t *exec_qctx = NULL;
  workmem_query_account_t *prev_account = NULL;
  QFILE_LIST_ID *list_id_p;
  int tran_index;
  QMGR_TRAN_ENTRY *tran_entry_p;
  bool saved_is_stats_on;
  bool xasl_trace;

  static int qmgr_max_query_entry_per_tran = prm_get_integer_value (PRM_ID_QMGR_MAX_QUERY_PER_TRAN);

  query_p = NULL;
  *query_id_p = -1;
  list_id_p = NULL;

  dbvals_p = NULL;

#if defined (SERVER_MODE)
  assert (thread_get_recursion_depth (thread_p) == 0);
#elif defined (SA_MODE)
  assert (thread_get_recursion_depth (thread_p) == 0 || IS_IN_METHOD_OR_JSP_CALL ());
#endif


#if defined (SERVER_MODE)
  data = (char *) dbval_p;
  old_pri_heap_id = 0;
#endif

  saved_is_stats_on = perfmon_server_is_stats_on (thread_p);
  xasl_trace = IS_XASL_TRACE_TEXT (*flag_p) || IS_XASL_TRACE_JSON (*flag_p);
  thread_p->trace_plan_detail = IS_XASL_TRACE_PLAN_DETAIL (*flag_p);

  if (DO_NOT_COLLECT_EXEC_STATS (*flag_p))
    {
      if (saved_is_stats_on == true)
	{
	  perfmon_stop_watch (thread_p);
	}
    }
  else if (xasl_trace == true)
    {
      /* no perfmon watch: the statistics a trace reads count in this transaction only (perfmon_inc_stat_for_trace),
       * so tracing does not make every thread of the server collect statistics */
      thread_trace_on (thread_p);

      if (IS_XASL_TRACE_TEXT (*flag_p))
	{
	  thread_set_trace_format (thread_p, QUERY_TRACE_TEXT);
	}
      else if (IS_XASL_TRACE_JSON (*flag_p))
	{
	  thread_set_trace_format (thread_p, QUERY_TRACE_JSON);
	}
    }
  else
    {
      thread_trace_off (thread_p);
    }

  if (IS_TRIGGER_INVOLVED (*flag_p))
    {
      session_set_trigger_state (thread_p, true);
      thread_p->trigger_involved = true;
    }

  /* Make an query entry */
  /* mark that this transaction is running a query */
  tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
#if defined (SERVER_MODE)
  /* keep the execution info of the outer statement, given back at end */
  qmgr_get_query_exec_info (tran_index, &outer_info);
#endif
  tran_entry_p = &qmgr_Query_table.tran_entries_p[tran_index];

#if defined(ENABLE_SYSTEMTAP)
  if (tran_entry_p->trans_stat == QMGR_TRAN_NULL || tran_entry_p->trans_stat == QMGR_TRAN_TERMINATED)
    {
      CUBRID_TRAN_START (tran_index);
    }
#endif /* ENABLE_SYSTEMTAP */

#if defined (SERVER_MODE)
  tran_entry_p->trans_stat = QMGR_TRAN_RUNNING;

  /* set a timeout if necessary */
  qmgr_set_query_exec_info_to_tdes (tran_index, query_timeout, NULL);

  if (dbval_count)
    {
      char *ptr;

      assert (data != NULL);

      dbvals_p = (DB_VALUE *) db_private_alloc (thread_p, sizeof (DB_VALUE) * dbval_count);
      if (dbvals_p == NULL)
	{
	  goto exit_on_error;
	}

      /* unpack DB_VALUEs from the received data */
      ptr = data;
      for (i = 0, dbval = dbvals_p; i < dbval_count; i++, dbval++)
	{
	  ptr = or_unpack_db_value (ptr, dbval);
	  if (ptr == NULL)
	    {
	      qmgr_make_values_null (dbval, dbval_count - i);
	      goto exit_on_error;
	    }
	}
      if (qmgr_check_client_internal_lob_values (thread_p, dbval_count, dbvals_p) != NO_ERROR)
	{
	  goto exit_on_error;
	}
    }

  /* allocate a new query entry after the checks: exit_on_error cannot delete one not added yet */
  query_p = qmgr_allocate_query_entry (thread_p, tran_entry_p);
  if (query_p == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QM_QENTRY_RUNOUT, 1, qmgr_max_query_entry_per_tran);
      goto exit_on_error;
    }
#else
  dbvals_p = (DB_VALUE *) dbval_p;

  /* allocate a new query entry */
  query_p = qmgr_allocate_query_entry (thread_p, tran_entry_p);
  if (query_p == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QM_QENTRY_RUNOUT, 1, qmgr_max_query_entry_per_tran);
      goto exit_on_error;
    }
#endif

  /* initialize query entry */
  XASL_ID_SET_NULL (&query_p->xasl_id);
  query_p->xasl_ent = NULL;
  query_p->list_ent = NULL;
  query_p->query_status = QUERY_IN_PROGRESS;
  query_p->query_flag = *flag_p;

  /* a holdable SELECT not run from the XASL cache (do_select_internal ()) */
  query_p->is_holdable = (*flag_p & RESULT_HOLDABLE) ? true : false;

  /* add query entry to the query table */
  qmgr_add_query_entry (thread_p, query_p, tran_index);

  exec_qctx = query_p->qctx;
  if (exec_qctx != NULL)
    {
      rtmem_qctx_attach (exec_qctx);
      prev_account = rtmem_heap_get_account (thread_p->private_heap_id);
      rtmem_heap_bind_account (thread_p->private_heap_id, rtmem_qctx_get_account (exec_qctx));
    }

  /* to return query id */
  *query_id_p = query_p->query_id;

  list_id_p = qmgr_process_query (thread_p, NULL, xasl_stream, xasl_stream_size, dbval_count, dbvals_p, *flag_p,
				  query_p, tran_entry_p);
  if (list_id_p == NULL)
    {
      goto exit_on_error;
    }

  /* everything is ok, mark that the query is completed */
  qmgr_mark_query_as_completed (query_p);

end:
  if (IS_TRIGGER_INVOLVED (*flag_p))
    {
      session_set_trigger_state (thread_p, false);
      thread_p->trigger_involved = false;
    }

#if defined (SERVER_MODE)
  if (dbvals_p)
    {
      for (i = 0, dbval = dbvals_p; i < dbval_count; i++, dbval++)
	{
	  pr_clear_value (dbval);
	}
      db_private_free_and_init (thread_p, dbvals_p);
    }
#endif

  if (DO_NOT_COLLECT_EXEC_STATS (*flag_p) && saved_is_stats_on == true)
    {
      perfmon_start_watch (thread_p);
    }

  /* the trace is in the session by now; a flag left on would make the next requests of this thread count trace
   * statistics. A nested query (a method query in SA_MODE) leaves the flag to the query it runs in */
  if (thread_get_recursion_depth (thread_p) == 0)
    {
      thread_trace_off (thread_p);
    }

#if defined (SERVER_MODE)
  qmgr_reset_query_exec_info (tran_index, &outer_info);
#endif

  if (exec_qctx != NULL)
    {
      rtmem_heap_bind_account (thread_p->private_heap_id, prev_account);
      rtmem_qctx_detach (exec_qctx);
      exec_qctx = NULL;
    }

  return list_id_p;

exit_on_error:

  /*
   * free the query entry when error occurs. note that the query_id should be
   * set to 0 so as to upper levels can detect the error.
   */
  if (exec_qctx != NULL)
    {
      qmgr_set_error_of_memory_limit (thread_p, rtmem_qctx_get_account (exec_qctx));
      rtmem_qctx_mark_abnormal (exec_qctx);
    }

  if (query_p)
    {
      /* mark that the query is completed and then delete this query entry */
      qmgr_mark_query_as_completed (query_p);

      if (qmgr_free_query_temp_file (thread_p, query_p, tran_index) != NO_ERROR)
	{
	  er_log_debug (ARG_FILE_LINE, "xqmgr_prepare_and_execute_query: qmgr_free_query_temp_file");
	}
      qmgr_delete_query_entry (thread_p, query_p->query_id, tran_index);
    }

  *query_id_p = 0;

  if (list_id_p)
    {
      QFILE_FREE_AND_INIT_LIST_ID (list_id_p);
    }

  goto end;
}

/*
 * xqmgr_end_query () -
 *   return: int (NO_ERROR or ER_FAILED)
 *   thrd(in)   : this thread handle
 *   query_id(in)       : Query Identifier
 *
 * Note: The query result file is destroyed for the specified query.
 * If the query is not repetitive, this calls also removes the
 * query entry from the server query table and invalidates the
 * query identifier. If the query result file destruction fails,
 * ER_FAILED code is returned, but still query entry is removed
 * query identifier is invalidated for unrepetitive queries.
 */
int
xqmgr_end_query (THREAD_ENTRY * thread_p, QUERY_ID query_id)
{
  QMGR_QUERY_ENTRY *query_p = NULL;
  QMGR_TRAN_ENTRY *tran_entry_p = NULL;
  int tran_index, rc = NO_ERROR;

  tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);

  /* get query entry */
  if (qmgr_Query_table.tran_entries_p == NULL)
    {
      er_set (ER_WARNING_SEVERITY, ARG_FILE_LINE, ER_QPROC_UNKNOWN_QUERYID, 1, query_id);
      return ER_FAILED;
    }

  tran_entry_p = &qmgr_Query_table.tran_entries_p[tran_index];

  pthread_mutex_lock (&tran_entry_p->mutex);
  query_p = qmgr_find_query_entry (tran_entry_p->query_entry_list_p, query_id);
  pthread_mutex_unlock (&tran_entry_p->mutex);
  if (query_p == NULL)
    {
      /* maybe this is a holdable result and we'll find it in the session state object */
      xsession_remove_query_entry_info (thread_p, query_id);
      return NO_ERROR;
    }

  if (query_p->is_holdable)
    {
      /* We also need to remove the associated query from the session. The call below will not destroy the associated
       * list files */
      xsession_clear_query_entry_info (thread_p, query_id);
    }

  assert (query_p->query_status == QUERY_COMPLETED);

  /* query is closed */
  if (query_p->xasl_ent && query_p->list_ent
      && !qmgr_is_list_cache_entry_held_by_other_query (tran_entry_p, query_p, query_p->list_ent))
    {
      (void) qfile_end_use_of_list_cache_entry (thread_p, query_p->list_ent, false);
    }
  query_p->list_ent = NULL;

  /* destroy the temp file from list id */
  if (query_p->list_id)
    {
      QFILE_FREE_AND_INIT_LIST_ID (query_p->list_id);

      /* free external volumes, if any */
      rc = qmgr_free_query_temp_file (thread_p, query_p, tran_index);
    }

  XASL_ID_SET_NULL (&query_p->xasl_id);

  qmgr_delete_query_entry (thread_p, query_p->query_id, tran_index);
  return rc;
}

/*
 * xqmgr_drop_all_query_plans () - Drop all the stored query plans
 *   return: NO_ERROR or ER_FAILED
 *
 * Note: Clear all XASL/filter predicate cache entries out upon request of the client.
 */
int
xqmgr_drop_all_query_plans (THREAD_ENTRY * thread_p)
{
  xcache_drop_all (thread_p);
  fpcache_drop_all (thread_p);
  return NO_ERROR;
}

/*
 * xqmgr_drop_query_plans_by_sha1 () - Drop the stored query plans of the sha1
 *   return: NO_ERROR
 *
 * Note: Clear sha1 XASL cache entries out upon request of the client.
 */
int
xqmgr_drop_query_plans_by_sha1 (THREAD_ENTRY * thread_p, const char *sha1)
{
  xcache_remove_by_sha1 (thread_p, sha1);
  return NO_ERROR;
}

/*
 * xqmgr_drop_query_clones () - Drop the XASL clones kept in the stored query plans
 *   return: error code
 *   sha1(in): sha1 of the plans whose clones are dropped; NULL for all plans
 *
 * Note: The plans stay in the XASL cache.
 */
int
xqmgr_drop_query_clones (THREAD_ENTRY * thread_p, const char *sha1)
{
  return xcache_drop_clones (thread_p, sha1);
}

/*
 * xqmgr_get_xasl_stmt_info () - what the cached XASL of an XASL_ID writes
 *   return: NO_ERROR or the error set
 *   xasl_id(in): the XASL
 *   stmt_info(out): its stmt_flags and the classes it writes
 *   found(out): whether the XASL cache still has the XASL
 *
 * Note: It looks the cache up without the recompile check of a prepare.
 */
int
xqmgr_get_xasl_stmt_info (THREAD_ENTRY * thread_p, const XASL_ID * xasl_id, XASL_STMT_INFO * stmt_info, bool * found)
{
  XASL_CACHE_ENTRY *cache_entry_p = NULL;
  int error_code;

  *found = false;

  error_code = xcache_find_sha1 (thread_p, &xasl_id->sha1, XASL_CACHE_SEARCH_GENERIC, &cache_entry_p, NULL);
  if (error_code != NO_ERROR || cache_entry_p == NULL)
    {
      return error_code;
    }

  if (XASL_ID_EQ (&cache_entry_p->xasl_id, (XASL_ID *) xasl_id) && cache_entry_p->stream.buffer != NULL)
    {
      xasl_stream_get_stmt_info (cache_entry_p->stream.buffer, *stmt_info);
      *found = true;
    }

  xcache_unfix (thread_p, cache_entry_p);
  return NO_ERROR;
}

/*
 * xqmgr_dump_query_plans () - Dump the content of the XASL cache
 *   return:
 *   outfp(in)  :
 */
void
xqmgr_dump_query_plans (THREAD_ENTRY * thread_p, FILE * out_fp)
{
  xcache_dump (thread_p, out_fp);
  fpcache_dump (thread_p, out_fp);
}

/*
 * xqmgr_dump_query_cache () -
 *   return:
 *   outfp(in)  :
 */
void
xqmgr_dump_query_cache (THREAD_ENTRY * thread_p, FILE * out_fp)
{
  (void) qfile_dump_list_cache_internal (thread_p, out_fp);
}

/*
 *       	       TRANSACTION COORDINATION ROUTINES
 */

/*
 * qmgr_record_modified_classes () - record in the list cache that the committing transaction changed its classes
 *   return: true if the list cache has entries to invalidate
 *   tran_index(in) : the transaction index
 *   tran_entry_p(in) : the transaction entry
 *
 * Note: recorded also when the cache has no entries: a transaction whose snapshot is older than this commit must not
 *       store its result afterwards (CBRD-29020).
 */
static bool
qmgr_record_modified_classes (THREAD_ENTRY * thread_p, int tran_index, QMGR_TRAN_ENTRY * tran_entry_p)
{
  OID_BLOCK_LIST *oid_block_p;
  LOG_TDES *tdes_p;
  MVCCID mvccid = MVCCID_NULL;
  bool has_entries = false;

  tdes_p = LOG_FIND_TDES (tran_index);
  if (tdes_p != NULL)
    {
      mvccid = tdes_p->mvccinfo.id;
    }

  for (oid_block_p = tran_entry_p->modified_classes_p; oid_block_p; oid_block_p = oid_block_p->next)
    {
      if (qfile_record_list_cache_changes (thread_p, mvccid, oid_block_p->oid_array, oid_block_p->last_oid_idx))
	{
	  has_entries = true;
	}
    }

  return has_entries;
}

static void
qmgr_clear_relative_cache_entries (THREAD_ENTRY * thread_p, QMGR_TRAN_ENTRY * tran_entry_p)
{
  OID_BLOCK_LIST *oid_block_p;
  OID *class_oid_p;
  int i;

  for (oid_block_p = tran_entry_p->modified_classes_p; oid_block_p; oid_block_p = oid_block_p->next)
    {
      for (i = 0, class_oid_p = oid_block_p->oid_array; i < oid_block_p->last_oid_idx; i++, class_oid_p++)
	{
	  if (xcache_invalidate_qcaches (thread_p, class_oid_p) != NO_ERROR)
	    {
	      er_log_debug (ARG_FILE_LINE,
			    "qm_clear_trans_wakeup: qexec_clear_list_cache_by_class failed for class { %d %d %d }\n",
			    class_oid_p->pageid, class_oid_p->slotid, class_oid_p->volid);
	    }
	}
    }
}

/*
 * qmgr_is_related_class_modified () - whether the transaction changed a class the query reads (its result in the
 *				       cache does not have the changes)
 *   return: true if it did
 *   xasl_cache(in) : the XASL cache entry of the query
 *   tran_index(in) : the transaction index
 */
bool
qmgr_is_related_class_modified (THREAD_ENTRY * thread_p, XASL_CACHE_ENTRY * xasl_cache, int tran_index)
{
  QMGR_TRAN_ENTRY *tran_entry_p;
  OID_BLOCK_LIST *oid_block_p;

  tran_entry_p = &qmgr_Query_table.tran_entries_p[tran_index];

  for (oid_block_p = tran_entry_p->modified_classes_p; oid_block_p; oid_block_p = oid_block_p->next)
    {
      QMGR_QUERY_ENTRY *query_p;
      OID *class_oid_p;
      int oid_idx, i;

      for (i = 0; i < oid_block_p->last_oid_idx; i++)
	{
	  class_oid_p = &oid_block_p->oid_array[i];
	  for (oid_idx = 0; oid_idx < xasl_cache->n_related_objects; oid_idx++)
	    {
	      if (OID_EQ (&xasl_cache->related_objects[oid_idx].oid, class_oid_p))
		{
		  /* Found relation. */
		  return true;
		}
	    }
	}
    }

  return false;
}

/*
 * qmgr_has_query_in_progress () - whether a query of the transaction is still running
 *   return: true if one is
 *   tran_entry_p(in): the transaction's entry
 */
static bool
qmgr_has_query_in_progress (const QMGR_TRAN_ENTRY * tran_entry_p)
{
  const QMGR_QUERY_ENTRY *query_p;

  for (query_p = tran_entry_p->query_entry_list_p; query_p != NULL; query_p = query_p->next)
    {
      if (query_p->query_status == QUERY_IN_PROGRESS)
	{
	  return true;
	}
    }

  return false;
}

QMGR_TRAN_STATUS
qmgr_check_dblink_trans (THREAD_ENTRY * thread_p, bool is_abort)
{
  int tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
  QMGR_TRAN_ENTRY *tran_entry_p = &qmgr_Query_table.tran_entries_p[tran_index];
  QMGR_TRAN_STATUS status = QMGR_TRAN_TERMINATED;

  /* the transaction ends either way, so the mark never outlives it */
  bool sink_aborted = tran_entry_p->is_dblink_sink_aborted;
  tran_entry_p->is_dblink_sink_aborted = false;

  if (!is_abort && (sink_aborted || qmgr_dblink_is_partial_abort_kept (thread_p)))
    {
      /* A sink statement failed on a connection that could not be rolled back statement by statement,
       * so that connection's remote transaction - including what earlier statements wrote - is already
       * gone. Committing here would report success for work that no longer exists, so refuse it and
       * roll the remaining connections back as well, leaving local and remote both aborted.
       * A partial abort that could not undo its remote DML is refused the same way. Committing would
       * keep remote rows whose local work was undone. */
      const char *partial_abort_msg =
	"a statement or savepoint rollback could not undo its remote DML, so the transaction was rolled back";
      char reason[1024];
      DBLINK_CONN_ENTRY *dblink;

      /* The sink reason comes first. Its remote work is already gone. */
      strncpy_bufsize (reason, sink_aborted ? "a remote DML statement failed and its remote transaction was rolled back"
		       : partial_abort_msg);
      /* why the remote could not be rolled back, taken before the entries are freed */
      for (dblink = tran_entry_p->dblink_entry; !sink_aborted && dblink != NULL; dblink = dblink->next)
	{
	  if (dblink->is_partial_abort_kept && dblink->unmirrored_cause[0] != '\0')
	    {
	      snprintf (reason, sizeof (reason), "%s (%s)", partial_abort_msg, dblink->unmirrored_cause);
	      break;
	    }
	}

      if (tran_entry_p->dblink_entry != NULL)
	{
	  dblink = tran_entry_p->dblink_entry;
	  tran_entry_p->dblink_entry = NULL;
	  (void) dblink_end_tran (dblink, true);
	  tran_entry_p->is_dblink_unresponsive = false;
	}

      tran_entry_p->is_dblink_autocommit = true;
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_DBLINK_TRAN, 1, reason);

      return QMGR_TRAN_DBLINK_ABORTED;
    }

  /*
   * End DBLink connections when:
   *   (a) is_abort=true  - rollback ALL entries unconditionally; XA-prepare will not occur.
   *   (b) is_abort=false, is_dblink_autocommit=true - commit SELECT-only entries (no 2PC participants).
   * Skip when is_abort=false and is_dblink_autocommit=false: DML participants are committed
   * through the 2PC path (dblink_2pc_send_prepare -> dblink_2pc_end_tran).
   */
  if (tran_entry_p->dblink_entry != NULL && (is_abort || tran_entry_p->is_dblink_autocommit))
    {
      /* off the list first: dblink_end_tran () frees the entries one by one, and its requests look at the list */
      DBLINK_CONN_ENTRY *dblink = tran_entry_p->dblink_entry;
      int rc;

      tran_entry_p->dblink_entry = NULL;
      rc = dblink_end_tran (dblink, is_abort);

      if (rc == ER_DBLINK_TRAN)
	{
	  /* remote transactions will be rollbacked */
	  status = QMGR_TRAN_DBLINK_ABORTED;
	  er_log_debug (ARG_FILE_LINE, "dblink transaction is not completed !\n");
	}
      else if (rc != NO_ERROR)
	{
	  /* error occurred while remote transaction is committed or rollbacked */
	  er_log_debug (ARG_FILE_LINE, "dblink transaction is completed with some errors !\n");
	}

      tran_entry_p->is_dblink_autocommit = true;
      tran_entry_p->is_dblink_unresponsive = false;
    }

  return status;
}

/*
 * qmgr_clear_trans_wakeup () -
 *   return:
 *   tran_index(in)     : Log Transaction index
 *   tran_died(in)      : Flag to indicate if the transaction has died
 *   is_abort(in)       :
 *
 * Note: This routine is called by the transaction manager and perfoms
 * a clean_up processing for the given transaction index. For
 * each non-repetitive query (that is not currently executing)
 * issued by the transaction, it
 * destroys the query result file, the XASL tree plan and
 * invalidates the query entry(identifier). For each repetitive
 * query issued by the transaction, it destroys the query result
 * file, however it destroys the XASL tree plan and the query
 * entry(identifier), only if the transaction has died. The XASL
 * tree plan for repetitive queries is kept for aborted
 * transactions because it can still be used by the transaction
 * to execute queries.
 */
void
qmgr_clear_trans_wakeup (THREAD_ENTRY * thread_p, int tran_index, bool is_tran_died, bool is_abort)
{
  QMGR_QUERY_ENTRY *query_p, *q;
  QMGR_TRAN_ENTRY *tran_entry_p;

  /* for bulletproofing check if tran_index is a valid index, note that normally this should never happen... */
  if (tran_index >= qmgr_Query_table.num_trans
#if defined (SERVER_MODE)
      || tran_index == LOG_SYSTEM_TRAN_INDEX
#endif
    )
    {
#ifdef QP_DEBUG
      er_log_debug (ARG_FILE_LINE, "qm_clear_trans_wakeup:Invalid transaction index %d called...\n", tran_index);
#endif
      return;
    }

  tran_entry_p = &qmgr_Query_table.tran_entries_p[tran_index];

  /* The mark must not outlive the transaction that set it. qmgr_check_dblink_trans() clears it on the
   * commit and abort paths that go through xtran_server_commit()/xtran_server_abort(), but a transaction
   * can also end through log_abort() alone - log_2pc_attach_client() aborts the attaching client that
   * way before freeing its index. Clearing it here covers that too, since log_abort_local() reaches this
   * function, as do log_commit_local() and logtb_release_tran_index(). Without it the mark reaches
   * whoever is assigned the index next. */
  tran_entry_p->is_dblink_sink_aborted = false;
  tran_entry_p->is_dblink_unresponsive = false;
  pthread_mutex_lock (&tran_entry_p->mutex);
  tran_entry_p->is_dblink_killed = false;
  pthread_mutex_unlock (&tran_entry_p->mutex);

  /* Each cursor rewind scan releases its shared connection when its query ends.
   * So none should be left here. If a query of the transaction is still running, its scans may
   * still use their connections. They are left for those scans to release.
   * Clearing the list here also covers a transaction that ends through log_abort() alone and an
   * index that is released without an abort. */
  if (tran_entry_p->dblink_rewind_entry != NULL && !qmgr_has_query_in_progress (tran_entry_p))
    {
      assert (false);
      dblink_end_rewind_conns (tran_entry_p->dblink_rewind_entry);
      tran_entry_p->dblink_rewind_entry = NULL;
    }

  /* if the transaction is committing, clear relative cache entries */
  if (tran_entry_p->modified_classes_p)
    {
      if (!is_abort && !QFILE_IS_LIST_CACHE_DISABLED
	  && qmgr_record_modified_classes (thread_p, tran_index, tran_entry_p))
	{
	  qmgr_clear_relative_cache_entries (thread_p, tran_entry_p);
	}
      qmgr_free_oid_block (thread_p, tran_entry_p->modified_classes_p);
      tran_entry_p->modified_classes_p = NULL;
    }
  if (tran_entry_p->query_entry_list_p == NULL)
    {
      return;
    }

  bool is_pl_session_running = session_is_pl_session_running (thread_p);
#if defined (SERVER_MODE) && !defined (NDEBUG)
  /* there should be no active query */
  for (query_p = tran_entry_p->query_entry_list_p; query_p != NULL; query_p = query_p->next)
    {
      if (is_pl_session_running && query_p->query_status == QUERY_IN_PROGRESS)
	{
	  er_log_debug (ARG_FILE_LINE, "query %llu is in progress, including an SP that contains COMMIT or ROLLBACK\n",
			(unsigned long long) query_p->query_id);
	}
      else
	{
	  assert (query_p->query_status == QUERY_COMPLETED);
	}
    }
#endif

  query_p = tran_entry_p->query_entry_list_p;
  while (query_p)
    {
      if (is_pl_session_running && query_p->query_status == QUERY_IN_PROGRESS)
	{
	  query_p = query_p->next;
	  continue;
	}

      if (query_p->is_holdable)
	{
	  if (is_abort || is_tran_died)
	    {
	      /* Make sure query entry info is not leaked in session. */
	      xsession_clear_query_entry_info (thread_p, query_p->query_id);
	    }
	  else
	    {
	      /* this is a commit and we have to add the result to the holdable queries list. */
	      if (query_p->query_status != QUERY_COMPLETED)
		{
		  er_log_debug (ARG_FILE_LINE, "query %llu not completed !\n", (unsigned long long) query_p->query_id);
		}
	      else
		{
		  er_log_debug (ARG_FILE_LINE, "query %llu is completed!\n", (unsigned long long) query_p->query_id);
		}
	      xsession_store_query_entry_info (thread_p, query_p);
	      /* reset result info */
	      query_p->list_id = NULL;
	      query_p->temp_vfid = NULL;
	    }
	}

      /* destroy the query result if not destroyed yet */
      if (query_p->list_id)
	{
	  qfile_close_list (thread_p, query_p->list_id);
	  QFILE_FREE_AND_INIT_LIST_ID (query_p->list_id);
	}

      if (query_p->temp_vfid != NULL)
	{
	  (void) qmgr_free_query_temp_file_helper (thread_p, query_p);
	}

      XASL_ID_SET_NULL (&query_p->xasl_id);

      /* end use of the list file of the cached result */
      if (query_p->xasl_ent != NULL && query_p->list_ent != NULL
	  && !qmgr_is_list_cache_entry_held_by_other_query (tran_entry_p, query_p, query_p->list_ent))
	{
	  (void) qfile_end_use_of_list_cache_entry (thread_p, query_p->list_ent, false);
	}
      query_p->list_ent = NULL;

      if (is_tran_died || is_abort)
	{
	  if (query_p->qctx != NULL)
	    {
	      rtmem_qctx_mark_abnormal (query_p->qctx);
	    }
	}

      /* remove query entry */
      tran_entry_p->query_entry_list_p = query_p->next;
      qmgr_free_query_entry (thread_p, tran_entry_p, query_p);

      query_p = tran_entry_p->query_entry_list_p;
    }

  if (!is_pl_session_running)
    {
      assert (tran_entry_p->query_entry_list_p == NULL);
    }
  tran_entry_p->trans_stat = QMGR_TRAN_TERMINATED;
}

#if defined(ENABLE_UNUSED_FUNCTION)
/*
 * qmgr_get_tran_status () -
 *   return:
 *   tran_index(in)     :
 */
QMGR_TRAN_STATUS
qmgr_get_tran_status (THREAD_ENTRY * thread_p, int tran_index)
{
  if (tran_index >= 0)
    {
      tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
    }

  return qmgr_Query_table.tran_entries_p[tran_index].trans_stat;
}

/*
 * qmgr_set_tran_status () -
 *   return:
 *   tran_index(in)     :
 *   trans_status(in)   :
 */
void
qmgr_set_tran_status (THREAD_ENTRY * thread_p, int tran_index, QMGR_TRAN_STATUS trans_status)
{
  if (tran_index >= 0)
    {
      tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
    }

  qmgr_Query_table.tran_entries_p[tran_index].trans_stat = trans_status;
}
#endif /* ENABLE_UNUSED_FUNCTION */

/*
 * qmgr_free_oid_block () -
 *   return:
 *   oid_block(in)      :
 */
static void
qmgr_free_oid_block (THREAD_ENTRY * thread_p, OID_BLOCK_LIST * oid_block_p)
{
  OID_BLOCK_LIST *p;

  while (oid_block_p)
    {
      p = oid_block_p;
      oid_block_p = p->next;
      free (p);
    }
}

/*
 * qmgr_add_modified_class () -
 *   return:
 *   class_oid(in)      :
 */
void
qmgr_add_modified_class (THREAD_ENTRY * thread_p, const OID * class_oid_p)
{
  int tran_index;
  QMGR_TRAN_ENTRY *tran_entry_p;
  OID_BLOCK_LIST *oid_block_p, *tmp_oid_block_p;
  OID *tmp_oid_p;
  int i;
  bool found;

  tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
  tran_entry_p = &qmgr_Query_table.tran_entries_p[tran_index];
  if (tran_entry_p->modified_classes_p == NULL)
    {
      tran_entry_p->modified_classes_p = (OID_BLOCK_LIST *) malloc (sizeof (OID_BLOCK_LIST));
      if (tran_entry_p->modified_classes_p == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (OID_BLOCK_LIST));
	  return;
	}
      tran_entry_p->modified_classes_p->last_oid_idx = 0;
      tran_entry_p->modified_classes_p->next = NULL;
    }

  found = false;
  tmp_oid_block_p = tran_entry_p->modified_classes_p;
  do
    {
      oid_block_p = tmp_oid_block_p;
      for (i = 0, tmp_oid_p = oid_block_p->oid_array; i < oid_block_p->last_oid_idx; i++, tmp_oid_p++)
	{
	  if (OID_EQ (class_oid_p, tmp_oid_p))
	    {
	      found = true;
	      break;
	    }
	}
      tmp_oid_block_p = oid_block_p->next;
    }
  while (tmp_oid_block_p);

  if (!found)
    {
      if (oid_block_p->last_oid_idx < OID_BLOCK_ARRAY_SIZE)
	{
	  oid_block_p->oid_array[oid_block_p->last_oid_idx++] = *class_oid_p;
	}
      else if ((oid_block_p->next = (OID_BLOCK_LIST *) malloc (sizeof (OID_BLOCK_LIST))))
	{
	  oid_block_p = oid_block_p->next;
	  oid_block_p->last_oid_idx = 0;
	  oid_block_p->next = NULL;
	  oid_block_p->oid_array[oid_block_p->last_oid_idx++] = *class_oid_p;
	}
      else
	{
	  assert (false);
	}
    }
}

/*
 *       	     PAGE ALLOCATION/DEALLOCATION ROUTINES
 */

/*
 * qmgr_get_old_page () -
 *   return:
 *   vpidp(in)  :
 *   tfile_vfidp(in)    :
 */
PAGE_PTR
qmgr_get_old_page (THREAD_ENTRY * thread_p, VPID * vpid_p, QMGR_TEMP_FILE * tfile_vfid_p)
{
  int tran_index;
  PAGE_PTR page_p;
#if defined(SERVER_MODE)
  bool dummy;
#endif /* SERVER_MODE */

  if (vpid_p->volid == NULL_VOLID && tfile_vfid_p == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_INVALID_TEMP_FILE, 1, LOG_FIND_THREAD_TRAN_INDEX (thread_p));
      return NULL;
    }

  if (vpid_p->volid == NULL_VOLID)
    {
      /* return memory buffer */
      tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);

      if (vpid_p->pageid >= 0 && vpid_p->pageid <= tfile_vfid_p->membuf_last)
	{
	  page_p = tfile_vfid_p->membuf[vpid_p->pageid];

	  /* interrupt check */
#if defined (SERVER_MODE)
	  if (logtb_get_check_interrupt (thread_p) == true
	      && logtb_is_interrupted_tran (thread_p, true, &dummy, tran_index) == true)
	    {
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_INTERRUPTED, 0);
	      page_p = NULL;
	    }
#endif
	}
      else
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_INVALID_TEMP_FILE, 1, tran_index);
	  page_p = NULL;
	}
    }
  else
    {
      /* return temp file page */
      page_p = pgbuf_fix (thread_p, vpid_p, OLD_PAGE, PGBUF_LATCH_WRITE, PGBUF_UNCONDITIONAL_LATCH);

      if (page_p != NULL)
	{
#if !defined (NDEBUG)
	  (void) pgbuf_check_page_ptype (thread_p, page_p, PAGE_QRESULT);
#endif /* !NDEBUG */
	}
    }

  return page_p;
}

/*
 * qmgr_free_old_page () -
 *   return:
 *   page_ptr(in)       :
 *   tfile_vfidp(in)    :
 */
void
qmgr_free_old_page (THREAD_ENTRY * thread_p, PAGE_PTR page_p, QMGR_TEMP_FILE * tfile_vfid_p)
{
  QMGR_PAGE_TYPE page_type;

  if (page_p == NULL)
    {
      assert (0);
      return;
    }
  if (tfile_vfid_p == NULL)
    {
      pgbuf_unfix (thread_p, page_p);
      return;
    }

  page_type = qmgr_get_page_type (page_p, tfile_vfid_p);
  if (page_type == QMGR_UNKNOWN_PAGE)
    {
      assert (false);
      return;
    }

  if (page_type == QMGR_TEMP_FILE_PAGE)
    {
      /* The list files came from list file cache have no tfile_vfid_p. */
      pgbuf_unfix (thread_p, page_p);
    }
#if defined (SERVER_MODE)
  else
    {
      assert (page_type == QMGR_MEMBUF_PAGE);
    }
#endif
}

PAGE_PTR
qmgr_get_old_page_read_only (THREAD_ENTRY * thread_p, VPID * vpid_p, QMGR_TEMP_FILE * tfile_vfid_p)
{
  int tran_index;
  PAGE_PTR page_p;
#if defined(SERVER_MODE)
  bool dummy;
#endif /* SERVER_MODE */

  if (vpid_p->volid == NULL_VOLID && tfile_vfid_p == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_INVALID_TEMP_FILE, 1, LOG_FIND_THREAD_TRAN_INDEX (thread_p));
      return NULL;
    }

  if (vpid_p->volid == NULL_VOLID)
    {
      /* return memory buffer */
      tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);

      if (vpid_p->pageid >= 0 && vpid_p->pageid <= tfile_vfid_p->membuf_last)
	{
	  page_p = tfile_vfid_p->membuf[vpid_p->pageid];

	  /* interrupt check */
#if defined (SERVER_MODE)
	  if (logtb_get_check_interrupt (thread_p) == true
	      && logtb_is_interrupted_tran (thread_p, true, &dummy, tran_index) == true)
	    {
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_INTERRUPTED, 0);
	      page_p = NULL;
	    }
#endif
	}
      else
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_INVALID_TEMP_FILE, 1, tran_index);
	  page_p = NULL;
	}
    }
  else
    {
      /* return temp file page */
      page_p = pgbuf_fix (thread_p, vpid_p, OLD_PAGE, PGBUF_LATCH_READ, PGBUF_UNCONDITIONAL_LATCH);

      if (page_p != NULL)
	{
#if !defined (NDEBUG)
	  (void) pgbuf_check_page_ptype (thread_p, page_p, PAGE_QRESULT);
#endif /* !NDEBUG */
	}
    }

  return page_p;
}

/*
 * qmgr_set_dirty_page () -
 *   return:
 *   page_ptr(in)       :
 *   free_page(in)      :
 *   addrp(in)  :
 *   tfile_vfidp(in)    :
 */
void
qmgr_set_dirty_page (THREAD_ENTRY * thread_p, PAGE_PTR page_p, int free_page, LOG_DATA_ADDR * addr_p,
		     QMGR_TEMP_FILE * tfile_vfid_p)
{
  QMGR_PAGE_TYPE page_type;

  page_type = qmgr_get_page_type (page_p, tfile_vfid_p);
  if (page_type == QMGR_UNKNOWN_PAGE)
    {
      assert (false);
      return;
    }

  if (page_type == QMGR_TEMP_FILE_PAGE)
    {
      log_skip_logging (thread_p, addr_p);
      pgbuf_set_dirty (thread_p, page_p, free_page);
    }
#if defined (SERVER_MODE)
  else if (free_page == (int) FREE)
    {
      assert (page_type == QMGR_MEMBUF_PAGE);
    }
#endif
}

/*
 * qmgr_get_new_page () -
 *   return: PAGE_PTR
 *   vpidp(in)  : Set to the allocated real page identifier
 *   tfile_vfidp(in)    : Query Associated with the XASL tree
 *
 * Note: A new query file page is allocated and returned. The page fetched and returned, is not locked.
 * This routine is called succesively to allocate pages for the query result files (list files) or XASL tree files.
 * If an error occurs, NULL pointer is returned.
 */
PAGE_PTR
qmgr_get_new_page (THREAD_ENTRY * thread_p, VPID * vpid_p, QMGR_TEMP_FILE * tfile_vfid_p)
{
  PAGE_PTR page_p;
  QMGR_QUERY_ENTRY *query_p = NULL;

  if (tfile_vfid_p == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_INVALID_TEMP_FILE, 1, LOG_FIND_THREAD_TRAN_INDEX (thread_p));
      return NULL;
    }

  /* first page, return memory buffer instead real temp file page */
  if (tfile_vfid_p->membuf != NULL && tfile_vfid_p->membuf_last < tfile_vfid_p->membuf_npages - 1)
    {
      vpid_p->volid = NULL_VOLID;
      vpid_p->pageid = ++(tfile_vfid_p->membuf_last);
      return tfile_vfid_p->membuf[tfile_vfid_p->membuf_last];
    }

  /* memory buffer is exhausted; create temp file */
  if (VFID_ISNULL (&tfile_vfid_p->temp_vfid))
    {
      TDE_ALGORITHM tde_algo = TDE_ALGORITHM_NONE;
      if (file_create_temp (thread_p, 1, &tfile_vfid_p->temp_vfid) != NO_ERROR)
	{
	  ASSERT_ERROR ();
	  return NULL;
	}
      tfile_vfid_p->temp_file_type = FILE_TEMP;

      if (tfile_vfid_p->tde_encrypted)
	{
	  tde_algo = (TDE_ALGORITHM) prm_get_integer_value (PRM_ID_TDE_DEFAULT_ALGORITHM);

	  if (file_apply_tde_algorithm (thread_p, &tfile_vfid_p->temp_vfid, tde_algo) != NO_ERROR)
	    {
	      ASSERT_ERROR ();
	      file_temp_retire (thread_p, &tfile_vfid_p->temp_vfid);
	      VFID_SET_NULL (&tfile_vfid_p->temp_vfid);
	      return NULL;
	    }
	}
    }

  /* try to get pages from an external temp file */
  page_p = qmgr_get_external_file_page (thread_p, vpid_p, tfile_vfid_p);
  if (page_p == NULL)
    {
      /* more temp file page is unavailable; cause error to stop the query */
      vpid_p->pageid = NULL_PAGEID;
      if (er_errid () == ER_FILE_NOT_ENOUGH_PAGES_IN_VOLUME)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_OUT_OF_TEMP_SPACE, 0);
	}
    }

  return page_p;
}

/*
 * qmgr_init_external_file_page () - initialize new query result page
 *
 * return        : NO_ERROR
 * thread_p (in) : thread entry
 * page (in)     : new page
 * args (in)     : not used
 */
static int
qmgr_init_external_file_page (THREAD_ENTRY * thread_p, PAGE_PTR page, void *args)
{
  QFILE_PAGE_HEADER page_header = QFILE_PAGE_HEADER_INITIALIZER;

  pgbuf_set_page_ptype (thread_p, page, PAGE_QRESULT);
  qmgr_put_page_header (page, &page_header);
  pgbuf_set_dirty (thread_p, page, DONT_FREE);

  return NO_ERROR;
}

/*
 * qmgr_get_external_file_page () -
 *   return: PAGE_PTR
 *   vpid(in)   : Set to the allocated virtual page identifier
 *   tmp_vfid(in)       : tempfile_vfid struct pointer
 *
 * Note: This function tries to allocate a new page from an external query file, fetchs and returns the page pointer.
 * Since pages are not shared by different transactions, it does not lock the page on fetching.
 * If it can not allocate a new page, necessary error code is set and NULL pointer is returned.
 */
static PAGE_PTR
qmgr_get_external_file_page (THREAD_ENTRY * thread_p, VPID * vpid_p, QMGR_TEMP_FILE * tmp_vfid_p)
{
  PAGE_PTR page_p = NULL;

  VPID_SET_NULL (vpid_p);
  if (file_alloc (thread_p, &tmp_vfid_p->temp_vfid, qmgr_init_external_file_page, NULL, vpid_p, &page_p) != NO_ERROR)
    {
      ASSERT_ERROR ();
      return NULL;
    }
  assert (page_p != NULL);
  assert (pgbuf_get_page_ptype (thread_p, page_p) == PAGE_QRESULT);
  return page_p;
}

static QMGR_TEMP_FILE *
qmgr_allocate_tempfile_with_buffer_qctx (THREAD_ENTRY * thread_p, rtmem_query_ctx_t * qctx, int num_buffer_pages,
					 bool track_external)
{
  size_t hdr_size;
  size_t size;
  QMGR_TEMP_FILE *tempfile_p;
  rtmem_query_account_t *ext_account = NULL;

  hdr_size = DB_ALIGN (sizeof (QMGR_TEMP_FILE), MAX_ALIGNMENT);
  hdr_size += DB_ALIGN (sizeof (PAGE_PTR) * num_buffer_pages, MAX_ALIGNMENT);
  size = hdr_size + DB_PAGESIZE * num_buffer_pages;

  if (qctx != NULL)
    {
      tempfile_p =
	(QMGR_TEMP_FILE *) rtmem_qctx_alloc_for (qctx, size, "temporary file of a query with its memory pages");
    }
  else
    {
      tempfile_p = (QMGR_TEMP_FILE *) malloc (size);
      if (tempfile_p != NULL && track_external)
	{
	  ext_account = session_get_or_create_rtmem_account (thread_p);
	  rtmem_account_add_external_untunable (ext_account, (int64_t) size);
	}
    }
  if (tempfile_p == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, size);
      return NULL;
    }
  /* Zero only the header and PAGE_PTR array; callers initialize each membuf page header. */
  memset (tempfile_p, 0x00, hdr_size);
  tempfile_p->qctx = qctx;
  tempfile_p->ext_account = ext_account;
  tempfile_p->alloc_bytes = (qctx != NULL || track_external) ? size : 0;

  return tempfile_p;
}

static QMGR_TEMP_FILE *
qmgr_allocate_tempfile_with_buffer (int num_buffer_pages)
{
  return qmgr_allocate_tempfile_with_buffer_qctx (NULL, NULL, num_buffer_pages, false);
}

static void
qmgr_release_tempfile_mem (QMGR_TEMP_FILE * tempfile_p)
{
  if (tempfile_p == NULL)
    {
      return;
    }
  if (tempfile_p->qctx != NULL)
    {
      rtmem_query_ctx_t *qctx = tempfile_p->qctx;
      tempfile_p->qctx = NULL;
      rtmem_free (rtmem_qctx_to_heap_id (qctx), tempfile_p);
    }
  else
    {
      if (tempfile_p->alloc_bytes > 0)
	{
	  rtmem_account_add_external_untunable (tempfile_p->ext_account, -((int64_t) tempfile_p->alloc_bytes));
	}
      if (tempfile_p->ext_account != NULL)
	{
	  rtmem_account_unref (tempfile_p->ext_account);
	  tempfile_p->ext_account = NULL;
	}
      free (tempfile_p);
    }
}

rtmem_query_ctx_t *
qmgr_get_query_ctx (THREAD_ENTRY * thread_p, QUERY_ID query_id)
{
  QMGR_QUERY_ENTRY *query_p;
  QMGR_TRAN_ENTRY *tran_entry_p;
  int tran_index;
  rtmem_query_ctx_t *qctx = NULL;

  if (qmgr_Query_table.tran_entries_p == NULL || query_id == NULL_QUERY_ID)
    {
      return NULL;
    }

  tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
  if (tran_index < 0 || tran_index >= qmgr_Query_table.num_trans)
    {
      return NULL;
    }

  tran_entry_p = &qmgr_Query_table.tran_entries_p[tran_index];
  pthread_mutex_lock (&tran_entry_p->mutex);
  query_p = qmgr_find_query_entry (tran_entry_p->query_entry_list_p, query_id);
  if (query_p != NULL)
    {
      qctx = query_p->qctx;
    }
  pthread_mutex_unlock (&tran_entry_p->mutex);

  return qctx;
}

/*
 * qmgr_create_new_temp_file () -
 *   return:
 *   query_id(in)       :
 */
QMGR_TEMP_FILE *
qmgr_create_new_temp_file (THREAD_ENTRY * thread_p, QUERY_ID query_id, QMGR_TEMP_FILE_MEMBUF_TYPE membuf_type)
{
  QMGR_QUERY_ENTRY *query_p;
  QMGR_TRAN_ENTRY *tran_entry_p;
  rtmem_query_ctx_t *qctx = NULL;
  int tran_index, i, num_buffer_pages;
  QMGR_TEMP_FILE *tfile_vfid_p, *temp;
  PAGE_PTR page_p;
  QFILE_PAGE_HEADER pgheader = { 0, NULL_PAGEID, NULL_PAGEID, 0, NULL_PAGEID, NULL_VOLID, NULL_VOLID, NULL_VOLID };
  static int temp_mem_buffer_pages = prm_get_integer_value (PRM_ID_TEMP_MEM_BUFFER_PAGES);

  tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
  tran_entry_p = &qmgr_Query_table.tran_entries_p[tran_index];

  pthread_mutex_lock (&tran_entry_p->mutex);
  if (qmgr_Query_table.tran_entries_p != NULL)
    {
      query_p = qmgr_find_query_entry (tran_entry_p->query_entry_list_p, query_id);
    }
  else
    {
      query_p = NULL;
    }
  if (query_p == NULL)
    {
      pthread_mutex_unlock (&tran_entry_p->mutex);
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_UNKNOWN_QUERYID, 1, query_id);
      return NULL;
    }
  if (!query_p->is_holdable && query_p->qctx != NULL)
    {
      qctx = query_p->qctx;
      rtmem_qctx_attach (qctx);
    }
  pthread_mutex_unlock (&tran_entry_p->mutex);

  if (membuf_type == TEMP_FILE_MEMBUF_NONE)
    {
      /* not cached: created when needed and freed when released */
      num_buffer_pages = 0;
      tfile_vfid_p = qmgr_allocate_tempfile_with_buffer_qctx (thread_p, qctx, num_buffer_pages, (qctx == NULL));
      if (tfile_vfid_p == NULL)
	{
	  if (qctx != NULL)
	    {
	      rtmem_qctx_detach (qctx);
	    }
	  return NULL;
	}

      tfile_vfid_p->membuf = NULL;
      tfile_vfid_p->membuf_last = temp_mem_buffer_pages - 1;
    }
  else if (QMGR_IS_VALID_MEMBUF_TYPE (membuf_type))
    {
      num_buffer_pages =
	((membuf_type == TEMP_FILE_MEMBUF_NORMAL) ? temp_mem_buffer_pages : qmgr_get_key_buffer_pages ());

      if (qctx != NULL)
	{
	  tfile_vfid_p = qmgr_allocate_tempfile_with_buffer_qctx (thread_p, qctx, num_buffer_pages, false);
	}
      else
	{
	  tfile_vfid_p = qmgr_get_temp_file_from_list (&qmgr_Query_table.temp_file_list[membuf_type]);
	  if (tfile_vfid_p == NULL)
	    {
	      tfile_vfid_p = qmgr_allocate_tempfile_with_buffer_qctx (thread_p, NULL, num_buffer_pages, true);
	    }
	}
      if (tfile_vfid_p == NULL)
	{
	  if (qctx != NULL)
	    {
	      rtmem_qctx_detach (qctx);
	    }
	  return NULL;
	}

      tfile_vfid_p->membuf = (PAGE_PTR *) ((PAGE_PTR) tfile_vfid_p + DB_ALIGN (sizeof (QMGR_TEMP_FILE), MAX_ALIGNMENT));
      tfile_vfid_p->membuf_last = -1;

      page_p =
	(PAGE_PTR) ((PAGE_PTR) tfile_vfid_p->membuf + DB_ALIGN (sizeof (PAGE_PTR) * num_buffer_pages, MAX_ALIGNMENT));

      for (i = 0; i < num_buffer_pages; i++)
	{
	  tfile_vfid_p->membuf[i] = page_p;
	  qmgr_put_page_header (page_p, &pgheader);
	  page_p += DB_PAGESIZE;
	}
    }
  else
    {
      if (qctx != NULL)
	{
	  rtmem_qctx_detach (qctx);
	}
      assert (false);		/* impossible case: an invalid membuf type */
      return NULL;
    }

  /* initialize tfile_vfid */
  VFID_SET_NULL (&tfile_vfid_p->temp_vfid);
  tfile_vfid_p->temp_file_type = FILE_TEMP;
  tfile_vfid_p->membuf_npages = num_buffer_pages;
  tfile_vfid_p->membuf_type = membuf_type;
  tfile_vfid_p->preserved = false;
  tfile_vfid_p->tde_encrypted = false;

  pthread_mutex_lock (&tran_entry_p->mutex);
  /* re-verify query entry */
  if (qmgr_Query_table.tran_entries_p != NULL)
    {
      query_p = qmgr_find_query_entry (tran_entry_p->query_entry_list_p, query_id);
    }
  else
    {
      query_p = NULL;
    }

  if (query_p == NULL)
    {
      pthread_mutex_unlock (&tran_entry_p->mutex);
      qmgr_release_tempfile_mem (tfile_vfid_p);
      if (qctx != NULL)
	{
	  rtmem_qctx_detach (qctx);
	}
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_UNKNOWN_QUERYID, 1, query_id);
      return NULL;
    }

  if (query_p->includes_tde_class)
    {
      tfile_vfid_p->tde_encrypted = true;
    }

  /* chain allocated tfile_vfid to the query_entry */
  temp = query_p->temp_vfid;
  query_p->temp_vfid = tfile_vfid_p;
  if (temp != NULL)
    {
      /* link to the list */
      tfile_vfid_p->next = temp;
      tfile_vfid_p->prev = temp->prev;
      tfile_vfid_p->prev->next = tfile_vfid_p;
      temp->prev = tfile_vfid_p;
    }
  else
    {
      tfile_vfid_p->next = tfile_vfid_p;
      tfile_vfid_p->prev = tfile_vfid_p;
    }

  /* increment the counter of query entry */
  query_p->num_tmp++;
  pthread_mutex_unlock (&tran_entry_p->mutex);

  if (qctx != NULL)
    {
      rtmem_qctx_detach (qctx);
    }

  return tfile_vfid_p;
}

/*
 * qmgr_create_result_file () - create a temporary file for query result
 *   return:
 *   query_id(in)       :
 */
QMGR_TEMP_FILE *
qmgr_create_result_file (THREAD_ENTRY * thread_p, QUERY_ID query_id)
{
  QMGR_QUERY_ENTRY *query_p;
  int tran_index;
  QMGR_TEMP_FILE *tfile_vfid_p, *temp;
  QMGR_TRAN_ENTRY *tran_entry_p;
  rtmem_query_ctx_t *qctx = NULL;
  TDE_ALGORITHM tde_algo = TDE_ALGORITHM_NONE;

  tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
  tran_entry_p = &(qmgr_Query_table.tran_entries_p[tran_index]);

  /* find the query entry first so we know whether to allocate from query_ctx */
  if (qmgr_Query_table.tran_entries_p != NULL)
    {
      pthread_mutex_lock (&tran_entry_p->mutex);
      query_p = qmgr_find_query_entry (tran_entry_p->query_entry_list_p, query_id);
      if (query_p != NULL && !query_p->is_holdable && query_p->qctx != NULL)
	{
	  qctx = query_p->qctx;
	  rtmem_qctx_attach (qctx);
	}
      pthread_mutex_unlock (&tran_entry_p->mutex);
    }
  else
    {
      query_p = NULL;
    }

  if (query_p == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_UNKNOWN_QUERYID, 1, query_id);
      return NULL;
    }

  tfile_vfid_p = qmgr_allocate_tempfile_with_buffer_qctx (thread_p, qctx, 0, (qctx == NULL));
  if (tfile_vfid_p == NULL)
    {
      if (qctx != NULL)
	{
	  rtmem_qctx_detach (qctx);
	}
      return NULL;
    }

  VFID_SET_NULL (&tfile_vfid_p->temp_vfid);

  if (file_create_query_area (thread_p, &tfile_vfid_p->temp_vfid) != NO_ERROR)
    {
      qmgr_release_tempfile_mem (tfile_vfid_p);
      if (qctx != NULL)
	{
	  rtmem_qctx_detach (qctx);
	}
      return NULL;
    }

  tfile_vfid_p->temp_file_type = FILE_QUERY_AREA;

  tfile_vfid_p->membuf_last = prm_get_integer_value (PRM_ID_TEMP_MEM_BUFFER_PAGES) - 1;
  tfile_vfid_p->membuf = NULL;
  tfile_vfid_p->membuf_npages = 0;
  tfile_vfid_p->membuf_type = TEMP_FILE_MEMBUF_NONE;
  tfile_vfid_p->preserved = false;
  tfile_vfid_p->tde_encrypted = false;

  if (query_p->includes_tde_class)
    {
      tfile_vfid_p->tde_encrypted = true;
      tde_algo = (TDE_ALGORITHM) prm_get_integer_value (PRM_ID_TDE_DEFAULT_ALGORITHM);
      if (file_apply_tde_algorithm (thread_p, &tfile_vfid_p->temp_vfid, tde_algo) != NO_ERROR)
	{
	  file_temp_retire (thread_p, &tfile_vfid_p->temp_vfid);
	  qmgr_release_tempfile_mem (tfile_vfid_p);
	  if (qctx != NULL)
	    {
	      rtmem_qctx_detach (qctx);
	    }
	  return NULL;
	}
    }

  if (qmgr_is_allowed_result_cache (query_p->query_flag))
    {
      file_temp_preserve (thread_p, &tfile_vfid_p->temp_vfid);
      tfile_vfid_p->preserved = true;
    }

  /* chain the tfile_vfid to the query_entry->temp_vfid */
  pthread_mutex_lock (&tran_entry_p->mutex);
  query_p = qmgr_find_query_entry (tran_entry_p->query_entry_list_p, query_id);
  if (query_p == NULL)
    {
      pthread_mutex_unlock (&tran_entry_p->mutex);
      if (tfile_vfid_p->preserved)
	{
	  (void) file_temp_retire_preserved (thread_p, &tfile_vfid_p->temp_vfid);
	}
      else
	{
	  file_temp_retire (thread_p, &tfile_vfid_p->temp_vfid);
	}
      qmgr_release_tempfile_mem (tfile_vfid_p);
      if (qctx != NULL)
	{
	  rtmem_qctx_detach (qctx);
	}
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_UNKNOWN_QUERYID, 1, query_id);
      return NULL;
    }
  temp = query_p->temp_vfid;
  query_p->temp_vfid = tfile_vfid_p;
  if (temp != NULL)
    {
      /* insert into the head of the double linked list */
      tfile_vfid_p->next = temp;
      tfile_vfid_p->prev = temp->prev;
      tfile_vfid_p->prev->next = tfile_vfid_p;
      temp->prev = tfile_vfid_p;
    }
  else
    {
      /* first one */
      tfile_vfid_p->next = tfile_vfid_p;
      tfile_vfid_p->prev = tfile_vfid_p;
    }

  /* increment the counter of query entry */
  query_p->num_tmp++;
  pthread_mutex_unlock (&tran_entry_p->mutex);

  if (qctx != NULL)
    {
      rtmem_qctx_detach (qctx);
    }

  return tfile_vfid_p;
}

/*
 * qmgr_free_temp_file_list () - free temporary files in tfile_vfid_p
 * return : error code or NO_ERROR
 * thread_p (in) :
 * tfile_vfid_p (in)  : temporary files list
 * query_id (in)      : query id
 * is_error (in)      : true if query was unsuccessful
 * was_preserved (in) : true if query was preserved
 */
int
qmgr_free_temp_file_list (THREAD_ENTRY * thread_p, QMGR_TEMP_FILE * tfile_vfid_p, QUERY_ID query_id, bool is_error)
{
  QMGR_TEMP_FILE *temp = NULL;
  int rc = NO_ERROR, fd_ret = NO_ERROR;

  /* make sure temp file list is not cyclic */
  assert (tfile_vfid_p->prev == NULL || tfile_vfid_p->prev->next == NULL);

  while (tfile_vfid_p)
    {
      fd_ret = NO_ERROR;
      if ((tfile_vfid_p->temp_file_type != FILE_QUERY_AREA || is_error) && !VFID_ISNULL (&tfile_vfid_p->temp_vfid))
	{
	  if (tfile_vfid_p->preserved)
	    {
	      fd_ret = file_temp_retire_preserved (thread_p, &tfile_vfid_p->temp_vfid);
	      if (fd_ret != NO_ERROR)
		{
		  /* set error but continue with the destroy process */
		  ASSERT_ERROR ();
		  rc = ER_FAILED;
		}
	    }
	  else
	    {
	      fd_ret = file_temp_retire (thread_p, &tfile_vfid_p->temp_vfid);
	      if (fd_ret != NO_ERROR)
		{
		  /* set error but continue with the destroy process */
		  ASSERT_ERROR ();
		  rc = ER_FAILED;
		}
	    }
	}

      temp = tfile_vfid_p;
      tfile_vfid_p = tfile_vfid_p->next;

      if (temp->temp_file_type != FILE_QUERY_AREA)
	{
	  qmgr_put_temp_file_into_list (temp);
	}
      else
	{
	  qmgr_release_tempfile_mem (temp);
	}
    }

  return rc;
}

/*
 * qmgr_free_query_temp_file_helper () -
 *   return: int (NO_ERROR or ER_FAILED)
 *   query_entryp(in/out)   : Query entry ptr to determine what temp file (if any) to destroy
 *
 * Note: Destroy the external temporary file used, if any.
 */
static int
qmgr_free_query_temp_file_helper (THREAD_ENTRY * thread_p, QMGR_QUERY_ENTRY * query_p)
{
  QMGR_TEMP_FILE *tfile_vfid_p;
  int rc = NO_ERROR;

  assert (query_p != NULL);

  if (query_p->temp_vfid != NULL)
    {
      bool is_error = (query_p->errid < 0);

      tfile_vfid_p = query_p->temp_vfid;
      tfile_vfid_p->prev->next = NULL;

      rc = qmgr_free_temp_file_list (thread_p, tfile_vfid_p, query_p->query_id, is_error);

      query_p->temp_vfid = NULL;
    }

  return rc;
}

/*
 * qmgr_free_query_temp_file () -
 *   return: int (NO_ERROR or ER_FAILED)
 *   query_entryp(in/out)   : Query entry ptr to determine what temp file (if any) to destroy
 *   tran_idx(in)       :
 *
 * Note: Destroy the external temporary file used, if any.
 */
static int
qmgr_free_query_temp_file (THREAD_ENTRY * thread_p, QMGR_QUERY_ENTRY * query_p, int tran_index)
{
  int rc;
  QMGR_TRAN_ENTRY *tran_entry_p;

  if (query_p == NULL || qmgr_Query_table.tran_entries_p == NULL)
    {
      return NO_ERROR;
    }

  if (tran_index == NULL_TRAN_INDEX)
    {
      tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
    }

  tran_entry_p = &qmgr_Query_table.tran_entries_p[tran_index];

  rc = NO_ERROR;
  if (query_p->temp_vfid != NULL)
    {
      rc = qmgr_free_query_temp_file_helper (thread_p, query_p);
    }

  return rc;
}

/*
 * qmgr_free_list_temp_file () -
 *   return: int (NO_ERROR or ER_FAILED)
 *   query_id(in) : Query ID to determine what temp file (if any) to destroy
 *   tfile_vfidp(in): Address of QMGR_TEMP_FILE
 *
 * Note: Destroy the external temporary file used, if any.  The caller
 * is responsible for setting pointers to this tmp_vfid to NULL afterwards.
 */
int
qmgr_free_list_temp_file (THREAD_ENTRY * thread_p, QUERY_ID query_id, QMGR_TEMP_FILE * tfile_vfid_p)
{
  QMGR_QUERY_ENTRY *query_p;
  QMGR_TRAN_ENTRY *tran_entry_p;
  int tran_index, rc;

  tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
  tran_entry_p = &qmgr_Query_table.tran_entries_p[tran_index];


  if (qmgr_Query_table.tran_entries_p != NULL)
    {
      pthread_mutex_lock (&tran_entry_p->mutex);
      query_p = qmgr_find_query_entry (tran_entry_p->query_entry_list_p, query_id);
      pthread_mutex_unlock (&tran_entry_p->mutex);
    }
  else
    {
      query_p = NULL;
    }


  if (query_p == NULL)
    {
      return NO_ERROR;
    }

  rc = NO_ERROR;
  if (query_p->temp_vfid)
    {
      if (!VFID_ISNULL (&tfile_vfid_p->temp_vfid))
	{
	  if (tfile_vfid_p->preserved)
	    {
	      if (file_temp_retire_preserved (thread_p, &tfile_vfid_p->temp_vfid) != NO_ERROR)
		{
		  /* stop; return error */
		  rc = ER_FAILED;
		}
	    }
	  else if (file_temp_retire (thread_p, &tfile_vfid_p->temp_vfid) != NO_ERROR)
	    {
	      /* stop; return error */
	      rc = ER_FAILED;
	    }
	  VFID_SET_NULL (&tfile_vfid_p->temp_vfid);
	}
      pthread_mutex_lock (&tran_entry_p->mutex);
      if (query_p->temp_vfid->next == query_p->temp_vfid)
	{
	  query_p->temp_vfid = NULL;
	}
      else
	{
	  tfile_vfid_p->next->prev = tfile_vfid_p->prev;
	  tfile_vfid_p->prev->next = tfile_vfid_p->next;
	  if (query_p->temp_vfid == tfile_vfid_p)
	    {
	      query_p->temp_vfid = tfile_vfid_p->next;
	    }
	}
      pthread_mutex_unlock (&tran_entry_p->mutex);

      if (tfile_vfid_p->temp_file_type != FILE_QUERY_AREA)
	{
	  qmgr_put_temp_file_into_list (tfile_vfid_p);
	}
      else if (tfile_vfid_p)
	{
	  /* free too many temp_file */
	  qmgr_release_tempfile_mem (tfile_vfid_p);
	  tfile_vfid_p = NULL;
	}
    }
  return NO_ERROR;
}

#if defined (SERVER_MODE)
/*
 * qmgr_is_query_interrupted () -
 *   return:
 *   query_id(in)       :
 */
bool
qmgr_is_query_interrupted (THREAD_ENTRY * thread_p, QUERY_ID query_id)
{
  QMGR_QUERY_ENTRY *query_p = NULL;
  QMGR_TRAN_ENTRY *tran_entry_p;
  int tran_index;
  bool dummy;

  /*
   * get query entry - This is done in-line to avoid qmgr_get_query_entry
   * from returning NULL when the query is being interrupted
   */
  if (qmgr_Query_table.tran_entries_p == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_UNKNOWN_QUERYID, 1, query_id);
      return true;
    }

  tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
  tran_entry_p = &qmgr_Query_table.tran_entries_p[tran_index];

  if (rtmem_heap_is_aborted_fast (thread_p->private_heap_id, true) || rtmem_heap_must_fail (thread_p->private_heap_id))
    {
      return true;
    }

  return (logtb_get_check_interrupt (thread_p) && logtb_is_interrupted_tran (thread_p, true, &dummy, tran_index));
}
#endif /* SERVER_MODE */

#if defined (ENABLE_UNUSED_FUNCTION)
/*
 * qmgr_get_query_error_with_entry () -
 *   return:
 *   query_entryp(in)   :
 */
int
qmgr_get_query_error_with_entry (QMGR_QUERY_ENTRY * query_p)
{
  int errid;
  char *er_msg;
  char *error_area, *p;
  int rv;

  errid = query_p->errid;
  er_msg = query_p->er_msg;

  if (errid < 0)
    {
      p = error_area = (char *) malloc (3 * OR_INT_SIZE + strlen (er_msg) + 1);

      if (error_area)
	{
	  p = or_pack_int (p, errid);
	  p = or_pack_int (p, ER_ERROR_SEVERITY);
	  p = or_pack_int (p, strlen (er_msg) + 1);
	  strcpy (p, er_msg);

	  er_set_area_error (error_area);
	  free_and_init (error_area);
	}
    }

  return errid;
}
#endif /* ENABLE_UNUSED_FUNCTION */

/*
 * qmgr_set_query_error () - set current thread's error to query entry
 *   return:
 *   query_id(in)       :
 */
void
qmgr_set_query_error (THREAD_ENTRY * thread_p, QUERY_ID query_id)
{
  QMGR_QUERY_ENTRY *query_p;

  query_p = qmgr_get_query_entry (thread_p, query_id, NULL_TRAN_INDEX);
  if (query_p != NULL)
    {
      if (query_p->errid != NO_ERROR)
	{
	  /* if an error was already set, don't overwrite it */
	  return;
	}

      assert (er_errid () != NO_ERROR);
      query_p->errid = er_errid ();
      if (query_p->errid != NO_ERROR)
	{
#if defined (SERVER_MODE)
	  char *ptr = (char *) er_msg ();

	  if (ptr != NULL)
	    {
	      query_p->er_msg = strdup (ptr);
	    }
	  else
	    {
	      query_p->er_msg = NULL;
	    }
#else
	  query_p->er_msg = (char *) er_msg ();
#endif
	}
      else
	{
	  query_p->er_msg = NULL;
	}
    }
}

#if defined (SERVER_MODE)
/*
 * qmgr_find_leaf () -
 *   return:
 *   xasl(in)   :
 */
static XASL_NODE *
qmgr_find_leaf (XASL_NODE * xasl_p)
{
  /* Search down the left side until a BUILDLIST_PROC node is found */
  for (xasl_p = xasl_p->proc.union_.left; xasl_p; xasl_p = xasl_p->proc.union_.left)
    {
      if (xasl_p->type == BUILDLIST_PROC)
	{
	  break;
	}
    }

  return xasl_p;
}
#endif /* (SERVER_MODE) */

void
qmgr_setup_empty_list_file (char *page_p)
{
  QFILE_PAGE_HEADER header;

  header.pg_tplcnt = 0;
  header.lasttpl_off = QFILE_PAGE_HEADER_SIZE;
  header.prev_pgid = header.next_pgid = header.ovfl_pgid = NULL_PAGEID;
  header.prev_volid = header.next_volid = header.ovfl_volid = NULL_VOLID;

  qmgr_put_page_header (page_p, &header);
}

/*
 * qmgr_initialize_temp_file_list () -
 *   return: none
 *   temp_file_list_p(in): temporary file list to be initialized
 *   membuf_type(in):
 */
void
qmgr_initialize_temp_file_list (QMGR_TEMP_FILE_LIST * temp_file_list_p, QMGR_TEMP_FILE_MEMBUF_TYPE membuf_type)
{
  int i, num_buffer_pages;
  QMGR_TEMP_FILE *temp_file_p;
  int rv;

  assert (temp_file_list_p != NULL && QMGR_IS_VALID_MEMBUF_TYPE (membuf_type));
  if (temp_file_list_p == NULL || !QMGR_IS_VALID_MEMBUF_TYPE (membuf_type))
    {
      return;
    }

  num_buffer_pages = ((membuf_type == TEMP_FILE_MEMBUF_NORMAL) ? prm_get_integer_value (PRM_ID_TEMP_MEM_BUFFER_PAGES)
		      : prm_get_integer_value (PRM_ID_INDEX_SCAN_KEY_BUFFER_PAGES));

  pthread_mutex_init (&temp_file_list_p->mutex, NULL);
  rv = pthread_mutex_lock (&temp_file_list_p->mutex);
  temp_file_list_p->list = NULL;

  for (i = 0; i < QMGR_TEMP_FILE_FREE_LIST_SIZE; i++)
    {
      temp_file_p = qmgr_allocate_tempfile_with_buffer (num_buffer_pages);
      if (temp_file_p == NULL)
	{
	  break;
	}
      /* add to the free list */
      temp_file_p->prev = NULL;
      temp_file_p->next = temp_file_list_p->list;
      temp_file_p->membuf_npages = num_buffer_pages;
      temp_file_p->membuf_type = membuf_type;
      temp_file_list_p->list = temp_file_p;
    }

  temp_file_list_p->count = i;

  pthread_mutex_unlock (&temp_file_list_p->mutex);
}

/*
 * qmgr_finalize_temp_file_list () -
 *   return: none
 *   temp_file_list_p(in): temporary file list to be finalized
 */
void
qmgr_finalize_temp_file_list (QMGR_TEMP_FILE_LIST * temp_file_list_p)
{
  QMGR_TEMP_FILE *temp_file_p;

  assert (temp_file_list_p != NULL);
  if (temp_file_list_p == NULL)
    {
      return;
    }

  while (temp_file_list_p->list)
    {
      temp_file_p = temp_file_list_p->list;
      temp_file_list_p->list = temp_file_p->next;
      free_and_init (temp_file_p);
    }
  temp_file_list_p->count = 0;
  pthread_mutex_destroy (&temp_file_list_p->mutex);
}

/*
 * qmgr_get_temp_file_from_list () -
 *   return: temporary file
 *   temp_file_list_p(in): temporary file list
 */
QMGR_TEMP_FILE *
qmgr_get_temp_file_from_list (QMGR_TEMP_FILE_LIST * temp_file_list_p)
{
  QMGR_TEMP_FILE *temp_file_p = NULL;
  int rv;

  assert (temp_file_list_p != NULL);
  if (temp_file_list_p == NULL)
    {
      return NULL;
    }

  rv = pthread_mutex_lock (&temp_file_list_p->mutex);

  /* delete from the free list */
  if (temp_file_list_p->list)
    {
      temp_file_p = temp_file_list_p->list;
      temp_file_list_p->list = temp_file_p->next;
      temp_file_p->prev = temp_file_p->next = NULL;
      temp_file_list_p->count--;
    }

  pthread_mutex_unlock (&temp_file_list_p->mutex);

  return temp_file_p;
}

/*
 * qmgr_put_temp_file_into_list () -
 *   return: none
 *   temp_file_list_p(in): temporary file list
 */
void
qmgr_put_temp_file_into_list (QMGR_TEMP_FILE * temp_file_p)
{
  QMGR_TEMP_FILE_LIST *temp_file_list_p;
  int rv;

  assert (temp_file_p != NULL);
  if (temp_file_p == NULL)
    {
      return;
    }

  if (temp_file_p->qctx != NULL)
    {
      qmgr_release_tempfile_mem (temp_file_p);
      return;
    }

  temp_file_p->membuf_last = -1;

  if (QMGR_IS_VALID_MEMBUF_TYPE (temp_file_p->membuf_type) && temp_file_p->alloc_bytes == 0)
    {
      temp_file_list_p = &qmgr_Query_table.temp_file_list[temp_file_p->membuf_type];

      rv = pthread_mutex_lock (&temp_file_list_p->mutex);

      /* add to the free list */
      if (temp_file_list_p->count < QMGR_TEMP_FILE_FREE_LIST_SIZE)
	{
	  temp_file_p->prev = NULL;
	  temp_file_p->next = temp_file_list_p->list;
	  temp_file_list_p->list = temp_file_p;
	  temp_file_list_p->count++;
	  temp_file_p = NULL;
	}

      pthread_mutex_unlock (&temp_file_list_p->mutex);
    }
  if (temp_file_p)
    {
      qmgr_release_tempfile_mem (temp_file_p);
    }
}

/*
 * qmgr_get_key_buffer_pages () - number of pages in the memory buffer of a TEMP_FILE_MEMBUF_KEY_BUFFER file
 *   return: number of pages
 */
int
qmgr_get_key_buffer_pages (void)
{
  static const int key_buffer_pages = prm_get_integer_value (PRM_ID_INDEX_SCAN_KEY_BUFFER_PAGES);

  return key_buffer_pages;
}

#if defined (SERVER_MODE)
/*
 * qmgr_get_query_exec_info () - get query_start_time and the deadline of tdes
 *   return: void
 *   tran_index(in):
 *   outer_info(out): the execution info of the statement running now, or of none
 */
static void
qmgr_get_query_exec_info (int tran_index, QMGR_OUTER_QUERY_EXEC_INFO * outer_info)
{
  LOG_TDES *tdes_p;

  tdes_p = LOG_FIND_TDES (tran_index);
  assert (tdes_p != NULL);
  if (tdes_p != NULL)
    {
      outer_info->start_time = tdes_p->query_start_time;
      outer_info->deadline = tdes_p->query_timeout;
    }
  else
    {
      outer_info->start_time = 0;
      outer_info->deadline = 0;
    }
}

/*
 * qmgr_set_query_exec_info_to_tdes () - calculate timeout and set to transaction
 *                                     descriptor
 *   return: void
 *   tran_index(in):
 *   query_timeout(in): milli seconds
 */
static void
qmgr_set_query_exec_info_to_tdes (int tran_index, int query_timeout, const XASL_ID * xasl_id)
{
  LOG_TDES *tdes_p;

  tdes_p = LOG_FIND_TDES (tran_index);
  assert (tdes_p != NULL);
  if (tdes_p != NULL)
    {
      /* We use log_Clock_msec instead of calling gettimeofday if the system supports atomic built-ins. */
      tdes_p->query_start_time = log_get_clock_msec ();

      if (query_timeout > 0)
	{
	  tdes_p->query_timeout = tdes_p->query_start_time + query_timeout;
	}
      else if (query_timeout == 0)
	{
	  tdes_p->query_timeout = 0;
	}
      else if (query_timeout != -1)
	{
	  /* already expired */
	  tdes_p->query_timeout = tdes_p->query_start_time;
	}
      else
	{
	  /*
	   * query_timeout == -1
	   * This means that the query is not the first of a bundle of queries.
	   * We will apply a timeout to the bundle, not each query.
	   * Actually CAS always sends -1 in this case.
	   */
	}
      if (tdes_p->tran_start_time == 0)
	{
	  /* set transaction start time, if this is the first query */
	  tdes_p->tran_start_time = tdes_p->query_start_time;
	}
      if (xasl_id != NULL)
	{
	  XASL_ID_COPY (&tdes_p->xasl_id, xasl_id);
	}
    }
}

/*
 * qmgr_reset_query_exec_info () - reset xasl_id of tdes and give back query_start_time and the deadline
 *   return: void
 *   tran_index(in):
 *   outer_info(in): the execution info saved when the query started
 */
static void
qmgr_reset_query_exec_info (int tran_index, const QMGR_OUTER_QUERY_EXEC_INFO * outer_info)
{
  LOG_TDES *tdes_p;

  tdes_p = LOG_FIND_TDES (tran_index);
  assert (tdes_p != NULL);
  if (tdes_p != NULL)
    {
      /* A query run by a DDL or by a stored procedure called in a query hands tranlist back to the outer statement */
      tdes_p->query_start_time = outer_info->start_time;
      XASL_ID_SET_NULL (&tdes_p->xasl_id);
      /* Hand the deadline to the commit path, which runs after this reset and lets it wait for the
       * 2PC decisions longer than its built-in bound when more than that is left. */
      tdes_p->last_query_deadline = tdes_p->query_timeout;
      tdes_p->query_timeout = outer_info->deadline;
    }
}
#endif

/*
 * qmgr_get_sql_id ()
 *   return: error_code
 *   sql_id_buf(out):
 *   buf_size(in):
 *   query(in):
 *   sql_len(in):
 *
 *   note : caller must free sql_id_buf
 *
 *   CUBRID SQL_ID is generated from md5 hash_value. The last 13 hexa-digit string of md5-hash(32 hexa-digit) string.
 *   Oracle's SQL_ID is also generated from md5 hash-value. But it uses the last 8 hexa-digit to generate 13-digit string.
 *   So the SQL_ID of a query is different in CUBRID and oracle, even though the length is same.
 */
int
qmgr_get_sql_id (THREAD_ENTRY * thread_p, char **sql_id_buf, char *query, size_t sql_len)
{
  char hashstring[32 + 1] = { '\0' };
  char *ret_buf;

  if (sql_id_buf == NULL)
    {
      assert_release (0);
      return ER_FAILED;
    }

  ret_buf = (char *) malloc (sizeof (char) * (QMGR_SQL_ID_LENGTH + 1));
  if (ret_buf == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (size_t) (QMGR_SQL_ID_LENGTH + 1));
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }

  int ec = crypt_md5_buffer_hex (query, sql_len, hashstring);
  if (ec != NO_ERROR)
    {
      free (ret_buf);
      return ec;
    }

  /* copy last 13 hexa-digit to ret_buf */
  strncpy (ret_buf, hashstring + 19, QMGR_SQL_ID_LENGTH);
  ret_buf[QMGR_SQL_ID_LENGTH] = '\0';

  *sql_id_buf = ret_buf;

  return NO_ERROR;
}

/* qmgr_get_rand_buf() : return the drand48_data reference
 * thread_p(in):
 */
struct drand48_data *
qmgr_get_rand_buf (THREAD_ENTRY * thread_p)
{
#if defined(SERVER_MODE)
  return &thread_p->rand_buf;
#else
  return &qmgr_rand_buf;
#endif
}

/*
 * qmgr_get_current_query_id () - return the current query id
 *   return: QUERY_ID
 *   thread_p(in):
 */
QUERY_ID
qmgr_get_current_query_id (THREAD_ENTRY * thread_p)
{
  QMGR_TRAN_ENTRY *tran_entry_p = NULL;
  QUERY_ID query_id = NULL_QUERY_ID;
  int tran_index;

  tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
  tran_entry_p = &qmgr_Query_table.tran_entries_p[tran_index];

  if (tran_entry_p->query_entry_list_p != NULL)
    {
      query_id = tran_entry_p->query_entry_list_p->query_id;
    }

  return query_id;
}

/*
 * qmgr_get_query_sql_user_text () - return sql_user_text of the given query_id
 *   return: query string
 *   thread_p(in):
 *   query_id(in):
 *   tran_index(in):
 */
char *
qmgr_get_query_sql_user_text (THREAD_ENTRY * thread_p, QUERY_ID query_id, int tran_index)
{
  QMGR_QUERY_ENTRY *query_ent_p = NULL;
  XASL_CACHE_ENTRY *xasl_ent_p = NULL;
  char *query_str = NULL;

  query_ent_p = qmgr_get_query_entry (thread_p, query_id, tran_index);
  if (query_ent_p != NULL)
    {
      xasl_ent_p = query_ent_p->xasl_ent;
      if (xasl_ent_p != NULL)
	{
	  query_str = xasl_ent_p->sql_info.sql_user_text;
	}
    }

  return query_str;
}

int
qmgr_dblink_find_conn_handle (THREAD_ENTRY * thread_p, char *conn_url, char *user_name, char *password,
			      bool set_participant)
{
  int tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
  int conn_handle = -1;

  QMGR_TRAN_ENTRY *tran_entry_p = &qmgr_Query_table.tran_entries_p[tran_index];
  DBLINK_CONN_ENTRY *dblink = tran_entry_p->dblink_entry;

  while (dblink)
    {
      if (!strcmp (dblink->conn_info.conn_url, conn_url) && !strcmp (dblink->conn_info.user_name, user_name)
	  && !strcmp (dblink->conn_info.password, password))
	{
	  /* 2pc participant is set only if DML query */
	  if (set_participant)
	    {
	      dblink->is_2pc_participant = set_participant;
	      tran_entry_p->is_dblink_autocommit = false;
	    }
	  conn_handle = dblink->conn_info.conn_handle;
	  break;
	}

      dblink = dblink->next;
    }

  return conn_handle;
}

int
qmgr_dblink_add_conn_handle (THREAD_ENTRY * thread_p, int conn_handle, char *conn_url, char *user_name, char *password,
			     bool set_participant)
{
  int tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
  QMGR_TRAN_ENTRY *tran_entry_p = &qmgr_Query_table.tran_entries_p[tran_index];
  if (tran_entry_p->is_dblink_autocommit == true)
    {
      if (set_participant)
	{
	  tran_entry_p->is_dblink_autocommit = false;
	}
    }

  DBLINK_CONN_ENTRY *dblink_conn_entry;

  dblink_conn_entry = (DBLINK_CONN_ENTRY *) malloc (sizeof (DBLINK_CONN_ENTRY));
  if (dblink_conn_entry == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (DBLINK_CONN_ENTRY));
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }

  dblink_conn_entry->conn_info.conn_handle = conn_handle;
  dblink_conn_entry->conn_info.xa_unsupported = false;
  dblink_conn_entry->conn_info.prepare_unanswered = false;
  /* filled by the first phase insert or by a scan of _db_global_tran: until then NULL, so a use before that is
   * caught by the OID_ISNULL guard of find_row () */
  OID_SET_NULL (&dblink_conn_entry->conn_info.global_tran_oid);
  dblink_conn_entry->is_2pc_participant = set_participant;
  dblink_conn_entry->has_uncommitted_dml = false;
  dblink_conn_entry->stmt_sp = NULL;
  dblink_conn_entry->stmt_sp_count = 0;
  dblink_conn_entry->stmt_sp_capacity = 0;
  LSA_SET_NULL (&dblink_conn_entry->unmirrored_lsa);
  dblink_conn_entry->unmirrored_cause[0] = '\0';
  dblink_conn_entry->is_partial_abort_kept = false;

  snprintf (dblink_conn_entry->conn_info.conn_url, sizeof (dblink_conn_entry->conn_info.conn_url), "%s", conn_url);
  snprintf (dblink_conn_entry->conn_info.user_name, sizeof (dblink_conn_entry->conn_info.user_name), "%s", user_name);
  snprintf (dblink_conn_entry->conn_info.password, sizeof (dblink_conn_entry->conn_info.password), "%s", password);

  dblink_conn_entry->next = tran_entry_p->dblink_entry;

  tran_entry_p->dblink_entry = dblink_conn_entry;

  return NO_ERROR;
}

DBLINK_CONN_ENTRY *
qmgr_dblink_get_conn_entry (THREAD_ENTRY * thread_p, bool * is_autocommit)
{
  int tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
  QMGR_TRAN_ENTRY *tran_entry_p = &qmgr_Query_table.tran_entries_p[tran_index];

  *is_autocommit = tran_entry_p->is_dblink_autocommit;

  return tran_entry_p->dblink_entry;
}

int
qmgr_dblink_clear_conn_entry (THREAD_ENTRY * thread_p, bool is_commit)
{
  int tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
  QMGR_TRAN_ENTRY *tran_entry_p = &qmgr_Query_table.tran_entries_p[tran_index];
  DBLINK_CONN_ENTRY *dblink = tran_entry_p->dblink_entry;
  int rc = NO_ERROR;

  tran_entry_p->is_dblink_autocommit = true;

  if (dblink != NULL)
    {
      /* End and disconnect remaining entries (typically non-participant SELECT-only
       * connections left after dblink_2pc_send_prepare removed participant entries). */
      tran_entry_p->dblink_entry = NULL;
      rc = dblink_end_tran (dblink, !is_commit);
    }
  tran_entry_p->is_dblink_unresponsive = false;

  return rc;
}

/*
 * qmgr_dblink_remove_conn_entry () - unlink and free the dblink entry whose conn_handle matches
 *   return: NO_ERROR if removed, ER_FAILED if not found
 *   thread_p(in):
 *   conn_handle(in): connection handle of the entry to remove
 *
 * Note: Used by 2PC send-prepare: once a participant has been XA-prepared, the decision is owned by
 *       the 2PC daemon (which holds the same conn_handle via the participant block copy), so the
 *       entry must be dropped from the per-transaction list. The CCI connection is NOT touched here.
 *       Also used by the remote DML sink abort path when its fallback tears the connection down.
 *
 *       Removing an entry can leave the transaction without any 2PC participant, so
 *       is_dblink_autocommit is recomputed here. Left false with no participant left, nothing would
 *       end the remaining (SELECT-only) connections: qmgr_check_dblink_trans() skips them while the
 *       flag says the 2PC path owns them, and that path does not run without a participant.
 */
int
qmgr_dblink_remove_conn_entry (THREAD_ENTRY * thread_p, int conn_handle)
{
  int tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
  QMGR_TRAN_ENTRY *tran_entry_p = &qmgr_Query_table.tran_entries_p[tran_index];
  DBLINK_CONN_ENTRY *dblink = tran_entry_p->dblink_entry;
  DBLINK_CONN_ENTRY *prev = NULL;

  while (dblink)
    {
      if (dblink->conn_info.conn_handle == conn_handle)
	{
	  if (prev == NULL)
	    {
	      tran_entry_p->dblink_entry = dblink->next;
	    }
	  else
	    {
	      prev->next = dblink->next;
	    }
	  dblink_free_conn_entry (dblink);

	  tran_entry_p->is_dblink_autocommit = true;
	  for (dblink = tran_entry_p->dblink_entry; dblink != NULL; dblink = dblink->next)
	    {
	      if (dblink->is_2pc_participant)
		{
		  tran_entry_p->is_dblink_autocommit = false;
		  break;
		}
	    }

	  return NO_ERROR;
	}
      prev = dblink;
      dblink = dblink->next;
    }

  return ER_FAILED;
}

/*
 * qmgr_dblink_set_conn_dml () - record whether a connection carries uncommitted remote DML of this
 *                               transaction
 *   return: void
 *   thread_p(in):
 *   conn_handle(in): connection the DML ran on
 *   has_dml(in): true once a remote DML statement of this transaction has changed rows on it. The
 *                mark is not lowered again: an undo that leaves the connection clean tears it down
 *                and drops its entry (dblink_dml_stmt_abort), so there is nothing left to clear.
 *                A partial abort keeps the connection, so dblink_rollback_to_stmt_savepoint ()
 *                puts the mark back to its value at the remote savepoint
 *
 * Note: While the flag is set, rolling that connection's remote transaction back would discard work the
 *       transaction still expects to commit.
 */
void
qmgr_dblink_set_conn_dml (THREAD_ENTRY * thread_p, int conn_handle, bool has_dml)
{
  int tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
  QMGR_TRAN_ENTRY *tran_entry_p = &qmgr_Query_table.tran_entries_p[tran_index];
  DBLINK_CONN_ENTRY *dblink = tran_entry_p->dblink_entry;

  while (dblink)
    {
      if (dblink->conn_info.conn_handle == conn_handle)
	{
	  dblink->has_uncommitted_dml = has_dml;
	  return;
	}
      dblink = dblink->next;
    }
}

/*
 * qmgr_dblink_conn_has_dml () - whether the connection already carries uncommitted remote DML
 *   return: true if it does
 *   thread_p(in):
 *   conn_handle(in): connection to ask about
 */
bool
qmgr_dblink_conn_has_dml (THREAD_ENTRY * thread_p, int conn_handle)
{
  int tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
  QMGR_TRAN_ENTRY *tran_entry_p = &qmgr_Query_table.tran_entries_p[tran_index];
  DBLINK_CONN_ENTRY *dblink = tran_entry_p->dblink_entry;

  while (dblink)
    {
      if (dblink->conn_info.conn_handle == conn_handle)
	{
	  return dblink->has_uncommitted_dml;
	}
      dblink = dblink->next;
    }

  return false;
}

/*
 * qmgr_dblink_find_rewind_conn () - find a shared connection of the cursor rewind list and take a
 *   reference on it
 *   return: the connection handle, or -1 if the list has none to the same place
 *   thread_p(in):
 *   conn_url(in): the connection URL of the server, without the gateway flag
 *   user_name(in):
 *   password(in):
 */
int
qmgr_dblink_find_rewind_conn (THREAD_ENTRY * thread_p, const char *conn_url, const char *user_name,
			      const char *password)
{
  int tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
  QMGR_TRAN_ENTRY *tran_entry_p = &qmgr_Query_table.tran_entries_p[tran_index];
  DBLINK_REWIND_CONN *rewind = tran_entry_p->dblink_rewind_entry;

  while (rewind)
    {
      if (!strcmp (rewind->conn_info.conn_url, conn_url) && !strcmp (rewind->conn_info.user_name, user_name)
	  && !strcmp (rewind->conn_info.password, password))
	{
	  rewind->ref_count++;
	  return rewind->conn_info.conn_handle;
	}
      rewind = rewind->next;
    }

  return -1;
}

/*
 * qmgr_dblink_add_rewind_conn () - add a connection to the cursor rewind list with one reference
 *   return: NO_ERROR or ER_OUT_OF_VIRTUAL_MEMORY
 *   thread_p(in):
 *   conn_handle(in): the connection just opened
 *   conn_url(in): the connection URL of the server, without the gateway flag
 *   user_name(in):
 *   password(in):
 */
int
qmgr_dblink_add_rewind_conn (THREAD_ENTRY * thread_p, int conn_handle, const char *conn_url, const char *user_name,
			     const char *password)
{
  int tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
  QMGR_TRAN_ENTRY *tran_entry_p = &qmgr_Query_table.tran_entries_p[tran_index];
  DBLINK_REWIND_CONN *rewind;

  rewind = (DBLINK_REWIND_CONN *) malloc (sizeof (DBLINK_REWIND_CONN));
  if (rewind == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (DBLINK_REWIND_CONN));
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }

  rewind->conn_info.conn_handle = conn_handle;
  rewind->conn_info.xa_unsupported = false;
  OID_SET_NULL (&rewind->conn_info.global_tran_oid);
  snprintf (rewind->conn_info.conn_url, sizeof (rewind->conn_info.conn_url), "%s", conn_url);
  snprintf (rewind->conn_info.user_name, sizeof (rewind->conn_info.user_name), "%s", user_name);
  snprintf (rewind->conn_info.password, sizeof (rewind->conn_info.password), "%s", password);
  rewind->ref_count = 1;

  rewind->next = tran_entry_p->dblink_rewind_entry;
  tran_entry_p->dblink_rewind_entry = rewind;

  return NO_ERROR;
}

/*
 * qmgr_dblink_release_rewind_conn () - drop one reference on a connection of the cursor rewind list
 *   return: true if that was the last one. The entry is removed then and the caller disconnects.
 *   thread_p(in):
 *   conn_handle(in):
 */
bool
qmgr_dblink_release_rewind_conn (THREAD_ENTRY * thread_p, int conn_handle)
{
  int tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
  QMGR_TRAN_ENTRY *tran_entry_p = &qmgr_Query_table.tran_entries_p[tran_index];
  DBLINK_REWIND_CONN **link = &tran_entry_p->dblink_rewind_entry;
  DBLINK_REWIND_CONN *rewind;

  while (*link)
    {
      rewind = *link;
      if (rewind->conn_info.conn_handle == conn_handle)
	{
	  assert (rewind->ref_count > 0);
	  if (--rewind->ref_count > 0)
	    {
	      return false;
	    }
	  *link = rewind->next;
	  free (rewind);
	  return true;
	}
      link = &rewind->next;
    }

  /* not in the list: it was ended with its transaction */
  assert (false);
  return false;
}

/*
 * qmgr_dblink_set_sink_aborted () - mark that a remote DML sink statement lost the transaction's
 *                                   remote work
 *   return: void
 *   thread_p(in):
 *
 * Note: Set from the sink statement abort path when the failing statement could not be undone on its
 *       own and its whole remote transaction had to be rolled back, taking the work of the earlier
 *       statements with it. The flag records that the transaction's remote work is already gone;
 *       qmgr_check_dblink_trans() then refuses the commit instead of reporting a success that
 *       confirms the loss.
 */
void
qmgr_dblink_set_sink_aborted (THREAD_ENTRY * thread_p)
{
  int tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
  QMGR_TRAN_ENTRY *tran_entry_p = &qmgr_Query_table.tran_entries_p[tran_index];

  tran_entry_p->is_dblink_sink_aborted = true;
}

/*
 * qmgr_dblink_is_sink_aborted () - has a remote DML sink statement lost the transaction's remote work?
 *   return: true when qmgr_dblink_set_sink_aborted () marked the current transaction
 *   thread_p(in):
 *
 * Note: Only reads the mark. A 2PC prepare asks before it votes: a transaction whose commit
 *       qmgr_check_dblink_trans () would refuse must not promise to commit.
 */
bool
qmgr_dblink_is_sink_aborted (THREAD_ENTRY * thread_p)
{
  int tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);

  return qmgr_Query_table.tran_entries_p[tran_index].is_dblink_sink_aborted;
}

/*
 * qmgr_dblink_partial_abort () - undo the remote DML run after a savepoint
 *   return: void
 *   thread_p(in):
 *   savept_lsa(in): LSA of the savepoint the transaction went back to
 *
 * Note: log_abort_partial () undoes local work only. Remote DML run at or after the savepoint is
 *       undone here, with the remote savepoints dblink_take_stmt_savepoint () took.
 *       Where that is not possible, the remote DML would be committed with the transaction. The
 *       connection is then marked, and qmgr_check_dblink_trans () refuses that commit.
 */
void
qmgr_dblink_partial_abort (THREAD_ENTRY * thread_p, const LOG_LSA * savept_lsa)
{
  int tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
  DBLINK_CONN_ENTRY *dblink;

  for (dblink = qmgr_Query_table.tran_entries_p[tran_index].dblink_entry; dblink != NULL; dblink = dblink->next)
    {
      dblink_rollback_to_stmt_savepoint (dblink, savept_lsa);
    }
}

/*
 * qmgr_dblink_is_partial_abort_kept () - has a partial abort left remote DML it could not undo?
 *   return: true when a connection of the current transaction is marked (is_partial_abort_kept)
 *   thread_p(in):
 *
 * Note: Only reads the marks. The commit and a 2PC prepare ask before they go on.
 */
bool
qmgr_dblink_is_partial_abort_kept (THREAD_ENTRY * thread_p)
{
  int tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
  DBLINK_CONN_ENTRY *dblink;

  for (dblink = qmgr_Query_table.tran_entries_p[tran_index].dblink_entry; dblink != NULL; dblink = dblink->next)
    {
      if (dblink->is_partial_abort_kept)
	{
	  return true;
	}
    }

  return false;
}

/*
 * qmgr_dblink_set_request_conn () - record the DBLink connection a request of the current transaction is about
 *				      to wait on, or that the wait is over
 *   return: void
 *   thread_p(in):
 *   conn_handle(in): the connection, -1 when the request has returned
 *
 * Note: A request to the remote waits for its answer without looking at the interrupt of the transaction, and
 *       the remote can keep it waiting for long (a row lock held by an in doubt transaction there, a participant
 *       that does not answer an XA prepare). qmgr_dblink_cancel_request () reads it to cancel that request.
 *       A kill that came while no request was waiting limits the requests after it here, the rollback among them.
 *       A connection given up takes the DML the transaction ran on it along, as the remote rolls back. The commit is
 *       then refused, for the driver may open the connection again for the next statement without an error
 *       (disconnectOnQueryTimeout).
 */
void
qmgr_dblink_set_request_conn (THREAD_ENTRY * thread_p, int conn_handle)
{
  int tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
  QMGR_TRAN_ENTRY *tran_entry_p;

  if (tran_index < 0 || tran_index >= qmgr_Query_table.num_trans)
    {
      return;
    }

  tran_entry_p = &qmgr_Query_table.tran_entries_p[tran_index];
  pthread_mutex_lock (&tran_entry_p->mutex);
  if (conn_handle < 0 && tran_entry_p->is_dblink_request_cancelled
      && !dblink_end_cancelled_request (tran_entry_p->dblink_request_conn))
    {
      /* no answer came by the deadline of the cancel, and the driver closed the connection */
      tran_entry_p->is_dblink_unresponsive = true;
      if (qmgr_dblink_conn_has_dml (thread_p, tran_entry_p->dblink_request_conn))
	{
	  tran_entry_p->is_dblink_sink_aborted = true;
	}
    }
  tran_entry_p->is_dblink_request_cancelled = false;
  tran_entry_p->dblink_request_conn = conn_handle;
  if (conn_handle >= 0 && tran_entry_p->is_dblink_killed)
    {
      tran_entry_p->is_dblink_request_cancelled = true;
      dblink_limit_request (conn_handle, DBLINK_KILL_WAIT_MSEC);
    }
  pthread_mutex_unlock (&tran_entry_p->mutex);
}

/*
 * qmgr_dblink_is_remote_unresponsive () - whether the current transaction gave up a DBLink connection that did not
 *					    answer after a cancel
 */
bool
qmgr_dblink_is_remote_unresponsive (THREAD_ENTRY * thread_p)
{
  int tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);

  return (tran_index >= 0 && tran_index < qmgr_Query_table.num_trans
	  && qmgr_Query_table.tran_entries_p[tran_index].is_dblink_unresponsive);
}

/*
 * qmgr_dblink_cancel_request () - cancel the DBLink request the transaction waits on, if any; after a kill, limit
 *				    the requests it sends later too
 *   return: void
 *   tran_index(in): the transaction that is interrupted or killed
 *   is_kill(in): the transaction is killed: its request waits less for the answer to the cancel
 *
 * Note: Called by the thread that interrupts or kills the transaction, not by the one that waits. The cancel
 *       asks the remote broker to stop the statement its CAS runs for the connection, and the request then
 *       returns with the remote's error. When the CAS itself does not get an answer from its server, the request
 *       gives up its connection after a while (dblink_cancel_request ()).
 */
void
qmgr_dblink_cancel_request (int tran_index, bool is_kill)
{
  QMGR_TRAN_ENTRY *tran_entry_p;

  if (qmgr_Query_table.tran_entries_p == NULL || tran_index < 0 || tran_index >= qmgr_Query_table.num_trans)
    {
      return;
    }

  tran_entry_p = &qmgr_Query_table.tran_entries_p[tran_index];
  pthread_mutex_lock (&tran_entry_p->mutex);
  if (is_kill)
    {
      tran_entry_p->is_dblink_killed = true;
    }
  if (tran_entry_p->dblink_request_conn >= 0)
    {
      tran_entry_p->is_dblink_request_cancelled = true;
      dblink_cancel_request (tran_entry_p->dblink_request_conn,
			     is_kill ? DBLINK_KILL_WAIT_MSEC : DBLINK_INTERRUPT_WAIT_MSEC);
    }
  pthread_mutex_unlock (&tran_entry_p->mutex);
}
