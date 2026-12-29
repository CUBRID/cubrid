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
 * cas_handle.c -
 */

#ident "$Id$"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>
#include <new>

#if defined(WINDOWS)
#include <winsock2.h>
#include <windows.h>
#else /* WINDOWS */
#include <unistd.h>
#endif /* WINDOWS */

#include "cas_log.h"
#include "cas_common_vars.h"
#include "dbtype.h"
#include "cas_common_execute.h"
#include "network_interface_cl.h"
#include "db_stmt_cache.hpp"
// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

#define SRV_HANDLE_ALLOC_SIZE		256

static void srv_handle_content_free (T_SRV_HANDLE * srv_handle);
static void srv_handle_release_internal_lob_uploads (int h_id, T_SRV_HANDLE * srv_handle);
static void srv_handle_rm_tmp_file (int h_id, T_SRV_HANDLE * srv_handle);
extern bool tran_is_in_libcas (void);

static CAS_TLS T_SRV_HANDLE **srv_handle_table = NULL;
static CAS_TLS int max_srv_handle = 0;
static CAS_TLS int max_handle_id = 0;
static CAS_TLS int current_handle_count = 0;
static CAS_TLS int current_handle_id = -1;	/* it is used for javasp */
static CAS_TLS int last_srv_handle_id = 0;	/* the id given last; the search for a free slot starts after it */
static CAS_TLS bool is_cgw_mode = false;
static CAS_TLS cgw_free_stmt_func_t cgw_free_stmt_func = NULL;

/*
 * The statement cache: compilations of statements the client closed or its stored routines freed, for a later PREPARE
 * of the same text on this connection (stmt_cache::store). cas_execute.c decides what is kept, under which variant.
 */
static CAS_TLS STMT_CACHE_STORE *stmt_cache_store = NULL;

int
hm_new_srv_handle (T_SRV_HANDLE ** new_handle, unsigned int seq_num)
{
  int i, n;
  int new_max_srv_handle;
  int new_handle_id = 0;
  T_SRV_HANDLE **new_srv_handle_table = NULL;
  T_SRV_HANDLE *srv_handle;

  if (cas_shard_flag == OFF && current_handle_count >= CAS_SHM_CFG (max_prepared_stmt_count))
    {
      return ERROR_INFO_SET (CAS_ER_MAX_PREPARED_STMT_COUNT_EXCEEDED, CAS_ERROR_INDICATOR);
    }


  /* next-fit: an id just freed is not given again at once. A client may still hold it (with STATEMENT_POOLING=OFF,
   * a rollback frees every handle), and would then run the statement another prepare got under the same id */
  for (n = 0; n < max_srv_handle; n++)
    {
      i = (last_srv_handle_id + n) % max_srv_handle;
      if (srv_handle_table[i] == NULL)
	{
	  *new_handle = srv_handle_table[i];
	  new_handle_id = i + 1;
	  break;
	}
    }

  if (new_handle_id == 0)
    {
      new_max_srv_handle = max_srv_handle + SRV_HANDLE_ALLOC_SIZE;
      new_srv_handle_table = (T_SRV_HANDLE **) REALLOC (srv_handle_table, sizeof (T_SRV_HANDLE *) * new_max_srv_handle);
      if (new_srv_handle_table == NULL)
	{
	  return ERROR_INFO_SET (CAS_ER_NO_MORE_MEMORY, CAS_ERROR_INDICATOR);
	}

      new_handle_id = max_srv_handle + 1;
      memset (new_srv_handle_table + max_srv_handle, 0, sizeof (T_SRV_HANDLE *) * SRV_HANDLE_ALLOC_SIZE);
      max_srv_handle = new_max_srv_handle;
      srv_handle_table = new_srv_handle_table;
    }

  srv_handle = (T_SRV_HANDLE *) MALLOC (sizeof (T_SRV_HANDLE));
  if (srv_handle == NULL)
    {
      return ERROR_INFO_SET (CAS_ER_NO_MORE_MEMORY, CAS_ERROR_INDICATOR);
    }
  memset (srv_handle, 0, sizeof (T_SRV_HANDLE));
  srv_handle->id = new_handle_id;
  srv_handle->query_seq_num = seq_num;
  srv_handle->use_plan_cache = false;
  srv_handle->use_query_cache = false;
  srv_handle->is_holdable = false;
  srv_handle->is_from_current_transaction = true;
  srv_handle->is_pooled = as_info->cur_statement_pooling;
  srv_handle->replace_rule_idx = -1;
  srv_handle->num_orig_markers = 0;
  srv_handle->replace_fallback = 0;
  srv_handle->qr_demote_pending = 0;

  if (is_cgw_mode)
    {
      srv_handle->cgw_hstmt = NULL;
      srv_handle->cgw_bind_list = NULL;
      srv_handle->cgw_col_binding = NULL;
      srv_handle->cgw_col_binding_buff = NULL;
      srv_handle->total_tuple_count = 0;
      srv_handle->stmt_type = CUBRID_STMT_NONE;
      srv_handle->is_cursor_open = false;
    }

  *new_handle = srv_handle;
  srv_handle_table[new_handle_id - 1] = srv_handle;
  if (new_handle_id > max_handle_id)
    {
      max_handle_id = new_handle_id;
    }
  last_srv_handle_id = new_handle_id;

  current_handle_count++;

  return new_handle_id;
}

T_SRV_HANDLE *
hm_find_srv_handle (int h_id)
{
  if (h_id <= 0 || h_id > max_srv_handle)
    {
      return NULL;
    }

  return (srv_handle_table[h_id - 1]);
}

void
hm_srv_handle_free (int h_id)
{
  T_SRV_HANDLE *srv_handle;

  if (h_id <= 0 || h_id > max_srv_handle)
    {
      return;
    }

  srv_handle = srv_handle_table[h_id - 1];
  if (srv_handle == NULL)
    {
      return;
    }

  srv_handle_release_internal_lob_uploads (h_id, srv_handle);
  srv_handle_content_free (srv_handle);
  srv_handle_rm_tmp_file (h_id, srv_handle);

  FREE_MEM (srv_handle->classes);
  FREE_MEM (srv_handle->classes_chn);

  if (is_cgw_mode && cgw_free_stmt_func != NULL)
    {
      cgw_free_stmt_func (srv_handle);
    }

  FREE_MEM (srv_handle);
  srv_handle_table[h_id - 1] = NULL;
  current_handle_count--;
}

void
hm_srv_handle_free_all (bool free_holdable)
{
  T_SRV_HANDLE *srv_handle;
  int i;
  int new_max_handle_id = 0;

  for (i = 0; i < max_handle_id; i++)
    {
      srv_handle = srv_handle_table[i];
      if (srv_handle == NULL)
	{
	  continue;
	}

      if (srv_handle->is_holdable && !free_holdable)
	{
	  /* max_handle_id is an id, one more than the index */
	  new_max_handle_id = i + 1;
	  continue;
	}

      /* no release here: the driver may re-prepare and run the statement again with the same uploads */
      FREE_MEM (srv_handle->internal_lob_upload_tokens);
      srv_handle_content_free (srv_handle);
      srv_handle_rm_tmp_file (i + 1, srv_handle);

      if (is_cgw_mode && cgw_free_stmt_func != NULL)
	{
	  cgw_free_stmt_func (srv_handle);
	}

      FREE_MEM (srv_handle);
      srv_handle_table[i] = NULL;
      current_handle_count--;
    }

  max_handle_id = new_max_handle_id;
  if (free_holdable)
    {
      hm_stmt_cache_clear ();
      current_handle_count = 0;
      as_info->num_holdable_results = 0;
    }
}

#if defined (SERVER_MODE)
/*
 * hm_srv_handle_table_final () - a session ends: its handles and the table that held them are freed
 *
 * NOTE: a CAS kept its table for its next client.
 */
void
hm_srv_handle_table_final (void)
{
  if (srv_handle_table != NULL)
    {
      hm_srv_handle_free_all (true);
      FREE_MEM (srv_handle_table);
    }
  /* the thread that owns the store ends with the session */
  delete stmt_cache_store;
  stmt_cache_store = NULL;
  max_srv_handle = 0;
  max_handle_id = 0;
  current_handle_count = 0;
  current_handle_id = -1;
  last_srv_handle_id = 0;
}
#endif

void
hm_srv_handle_unset_prepare_flag_all (void)
{
  T_SRV_HANDLE *srv_handle;
  int i;

  for (i = 0; i < max_handle_id; i++)
    {
      srv_handle = srv_handle_table[i];
      if (srv_handle == NULL)
	{
	  continue;
	}

      srv_handle->is_prepared = FALSE;
    }

  hm_srv_handle_qresult_end_all (true);
}

/*
 * hm_srv_handle_end_transaction_all () - mark every handle as no longer belonging to the running
 *                                        transaction.
 *
 * Note: a handle records is_from_current_transaction when its statement is executed.  Once the
 *       transaction ends, a result that outlives it (a holdable one, or the out values a CALL keeps in
 *       prepare_call_info) belongs to the previous transaction, and an auto-commit deferred by that
 *       statement must not be applied to whatever transaction is open now.  Call this after the
 *       per-handle cleanup, which still needs the flag to tell the two apart.
 *
 *       Every handle has an id up to max_handle_id, so the walk stops there: the table has at least
 *       SRV_HANDLE_ALLOC_SIZE entries and a connection usually holds a few.
 */
void
hm_srv_handle_end_transaction_all (void)
{
  T_SRV_HANDLE *srv_handle;
  int i;

#if !defined (NDEBUG)
  for (i = max_handle_id; i < max_srv_handle; i++)
    {
      assert (srv_handle_table[i] == NULL);
    }
#endif

  for (i = 0; i < max_handle_id; i++)
    {
      srv_handle = srv_handle_table[i];
      if (srv_handle != NULL)
	{
	  srv_handle->is_from_current_transaction = false;
	}
    }
}

void
hm_srv_handle_qresult_end_all (bool end_holdable)
{
  T_SRV_HANDLE *srv_handle;
  int i;

  for (i = 0; i < max_handle_id; i++)
    {
      srv_handle = srv_handle_table[i];
      if (srv_handle == NULL)
	{
	  continue;
	}

      if (srv_handle->is_holdable && !end_holdable)
	{
	  /* do not close holdable results */
	  srv_handle->is_from_current_transaction = false;
	  continue;
	}

      if (srv_handle->is_holdable && !srv_handle->is_from_current_transaction)
	{
	  /* end only holdable handles from the current transaction */
	  continue;
	}

      if (srv_handle->schema_type < 0 || srv_handle->schema_type == CCI_SCH_CLASS
	  || srv_handle->schema_type == CCI_SCH_VCLASS || srv_handle->schema_type == CCI_SCH_ATTRIBUTE
	  || srv_handle->schema_type == CCI_SCH_CLASS_ATTRIBUTE || srv_handle->schema_type == CCI_SCH_QUERY_SPEC
	  || srv_handle->schema_type == CCI_SCH_DIRECT_SUPER_CLASS || srv_handle->schema_type == CCI_SCH_PRIMARY_KEY
	  || srv_handle->schema_type == CCI_SCH_ATTR_WITH_SYNONYM || srv_handle->schema_type == CCI_SCH_SCHEMAS
	  || srv_handle->schema_type == CCI_SCH_CURRENT_SCHEMA || srv_handle->schema_type == CCI_SCH_PROCEDURES
	  || srv_handle->schema_type == CCI_SCH_PROCEDURE_COLUMNS || srv_handle->schema_type == CCI_SCH_FUNCTIONS
	  || srv_handle->schema_type == CCI_SCH_FUNCTION_COLUMNS)
	{
	  hm_qresult_end (srv_handle, FALSE);
	}
    }
}

/* Is the token bound by an open statement other than h_id? */
static bool
srv_handle_internal_lob_upload_shared (int h_id, INT64 token)
{
  int j, k;

  for (j = 0; j < max_handle_id; j++)
    {
      T_SRV_HANDLE *other = srv_handle_table[j];

      if (other == NULL || j + 1 == h_id)
	{
	  continue;
	}
      for (k = 0; k < other->internal_lob_upload_token_count; k++)
	{
	  if (other->internal_lob_upload_tokens[k] == token)
	    {
	      return true;
	    }
	}
    }
  return false;
}

/* The statement now binds these uploads: one it bound before and no longer does is released (unless another open
 * statement binds it); one it still binds stays for a re-execution. */
int
hm_srv_handle_set_internal_lob_uploads (T_SRV_HANDLE * srv_handle, const INT64 * tokens, int count)
{
  INT64 *kept = NULL;
  int i, j;

  if (count > 0)
    {
      kept = (INT64 *) MALLOC (sizeof (INT64) * count);
      if (kept == NULL)
	{
	  return ERROR_INFO_SET (CAS_ER_NO_MORE_MEMORY, CAS_ERROR_INDICATOR);
	}
      memcpy (kept, tokens, sizeof (INT64) * count);
    }

  for (i = 0; i < srv_handle->internal_lob_upload_token_count; i++)
    {
      INT64 token = srv_handle->internal_lob_upload_tokens[i];

      for (j = 0; j < count && kept[j] != token; j++)
	{
	  ;
	}
      if (j == count && !srv_handle_internal_lob_upload_shared (srv_handle->id, token))
	{
	  (void) internal_lob_upload_release_from_server (token);
	}
    }
  FREE_MEM (srv_handle->internal_lob_upload_tokens);
  srv_handle->internal_lob_upload_tokens = kept;
  srv_handle->internal_lob_upload_token_count = count;
  return 0;
}

/* A transaction end frees these handles for good (statement pooling off): release their uploads as closing each
 * would. Freed one by one, the last holder releases a shared token; one a surviving handle binds stays. */
void
hm_srv_handle_release_uploads_for_free_all (bool free_holdable)
{
  int i;

  for (i = 0; i < max_handle_id; i++)
    {
      T_SRV_HANDLE *srv_handle = srv_handle_table[i];

      if (srv_handle != NULL && (!srv_handle->is_holdable || free_holdable))
	{
	  srv_handle_release_internal_lob_uploads (i + 1, srv_handle);
	}
    }
}

/* The statement binds these uploads ahead of its execute: they count as its own, so closing another statement that
 * binds them keeps them; its next execute or its close settles them like any other. */
int
hm_srv_handle_hold_internal_lob_uploads (T_SRV_HANDLE * srv_handle, const INT64 * tokens, int count)
{
  INT64 *held;
  int i, j, n = srv_handle->internal_lob_upload_token_count;

  held = (INT64 *) REALLOC (srv_handle->internal_lob_upload_tokens, sizeof (INT64) * (n + count));
  if (held == NULL)
    {
      return ERROR_INFO_SET (CAS_ER_NO_MORE_MEMORY, CAS_ERROR_INDICATOR);
    }
  for (i = 0; i < count; i++)
    {
      for (j = 0; j < n && held[j] != tokens[i]; j++)
	{
	  ;
	}
      if (j == n && tokens[i] > 0)
	{
	  held[n++] = tokens[i];
	}
    }
  srv_handle->internal_lob_upload_tokens = held;
  srv_handle->internal_lob_upload_token_count = n;
  return 0;
}

/* The driver discarded this upload: release it unless an open statement still binds it. */
void
hm_internal_lob_upload_release (INT64 token)
{
  if (token > 0 && !srv_handle_internal_lob_upload_shared (0, token))
    {
      (void) internal_lob_upload_release_from_server (token);
    }
}

/* A token can be bound by more than one open statement (one Clob object bound twice): the last one releases it. */
static void
srv_handle_release_internal_lob_uploads (int h_id, T_SRV_HANDLE * srv_handle)
{
  int i;

  for (i = 0; i < srv_handle->internal_lob_upload_token_count; i++)
    {
      INT64 token = srv_handle->internal_lob_upload_tokens[i];
      bool shared = srv_handle_internal_lob_upload_shared (h_id, token);

      if (!shared)
	{
	  (void) internal_lob_upload_release_from_server (token);
	}
    }
  FREE_MEM (srv_handle->internal_lob_upload_tokens);
  srv_handle->internal_lob_upload_token_count = 0;
}

#if defined(ENABLE_UNUSED_FUNCTION)
void
hm_srv_handle_set_pooled ()
{
  T_SRV_HANDLE *srv_handle;
  int i;

  for (i = 0; i < max_handle_id; i++)
    {
      srv_handle = srv_handle_table[i];
      if (srv_handle == NULL)
	{
	  continue;
	}

      srv_handle->is_pooled = 1;
    }
}
#endif /* ENABLE_UNUSED_FUNCTION */

void
hm_qresult_clear (T_QUERY_RESULT * q_result)
{
  memset (q_result, 0, sizeof (T_QUERY_RESULT));
}

void
hm_qresult_end (T_SRV_HANDLE * srv_handle, char free_flag)
{
  T_QUERY_RESULT *q_result;
  int i;

  q_result = srv_handle->q_result;
  if (q_result)
    {
      for (i = 0; i < srv_handle->num_q_result; i++)
	{
	  if (q_result[i].copied != TRUE && q_result[i].result)
	    {
	      hm_free_result (q_result[i].result);

	      if (q_result[i].is_holdable == true)
		{
		  q_result[i].is_holdable = false;
		  as_info->num_holdable_results--;
		}
	    }
	  q_result[i].result = NULL;

	  if (q_result[i].column_info)
	    {
	      db_query_format_free ((DB_QUERY_TYPE *) q_result[i].column_info);
	    }

	  q_result[i].column_info = NULL;
	  if (free_flag == TRUE)
	    {
	      hm_col_update_info_free (&(q_result[i]));
	      FREE_MEM (q_result[i].null_type_column);
	      FREE_MEM (q_result[i].untyped_column);
	    }
	}

      if (free_flag == TRUE)
	{
	  FREE_MEM (q_result);
	}
    }

  if (free_flag == TRUE)
    {
      srv_handle->q_result = NULL;
      srv_handle->num_q_result = 0;
      srv_handle->cur_result_index = 0;
    }

  srv_handle->cur_result = NULL;
  srv_handle->has_result_set = false;
}


/* NULL when the store cannot be allocated: the call goes on as with the cache off, and the next one tries again */
static STMT_CACHE_STORE *
stmt_cache_get (void)
{
  if (stmt_cache_store == NULL && CAS_SHM_CFG (max_cached_stmt_count) > 0)
    {
      /* *INDENT-OFF* */
      try
	{
	  stmt_cache_store = new stmt_cache::store (CAS_SHM_CFG (max_cached_stmt_count));
	}
      catch (const std::bad_alloc &)
	{
	}
      /* *INDENT-ON* */
    }
  return stmt_cache_store;
}

/* the caller owns the session from here on; *error, one to report (stmt_cache::store::take ()). Called only while the
 * cache is on, as hm_stmt_cache_keep (). */
void *
hm_stmt_cache_take (const char *sql, int variant, int *error)
{
  STMT_CACHE_STORE *store = stmt_cache_get ();

  if (store == NULL)
    {
      *error = NO_ERROR;
      return NULL;
    }
  return store->take (sql, variant, error);
}

/* the cache owns the session from here on; called only while it is on (ux_stmt_cache_keep (),
 * ux_routine_stmt_cache_keep ()) */
void
hm_stmt_cache_keep (const char *sql, int variant, void *session)
{
  /* a session with a record was recorded by the store, which is never freed */
  assert (stmt_cache_store != NULL);
  stmt_cache_store->keep (sql, variant, (DB_SESSION *) session);
}

void
hm_stmt_cache_clear (void)
{
  if (stmt_cache_store != NULL)
    {
      stmt_cache_store->clear ();
    }
}

/* called only while the cache is on, as hm_stmt_cache_keep () */
void
hm_stmt_cache_record (const char *sql, int variant, void *session)
{
  STMT_CACHE_STORE *store = stmt_cache_get ();

  if (store != NULL)
    {
      store->make_record (sql, variant, (DB_SESSION *) session);
    }
}

void
hm_session_free (T_SRV_HANDLE * srv_handle)
{
  if (srv_handle->session)
    {
      db_close_session ((DB_SESSION *) (srv_handle->session));
    }
  srv_handle->session = NULL;
}

void
hm_col_update_info_clear (T_COL_UPDATE_INFO * col_update_info)
{
  memset (col_update_info, 0, sizeof (T_COL_UPDATE_INFO));
}

static void
srv_handle_content_free (T_SRV_HANDLE * srv_handle)
{
  FREE_MEM (srv_handle->sql_stmt);
  FREE_MEM (srv_handle->qr_app_sql);
  FREE_MEM (srv_handle->cgw_schema_info);	/* gateway schema_info rows; always NULL outside the gateway */
  FREE_MEM (srv_handle->cgw_schema_class_name);
  if (!is_cgw_mode)
    {
      hm_prepare_call_info_free (srv_handle->prepare_call_info);

      switch (srv_handle->schema_type)
	{
	case CCI_SCH_CLASS:
	case CCI_SCH_VCLASS:
	case CCI_SCH_ATTRIBUTE:
	case CCI_SCH_CLASS_ATTRIBUTE:
	case CCI_SCH_QUERY_SPEC:
	case CCI_SCH_DIRECT_SUPER_CLASS:
	case CCI_SCH_PRIMARY_KEY:
	case CCI_SCH_ATTR_WITH_SYNONYM:
	case CCI_SCH_SCHEMAS:
	case CCI_SCH_CURRENT_SCHEMA:
	case CCI_SCH_PROCEDURES:
	case CCI_SCH_PROCEDURE_COLUMNS:
	case CCI_SCH_FUNCTIONS:
	case CCI_SCH_FUNCTION_COLUMNS:
	  hm_qresult_end (srv_handle, TRUE);
	  hm_session_free (srv_handle);
	  break;

	case CCI_SCH_CLASS_PRIVILEGE:
	case CCI_SCH_ATTR_PRIVILEGE:
	case CCI_SCH_SUPERCLASS:
	case CCI_SCH_SUBCLASS:
	  FREE_MEM (srv_handle->session);
	  srv_handle->cur_result = NULL;
	  break;

	case CCI_SCH_TRIGGER:
	  if (srv_handle->session)
	    {
	      db_objlist_free ((DB_OBJLIST *) (srv_handle->session));
	    }
	  srv_handle->cur_result = NULL;
	  break;

	case CCI_SCH_IMPORTED_KEYS:
	case CCI_SCH_EXPORTED_KEYS:
	case CCI_SCH_CROSS_REFERENCE:
	  {
	    T_FK_INFO_RESULT *fk_res = (T_FK_INFO_RESULT *) srv_handle->session;

	    if (fk_res != NULL)
	      {
		release_all_fk_info_results (fk_res);
		srv_handle->session = NULL;
	      }
	    srv_handle->cur_result = NULL;
	  }
	  break;

	default:
	  if (srv_handle->schema_type < 0)
	    {
	      hm_qresult_end (srv_handle, TRUE);
	      hm_session_free (srv_handle);
	    }
	  break;
	}
    }
  else
    {
      srv_handle->session = NULL;
    }
}

void
hm_col_update_info_free (T_QUERY_RESULT * q_result)
{
  int i;

  if (q_result->col_update_info)
    {
      for (i = 0; i < q_result->num_column; i++)
	{
	  FREE_MEM (q_result->col_update_info[i].attr_name);
	  FREE_MEM (q_result->col_update_info[i].class_name);
	}
      FREE_MEM (q_result->col_update_info);
    }
  q_result->col_updatable = FALSE;
  q_result->num_column = 0;
}

static void
srv_handle_rm_tmp_file (int h_id, T_SRV_HANDLE * srv_handle)
{
  if (srv_handle->query_info_flag == TRUE)
    {
      char *p;

      p = cas_log_query_plan_file (h_id);
      if (p != NULL)
	{
	  unlink (p);
	}
    }
}

int
hm_srv_handle_get_current_count (void)
{
  return current_handle_count;
}

void
hm_set_current_srv_handle (int h_id)
{
  if (tran_is_in_libcas ())
    {
      /* do nothing */
    }
  else
    {
      current_handle_id = h_id;
    }
}

static void
prepare_call_info_dbval_clear (T_PREPARE_CALL_INFO * call_info)
{
  DB_VALUE **args;
  int i = 0;

  if (call_info)
    {
      if (call_info->dbval_ret)
	{
	  db_value_clear ((DB_VALUE *) call_info->dbval_ret);
	  db_make_null ((DB_VALUE *) call_info->dbval_ret);
	}

      args = (DB_VALUE **) call_info->dbval_args;

      if (call_info->is_first_out)
	{
	  db_value_clear (args[0]);
	  i++;
	}

      for (; i < call_info->num_args; i++)
	{
	  if (args[i])
	    {
	      db_make_null (args[i]);
	    }
	}
    }
}

void
hm_free_result (void *res)
{
  db_query_end ((DB_QUERY_RESULT *) res);
}

void
hm_prepare_call_info_free (T_PREPARE_CALL_INFO * call_info)
{
  if (call_info)
    {
      int i;

      prepare_call_info_dbval_clear (call_info);
      FREE_MEM (call_info->dbval_ret);
      for (i = 0; i < call_info->num_args; i++)
	{
	  FREE_MEM (((DB_VALUE **) call_info->dbval_args)[i]);
	}
      FREE_MEM (call_info->dbval_args);
      FREE_MEM (call_info->param_mode);
      FREE_MEM (call_info);
    }
}

void
release_all_fk_info_results (T_FK_INFO_RESULT * fk_res)
{
  T_FK_INFO_RESULT *fk, *fk_release;

  fk = fk_res;
  while (fk != NULL)
    {
      fk_release = fk;
      fk = fk->next;

      FREE_MEM (fk_release->pktable_name);
      FREE_MEM (fk_release->pkcolumn_name);
      FREE_MEM (fk_release->fktable_name);
      FREE_MEM (fk_release->fkcolumn_name);
      FREE_MEM (fk_release->fk_name);
      FREE_MEM (fk_release->pk_name);
      FREE_MEM (fk_release);
    }
}

void
hm_set_cgw_mode (bool enabled)
{
  is_cgw_mode = enabled;
}

void
hm_set_cgw_free_stmt_func (cgw_free_stmt_func_t func)
{
  cgw_free_stmt_func = func;
}

/* true if a commit would end a result set still open, or drop the locks a holdable updatable one updates under */
bool
hm_has_result_tied_to_tran (void)
{
  T_SRV_HANDLE *srv_handle;
  int i, j;

  for (i = 0; i < max_handle_id; i++)
    {
      srv_handle = srv_handle_table[i];
      if (srv_handle == NULL || srv_handle->q_result == NULL
	  || (srv_handle->is_holdable && srv_handle->is_updatable != TRUE))
	{
	  continue;
	}

      for (j = 0; j < srv_handle->num_q_result; j++)
	{
	  if (srv_handle->q_result[j].result != NULL)
	    {
	      return true;
	    }
	}
    }

  return false;
}
