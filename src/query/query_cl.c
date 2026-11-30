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
 * query_cl.c - Query processor main interface
 */

#ident "$Id$"

#include "config.h"

#include <ctype.h>
#include <stdio.h>
#include <assert.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h>

#include "query_cl.h"

#include "compile_context.h"
#include "db_elo.h"
#include "dbtype.h"
#include "internal_lob_marker.h"
#include "optimizer.h"
#include "network_interface_cl.h"
#include "internal_lob_stream_kind.h"
#include "transaction_cl.h"
#include "xasl.h"
#include "execute_statement.h"
#include "sp_context_rules.hpp"
#include "xasl_stream.hpp"

/*
 * check_sp_xasl_writes () - rules 2 and 3 for what the XASL a stored procedure inside a SQL statement is about to run
 *			     writes
 *   return: NO_ERROR, or the error set
 *   xasl_id(in): the XASL
 *
 * Note: An XASL the cache no longer has is not checked: running it fails with ER_QPROC_INVALID_XASLNODE, and the
 *       XASL compiled again is checked when it runs. So an XASL remembered is looked up before it is rejected.
 */
static int
check_sp_xasl_writes (const XASL_ID * xasl_id)
{
  XASL_STMT_INFO stmt_info;
  bool found = false;
  bool remembered;
  int ret;

  remembered = sp_find_xasl_writes (xasl_id, stmt_info);
  if (remembered)
    {
      ret = sp_check_xasl_allowed (stmt_info);
      if (ret == NO_ERROR)
	{
	  return NO_ERROR;
	}
      er_clear ();
    }

  ret = qmgr_get_xasl_stmt_info (xasl_id, &stmt_info, &found);
  if (ret != NO_ERROR || !found)
    {
      return ret;
    }
  if (!remembered)
    {
      sp_remember_xasl_writes (xasl_id, stmt_info);
    }

  return sp_check_xasl_allowed (stmt_info);
}

/*
 * prepare_query () - Prepares a query for later (and repetitive)
 *                         execution
 *   return		 : Error code
 *   context (in)	 : query string; used for hash key of the XASL cache
 *   stream (in/out)	 : XASL stream, size, xasl_id & xasl_header;
 *                         set to NULL if you want to look up the XASL cache
 *
 *   NOTE: If stream->xasl_header is not NULL, also XASL node header will be
 *	   requested from server. Inside a SQL statement a stored procedure runs, it remembers what the XASL writes
 *	   (sp_remember_xasl_writes ()), from the stream, or from the server when the XASL cache is looked up.
 */
int
prepare_query (COMPILE_CONTEXT * context, XASL_STREAM * stream)
{
  int ret = NO_ERROR;

  assert (context->sql_hash_text);

  /* if QO_PARAM_LEVEL indicate no execution, just return */
  if (qo_need_skip_execution ())
    {
      return NO_ERROR;
    }

  /* allocate XASL_ID, the caller is responsible to free this */
  stream->xasl_id = (XASL_ID *) malloc (sizeof (XASL_ID));
  if (stream->xasl_id == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (XASL_ID));
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }

  XASL_STMT_INFO stmt_info;
  const bool in_sql = (sp_In_sql_depth > 0);

  if (in_sql && stream->buffer == NULL)
    {
      stream->stmt_info = &stmt_info;
    }

  /* send XASL stream to the server and get XASL_ID */
  ret = qmgr_prepare_query (context, stream);
  stream->stmt_info = NULL;
  if (ret != NO_ERROR)
    {
      free_and_init (stream->xasl_id);
      ASSERT_ERROR ();
      return ret;
    }

  if (in_sql && (stream->buffer != NULL || !context->recompile_xasl) && stream->xasl_id != NULL
      && !XASL_ID_IS_NULL (stream->xasl_id))
    {
      if (stream->buffer != NULL)
	{
	  xasl_stream_get_stmt_info (stream->buffer, stmt_info);
	}
      sp_remember_xasl_writes (stream->xasl_id, stmt_info);
    }

  /* if the query is not found in the cache */
  if (stream->buffer == NULL && stream->xasl_id && XASL_ID_IS_NULL (stream->xasl_id))
    {
      free_and_init (stream->xasl_id);
    }

  assert (ret == NO_ERROR);

  return ret;
}

/*
 * execute_query_begin () - Common entry of the client execute paths
 *   return: false when QO_PARAM_LEVEL asks for no execution
 */
static bool
execute_query_begin (void)
{
  if (qo_need_skip_execution ())
    {
      return false;
    }

  if (prm_get_integer_value (PRM_ID_SUPPLEMENTAL_LOG))
    {
      cdc_Trigger_involved = false;
    }

  return true;
}

/*
 * execute_query () - Execute a prepared query
 *   return: Error code
 *   xasl_id(in)        : XASL file id that was a result of prepare_query()
 *   query_idp(out)     : query id to be used for getting results
 *   var_cnt(in)        : number of host variables
 *   varptr(in) : array of host variables (query input parameters)
 *   list_idp(out)      : query result file id (QFILE_LIST_ID)
 *   flag(in)   : flag
 *   clt_cache_time(in) :
 *   srv_cache_time(in) :
 */
int
execute_query (const XASL_ID * xasl_id, QUERY_ID * query_idp, int var_cnt, const DB_VALUE * varptr,
	       QFILE_LIST_ID ** list_idp, QUERY_FLAG flag, CACHE_TIME * clt_cache_time, CACHE_TIME * srv_cache_time)
{
  int query_timeout;
  int ret = NO_ERROR;

  *list_idp = NULL;

  if (!execute_query_begin ())
    {
      return NO_ERROR;
    }

  if (sp_In_sql_depth > 0 && xasl_id != NULL)
    {
      ret = check_sp_xasl_writes (xasl_id);
      if (ret != NO_ERROR)
	{
	  return ret;
	}
    }

  query_timeout = tran_get_query_timeout ();
  /* send XASL file id and host variables to the server and get QFILE_LIST_ID */
  *list_idp =
    qmgr_execute_query (xasl_id, query_idp, var_cnt, varptr, flag, clt_cache_time, srv_cache_time, query_timeout);

  if (*list_idp == NULL)
    {
      return ((ret = er_errid ()) == NO_ERROR) ? ER_FAILED : ret;
    }

  assert (ret == NO_ERROR);

  return ret;
}

#if defined(CS_MODE)
enum internal_lob_dml_input_kind
{
  INTERNAL_LOB_DML_INPUT_MEMORY,
  INTERNAL_LOB_DML_INPUT_ELO
};
typedef enum internal_lob_dml_input_kind INTERNAL_LOB_DML_INPUT_KIND;

typedef struct internal_lob_dml_input INTERNAL_LOB_DML_INPUT;
struct internal_lob_dml_input
{
  DB_TYPE type;
  INTERNAL_LOB_DML_INPUT_KIND kind;
  const char *data;
  DB_BIGINT data_length;
  DB_BIGINT logical_length;
  DB_ELO elo;
  char locator[PATH_MAX + 16];
};

static bool
query_is_internal_lob_dml_source (const DB_VALUE * value)
{
  DB_TYPE type;
  int marker;

  if (value == NULL || DB_IS_NULL (value))
    {
      return false;
    }

  type = DB_VALUE_TYPE (value);
  if (type != DB_TYPE_BLOB && type != DB_TYPE_CLOB)
    {
      return false;
    }

  marker = db_value_get_internal_lob_marker (value);
  return marker == DB_VALUE_INTERNAL_LOB_MARKER_NONE
    || marker == DB_VALUE_INTERNAL_LOB_MARKER_FILE_SOURCE || marker == DB_VALUE_INTERNAL_LOB_MARKER_PENDING;
}

/* a value the client would read from a file for this statement (CLOB_FROM_FILE/BLOB_FROM_FILE) */
bool
query_is_internal_lob_file_source (const DB_VALUE * value)
{
  int marker;

  if (!query_is_internal_lob_dml_source (value))
    {
      return false;
    }
  marker = db_value_get_internal_lob_marker (value);
  return marker == DB_VALUE_INTERNAL_LOB_MARKER_FILE_SOURCE || marker == DB_VALUE_INTERNAL_LOB_MARKER_PENDING;
}

/*
 * query_copy_without_unused_file_sources () - Copy the values with each LOB file source or pending value the
 *   statement does not use made NULL, since the server refuses one from a client even when it is unused
 *   return: error code
 *   used_vars(in): flags of the host variables the statement uses, or NULL for all
 *   copy_out(out): NULL when there is none, else a copy that only lends the values: free it, never clear it
 */
int
query_copy_without_unused_file_sources (int var_cnt, const DB_VALUE * varptr, const bool * used_vars,
					DB_VALUE ** copy_out)
{
  DB_VALUE *copy;
  int i;

  *copy_out = NULL;
  if (used_vars == NULL)
    {
      return NO_ERROR;
    }

  for (i = 0; i < var_cnt; i++)
    {
      if (!used_vars[i] && query_is_internal_lob_file_source (&varptr[i]))
	{
	  break;
	}
    }
  if (i == var_cnt)
    {
      return NO_ERROR;
    }

  copy = (DB_VALUE *) malloc ((size_t) var_cnt * sizeof (DB_VALUE));
  if (copy == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (size_t) var_cnt * sizeof (DB_VALUE));
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  for (i = 0; i < var_cnt; i++)
    {
      copy[i] = varptr[i];
      if (!used_vars[i] && query_is_internal_lob_file_source (&copy[i]))
	{
	  db_make_null (&copy[i]);
	}
    }
  *copy_out = copy;
  return NO_ERROR;
}

static bool
query_parse_internal_lob_file_source (const DB_VALUE * value, INTERNAL_LOB_DML_INPUT * input)
{
  const char *data = NULL;
  char marker[PATH_MAX + 128];
  char type_char;
  const char *path;
  long long data_length;
  long long logical_length;
  int size = 0;
  size_t locator_length;

  if (!db_get_internal_lob_marker_text (value, DB_VALUE_INTERNAL_LOB_MARKER_FILE_SOURCE, NULL, &data, &size)
      || !internal_lob_marker_parse_file_source (data, size, marker, (int) sizeof (marker), &type_char, &data_length,
						 &logical_length, &path))
    {
      return false;
    }

  if ((type_char == 'C' && input->type != DB_TYPE_CLOB) || (type_char == 'B' && input->type != DB_TYPE_BLOB)
      || data_length < 0 || data_length > DB_MAX_INTERNAL_LOB_LENGTH)
    {
      return false;
    }
  if ((input->type == DB_TYPE_CLOB && logical_length != -1)
      || (input->type == DB_TYPE_BLOB
	  && (logical_length < 0 || data_length > DB_BIGINT_MAX / 8 || logical_length != data_length * 8)))
    {
      return false;
    }

  locator_length = strlen (path);
  if (locator_length == 0 || locator_length >= sizeof (input->locator))
    {
      return false;
    }

  memcpy (input->locator, path, locator_length + 1);
  input->data_length = (DB_BIGINT) data_length;
  input->logical_length = input->type == DB_TYPE_BLOB ? (DB_BIGINT) logical_length : (DB_BIGINT) data_length;
  return true;
}

static bool
query_parse_internal_lob_pending_source (const DB_VALUE * value, INTERNAL_LOB_DML_INPUT * input)
{
  const char *data = NULL;
  char marker[PATH_MAX + 64];
  char type_char;
  long long data_length;
  int size = 0;
  const char *locator;
  size_t locator_length;

  if (!db_get_internal_lob_marker_text (value, DB_VALUE_INTERNAL_LOB_MARKER_PENDING, NULL, &data, &size)
      || !internal_lob_marker_parse_pending (data, size, marker, (int) sizeof (marker), &type_char, &data_length,
					     &locator))
    {
      return false;
    }

  if (data_length < 0 || data_length > DB_MAX_INTERNAL_LOB_LENGTH
      || (type_char == 'C' && input->type != DB_TYPE_CLOB) || (type_char == 'B' && input->type != DB_TYPE_BLOB))
    {
      return false;
    }

  locator_length = strlen (locator);
  if (locator_length == 0 || locator_length >= sizeof (input->locator))
    {
      return false;
    }

  memcpy (input->locator, locator, locator_length + 1);
  input->data_length = (DB_BIGINT) data_length;
  input->logical_length = input->type == DB_TYPE_BLOB ? input->data_length * 8 : input->data_length;
  return true;
}

static int
query_initialize_internal_lob_dml_input (const DB_VALUE * value, INTERNAL_LOB_DML_INPUT * input)
{
  int marker;

  memset (input, 0, sizeof (*input));
  input->type = DB_VALUE_TYPE (value);
  marker = db_value_get_internal_lob_marker (value);

  if (marker == DB_VALUE_INTERNAL_LOB_MARKER_NONE)
    {
      input->kind = INTERNAL_LOB_DML_INPUT_MEMORY;
      if (input->type == DB_TYPE_BLOB)
	{
	  int bit_length = 0;

	  input->data = (const char *) db_get_bit (value, &bit_length);
	  input->logical_length = bit_length;
	  input->data_length = (bit_length + 7LL) / 8LL;
	}
      else
	{
	  input->data = db_get_string (value);
	  input->data_length = db_get_string_size (value);
	  input->logical_length = input->data_length;
	}

      if (input->data_length < 0 || input->data_length > DB_MAX_INTERNAL_LOB_LENGTH
	  || input->logical_length < 0 || (input->data_length > 0 && input->data == NULL))
	{
	  return stream_session_set_error ("invalid materialized internal LOB DML payload");
	}
      return NO_ERROR;
    }

  input->kind = INTERNAL_LOB_DML_INPUT_ELO;
  if ((marker == DB_VALUE_INTERNAL_LOB_MARKER_FILE_SOURCE
       && !query_parse_internal_lob_file_source (value, input))
      || (marker == DB_VALUE_INTERNAL_LOB_MARKER_PENDING && !query_parse_internal_lob_pending_source (value, input)))
    {
      return stream_session_set_error ("invalid external internal LOB DML source marker");
    }

  input->elo.size = -1;
  input->elo.locator = input->locator;
  input->elo.meta_data = NULL;
  input->elo.type = ELO_FBO;
  input->elo.es_type = 0;
  {
    DB_BIGINT current_size = db_elo_size (&input->elo);

    if (current_size < 0)
      {
	return er_errid () == NO_ERROR ? ER_FAILED : er_errid ();
      }
    if (current_size != input->data_length)
      {
	if (marker != DB_VALUE_INTERNAL_LOB_MARKER_FILE_SOURCE)
	  {
	    er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_ES_GENERAL, 2, "LOB", "external LOB source size changed");
	    return ER_ES_GENERAL;
	  }
	if (current_size > DB_MAX_INTERNAL_LOB_LENGTH)
	  {
	    er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_ES_GENERAL, 2, "LOB input",
		    "source exceeds the 4 GiB LOB limit");
	    return ER_ES_GENERAL;
	  }
	/* a prepared statement reuses the marker made at prepare: read the file as it is now, as develop does */
	input->data_length = current_size;
	input->logical_length = input->type == DB_TYPE_BLOB ? current_size * 8 : current_size;
      }
  }
  return NO_ERROR;
}

static int
query_read_internal_lob_dml_input (const INTERNAL_LOB_DML_INPUT * input, DB_BIGINT offset, char *buffer,
				   int request_size, const char **data_out)
{
  if (input->kind == INTERNAL_LOB_DML_INPUT_MEMORY)
    {
      *data_out = input->data + offset;
      return NO_ERROR;
    }

  DB_BIGINT read_bytes = 0;
  int error = db_elo_read (&input->elo, (off_t) offset, buffer, (size_t) request_size, &read_bytes);
  if (error != NO_ERROR)
    {
      return error;
    }
  if (read_bytes != request_size)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_ES_GENERAL, 2, "LOB", "unexpected end of external LOB source");
      return ER_ES_GENERAL;
    }

  *data_out = buffer;
  return NO_ERROR;
}

/*
 * query_free_internal_lob_dml_inputs () - Free what query_prepare_internal_lob_dml_inputs () built.
 */
static void
query_free_internal_lob_dml_inputs (int var_cnt, DB_VALUE * stream_values, INTERNAL_LOB_DML_INPUT * inputs,
				    internal_lob_dml_slot_config * slot_configs)
{
  if (stream_values != NULL)
    {
      for (int i = 0; i < var_cnt; i++)
	{
	  db_value_clear (&stream_values[i]);
	}
      free_and_init (stream_values);
    }
  free_and_init (inputs);
  free_and_init (slot_configs);
}

/* A slot no DML stream has: a skipped value that is used after all fails instead of being stored as NULL. */
#define QUERY_INTERNAL_LOB_DML_UNUSED_SLOT INT_MAX

/* An in-memory LOB value up to this size goes with the request like any other parameter; only a bigger one is
 * streamed through a slot, so a multi-row INSERT of small values is not bounded by the slot count. */
/* [리뷰] 이 크기 이하 메모리 값은 슬롯 없이 일반 파라미터로 보낸다.
 * 작은 값 다행 INSERT가 문장당 슬롯 상한(1,024)에 묶이지 않게 하려는 것. */
#define QUERY_INTERNAL_LOB_DML_INLINE_MAX (64 * 1024)

static bool
query_internal_lob_dml_value_is_inline (const DB_VALUE * value)
{
  int size;

  if (db_value_get_internal_lob_marker (value) != DB_VALUE_INTERNAL_LOB_MARKER_NONE)
    {
      return false;
    }
  if (DB_VALUE_TYPE (value) == DB_TYPE_BLOB)
    {
      int bit_length = 0;

      (void) db_get_bit (value, &bit_length);
      size = (bit_length + 7) / 8;
    }
  else
    {
      size = db_get_string_size (value);
    }
  return size <= QUERY_INTERNAL_LOB_DML_INLINE_MAX;
}

/*
 * query_prepare_internal_lob_dml_inputs () - Turn the statement's Internal LOB parameters into stream slots.
 *   used_vars(in): flags of the host variables the statement uses, or NULL for all.  A LOB it does not use (one of an
 *                  earlier statement of the same buffer) is replaced by a slot marker no stream has, not sent.
 */
static int
query_prepare_internal_lob_dml_inputs (int var_cnt, const DB_VALUE * varptr, const bool * used_vars,
				       DB_VALUE ** stream_values_out, INTERNAL_LOB_DML_INPUT ** inputs_out,
				       internal_lob_dml_slot_config ** slot_configs_out, int *slot_count_out,
				       const OID * direct_class_oid, const bool * direct_vars)
{
  DB_VALUE *stream_values = NULL;
  INTERNAL_LOB_DML_INPUT *inputs = NULL;
  internal_lob_dml_slot_config *slot_configs = NULL;
  int slot_count = 0;
  int unused_count = 0;
  int error = NO_ERROR;

  *stream_values_out = NULL;
  *inputs_out = NULL;
  *slot_configs_out = NULL;
  *slot_count_out = 0;

  for (int i = 0; i < var_cnt; i++)
    {
      if (query_is_internal_lob_dml_source (&varptr[i]))
	{
	  if (used_vars != NULL && !used_vars[i])
	    {
	      unused_count++;
	    }
	  else if ((direct_vars == NULL || direct_vars[i]) && !query_internal_lob_dml_value_is_inline (&varptr[i]))
	    {
	      slot_count++;
	    }
	}
    }

  if (slot_count == 0 && unused_count == 0)
    {
      return NO_ERROR;
    }
  if (slot_count > 1024)
    {
      return stream_session_set_error ("too many internal LOB DML payload slots");
    }

  stream_values = (DB_VALUE *) malloc ((size_t) var_cnt * sizeof (DB_VALUE));
  if (stream_values != NULL)
    {
      /* NULL every value first: the cleanup below clears all of them, even when a later allocation fails */
      for (int i = 0; i < var_cnt; i++)
	{
	  db_make_null (&stream_values[i]);
	}
    }
  inputs = (INTERNAL_LOB_DML_INPUT *) malloc ((size_t) MAX (slot_count, 1) * sizeof (INTERNAL_LOB_DML_INPUT));
  slot_configs =
    (internal_lob_dml_slot_config *) malloc ((size_t) MAX (slot_count, 1) * sizeof (internal_lob_dml_slot_config));
  if (stream_values == NULL || inputs == NULL || slot_configs == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
	      (size_t) var_cnt * sizeof (DB_VALUE) + (size_t) slot_count
	      * (sizeof (INTERNAL_LOB_DML_INPUT) + sizeof (internal_lob_dml_slot_config)));
      error = ER_OUT_OF_VIRTUAL_MEMORY;
      goto exit;
    }

  for (int i = 0, slot = 0; i < var_cnt; i++)
    {
      if (!query_is_internal_lob_dml_source (&varptr[i]))
	{
	  error = db_value_clone ((DB_VALUE *) & varptr[i], &stream_values[i]);
	  if (error != NO_ERROR)
	    {
	      goto exit;
	    }
	  continue;
	}
      if (used_vars != NULL && !used_vars[i])
	{
	  error = internal_lob_dml_make_slot_value (&stream_values[i], DB_VALUE_TYPE (&varptr[i]),
						    QUERY_INTERNAL_LOB_DML_UNUSED_SLOT);
	  if (error != NO_ERROR)
	    {
	      goto exit;
	    }
	  continue;
	}
      /* [리뷰] 식 안 LOB(CLOB_TO_CHAR(?) 등)과 작은 값은 내용 그대로 보낸다.
       * 이 자리의 파일 소스는 거부한다. 파일 소스는 LOB 컬럼 값 자리에만 온다. */
      if ((direct_vars != NULL && !direct_vars[i]) || query_internal_lob_dml_value_is_inline (&varptr[i]))
	{
	  /* a LOB parameter inside an expression (CLOB_TO_CHAR (?), ...) is not resolved by the row write, and a
	   * small value needs no slot: its content goes with the request like any other parameter */
	  if (db_value_get_internal_lob_marker (&varptr[i]) != DB_VALUE_INTERNAL_LOB_MARKER_NONE)
	    {
	      error = stream_session_set_error ("a LOB file source can only be a LOB column value");
	      goto exit;
	    }
	  error = db_value_clone ((DB_VALUE *) & varptr[i], &stream_values[i]);
	  if (error != NO_ERROR)
	    {
	      goto exit;
	    }
	  continue;
	}

      error = query_initialize_internal_lob_dml_input (&varptr[i], &inputs[slot]);
      if (error != NO_ERROR)
	{
	  goto exit;
	}

      slot_configs[slot].type = inputs[slot].type;
      slot_configs[slot].data_length = inputs[slot].data_length;
      slot_configs[slot].logical_length = inputs[slot].logical_length;
      if (direct_class_oid != NULL && !OID_ISNULL (direct_class_oid))
	{
	  slot_configs[slot].flags = INTERNAL_LOB_DML_SLOT_FLAG_DIRECT_REVERSE;
	  slot_configs[slot].class_oid = *direct_class_oid;
	}
      else
	{
	  slot_configs[slot].flags = 0;
	  OID_SET_NULL (&slot_configs[slot].class_oid);
	}
      error = internal_lob_dml_make_slot_value (&stream_values[i], inputs[slot].type, slot);
      if (error != NO_ERROR)
	{
	  goto exit;
	}
      slot++;
    }

  *stream_values_out = stream_values;
  *inputs_out = inputs;
  *slot_configs_out = slot_configs;
  *slot_count_out = slot_count;
  return NO_ERROR;

exit:
  query_free_internal_lob_dml_inputs (var_cnt, stream_values, inputs, slot_configs);
  return error;
}

static int
query_send_internal_lob_dml_inputs (const INTERNAL_LOB_DML_INPUT * inputs,
				    const internal_lob_dml_slot_config * slot_configs, int slot_count)
{
  const int chunk_size = 1024 * 1024;
  char *chunk_buffer;
  int error = NO_ERROR;

  chunk_buffer = (char *) malloc (chunk_size);
  if (chunk_buffer == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, chunk_size);
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }

  for (int slot = 0; slot < slot_count && error == NO_ERROR; slot++)
    {
      bool reverse = (slot_configs[slot].flags & INTERNAL_LOB_DML_SLOT_FLAG_DIRECT_REVERSE) != 0;
      DB_BIGINT cursor = reverse ? inputs[slot].data_length : 0;

      while ((reverse && cursor > 0) || (!reverse && cursor < inputs[slot].data_length))
	{
	  DB_BIGINT remaining = reverse ? cursor : inputs[slot].data_length - cursor;
	  int send_size = remaining < chunk_size ? (int) remaining : chunk_size;
	  DB_BIGINT offset = reverse ? cursor - send_size : cursor;
	  const char *send_data = NULL;

	  error = query_read_internal_lob_dml_input (&inputs[slot], offset, chunk_buffer, send_size, &send_data);
	  if (error != NO_ERROR)
	    {
	      break;
	    }
	  error = internal_lob_dml_from_send_data (slot, offset, send_data, send_size);
	  if (error != NO_ERROR)
	    {
	      /* The server drops the stream session on the first failed chunk, so every later send would only
	       * waste bandwidth and replace this error with "no active stream session". */
	      break;
	    }
	  cursor = reverse ? offset : cursor + send_size;
	}
    }

  free_and_init (chunk_buffer);
  return error;
}

/*
 * query_needs_internal_lob_dml_stream () - Does a LOB column value of the statement need a DML stream slot: a file
 *   source, or an in-memory value over the inline size? The arguments are those of
 *   execute_query_with_internal_lob_dml ().
 */
bool
query_needs_internal_lob_dml_stream (int var_cnt, const DB_VALUE * varptr, const bool * used_vars,
				     const bool * direct_vars)
{
  for (int i = 0; i < var_cnt; i++)
    {
      if ((used_vars == NULL || used_vars[i]) && (direct_vars == NULL || direct_vars[i])
	  && query_is_internal_lob_dml_source (&varptr[i]) && !query_internal_lob_dml_value_is_inline (&varptr[i]))
	{
	  return true;
	}
    }
  return false;
}
#endif /* CS_MODE */

/*
 * check_client_internal_lob_dml_params () - Refuse Internal LOB parameters on a client-owned DML path.
 */
int
check_client_internal_lob_dml_params (int var_cnt, const DB_VALUE * varptr, const bool * used_vars)
{
#if defined(CS_MODE)
  DB_VALUE *stream_values = NULL;
  INTERNAL_LOB_DML_INPUT *inputs = NULL;
  internal_lob_dml_slot_config *slot_configs = NULL;
  int slot_count = 0;
  int error;

  if (var_cnt <= 0 || varptr == NULL)
    {
      return NO_ERROR;
    }

  error = query_prepare_internal_lob_dml_inputs (var_cnt, varptr, used_vars, &stream_values, &inputs, &slot_configs,
						 &slot_count, NULL, NULL);
  if (error == NO_ERROR && slot_count > 0)
    {
      /* The client object path (trigger, view or object-level DML) assigns through obj_assign_value (), which
       * refuses an unresolved Internal LOB envelope, so fail here before any payload is sent. */
      error = stream_session_set_error ("LOB payload cannot be written through the client object path; a "
					"trigger, a view, or object-level DML forces that path");
    }

  query_free_internal_lob_dml_inputs (var_cnt, stream_values, inputs, slot_configs);
  return error;
#else /* CS_MODE */
  return NO_ERROR;
#endif /* !CS_MODE */
}

#if defined(CS_MODE)
/*
 * query_upload_internal_lob_dml_input () - Stream one LOB parameter up as the upload a driver sends
 *   return: error code
 *   value(in): a file source, a pending value or an in-memory value
 *   upload(out): the UPLOAD envelope naming it
 *   token(out): its upload token
 */
static int
query_upload_internal_lob_dml_input (const DB_VALUE * value, DB_VALUE * upload, INT64 * token)
{
  const int chunk_size = 1024 * 1024;
  INTERNAL_LOB_DML_INPUT input;
  char config[INTERNAL_LOB_STREAM_CONFIG_SIZE];
  char text[128];
  char *chunk_buffer = NULL;
  INT64 data_length, logical_length;
  int text_len;
  int error;

  *token = 0;
  error = query_initialize_internal_lob_dml_input (value, &input);
  if (error != NO_ERROR)
    {
      return error;
    }
  data_length = (INT64) input.data_length;
  logical_length = (INT64) input.logical_length;

  chunk_buffer = (char *) malloc (chunk_size);
  if (chunk_buffer == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, chunk_size);
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }

  OR_PUT_INT (config, INTERNAL_LOB_STREAM_CONFIG_VERSION);
  OR_PUT_INT (config + OR_INT_SIZE,
	      input.type == DB_TYPE_BLOB ? INTERNAL_LOB_STREAM_TYPE_BLOB : INTERNAL_LOB_STREAM_TYPE_CLOB);
  OR_PUT_INT64 (config + OR_INT_SIZE * 2, &data_length);
  OR_PUT_INT64 (config + OR_INT_SIZE * 2 + OR_INT64_SIZE, &logical_length);

  error = stream_from_init (STREAM_KIND_INTERNAL_LOB, config, (int) sizeof (config), 0, NULL, 0, NULL, NULL);
  for (INT64 offset = 0; error == NO_ERROR && offset < data_length;)
    {
      int send_size = (data_length - offset < chunk_size) ? (int) (data_length - offset) : chunk_size;
      const char *send_data = NULL;

      error = query_read_internal_lob_dml_input (&input, offset, chunk_buffer, send_size, &send_data);
      if (error == NO_ERROR)
	{
	  error = stream_from_send_data (send_data, send_size);
	}
      offset += send_size;
    }
  if (error == NO_ERROR)
    {
      error = stream_from_end (token, NULL, 0);
    }
  else if (stream_from_is_open ())
    {
      (void) stream_from_abort ();
    }
  free_and_init (chunk_buffer);
  if (error != NO_ERROR)
    {
      *token = 0;
      return error;
    }

  text_len = snprintf (text, sizeof (text), INTERNAL_LOB_UPLOAD_PREFIX "%c:%lld:%lld:%lld",
		       input.type == DB_TYPE_BLOB ? 'B' : 'C', (long long) *token, (long long) data_length,
		       (long long) logical_length);
  error = db_make_internal_lob_marker_value (upload, input.type, text, text_len, DB_VALUE_INTERNAL_LOB_MARKER_UPLOAD);
  if (error != NO_ERROR)
    {
      (void) internal_lob_upload_release_from_server (*token);
      *token = 0;
    }
  return error;
}
#endif /* CS_MODE */

/*
 * query_upload_client_internal_lob_dml_params () - Upload the LOB parameters a client-owned DML statement uses that
 *   its records cannot carry: a file source, or a value over the inline size
 *   return: error code
 *   var_cnt(in), varptr(in/out): the statement's host variables; each such one is replaced by its upload
 *   used_vars(in): flags of the host variables the statement uses, or NULL for all
 *   uploads(out): what query_end_client_internal_lob_dml_params () restores and releases
 */
int
query_upload_client_internal_lob_dml_params (int var_cnt, DB_VALUE * varptr, const bool * used_vars,
					     QUERY_CLIENT_LOB_UPLOADS * uploads)
{
  int error = NO_ERROR;

  memset (uploads, 0, sizeof (*uploads));
#if defined(CS_MODE)
  for (int i = 0; i < var_cnt && error == NO_ERROR; i++)
    {
      DB_VALUE upload;
      INT64 token;

      if ((used_vars != NULL && !used_vars[i]) || !query_is_internal_lob_dml_source (&varptr[i])
	  || query_internal_lob_dml_value_is_inline (&varptr[i]))
	{
	  continue;
	}

      if (uploads->indexes == NULL)
	{
	  uploads->indexes = (int *) malloc (sizeof (int) * var_cnt);
	  uploads->saved = (DB_VALUE *) malloc (sizeof (DB_VALUE) * var_cnt);
	  uploads->tokens = (INT64 *) malloc (sizeof (INT64) * var_cnt);
	  if (uploads->indexes == NULL || uploads->saved == NULL || uploads->tokens == NULL)
	    {
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
		      (sizeof (int) + sizeof (DB_VALUE) + sizeof (INT64)) * var_cnt);
	      error = ER_OUT_OF_VIRTUAL_MEMORY;
	      break;
	    }
	}

      error = query_upload_internal_lob_dml_input (&varptr[i], &upload, &token);
      if (error == NO_ERROR)
	{
	  uploads->indexes[uploads->count] = i;
	  uploads->saved[uploads->count] = varptr[i];
	  uploads->tokens[uploads->count] = token;
	  uploads->count++;
	  varptr[i] = upload;
	}
    }

  if (error != NO_ERROR)
    {
      (void) query_end_client_internal_lob_dml_params (varptr, uploads, error);
    }
#endif /* CS_MODE */
  return error;
}

/*
 * query_end_client_internal_lob_dml_params () - Restore the host variables the uploads stood in for and release
 *   the uploads, once the objects the statement wrote are flushed: the server reads an upload when it stores them
 *   return: error, or the flush error when the statement succeeded and its flush did not
 *   varptr(in/out): the statement's host variables
 *   uploads(in/out): made by query_upload_client_internal_lob_dml_params ()
 *   error(in): the statement's result (an error code, or a count)
 */
int
query_end_client_internal_lob_dml_params (DB_VALUE * varptr, QUERY_CLIENT_LOB_UPLOADS * uploads, int error)
{
  if (uploads->count > 0 && error >= NO_ERROR)
    {
      int flush_error = tran_flush_to_commit ();

      if (flush_error != NO_ERROR)
	{
	  error = flush_error;
	}
    }

  for (int k = 0; k < uploads->count; k++)
    {
      db_value_clear (&varptr[uploads->indexes[k]]);
      varptr[uploads->indexes[k]] = uploads->saved[k];
      (void) internal_lob_upload_release_from_server (uploads->tokens[k]);
    }
  free_and_init (uploads->indexes);
  free_and_init (uploads->saved);
  free_and_init (uploads->tokens);
  uploads->count = 0;
  return error;
}

/* What a failed or given-up internal LOB DML stream rolls back to: the stream's abort undoes nothing (#8019). */
#define QUERY_INTERNAL_LOB_DML_SAVEPOINT "iNTERNALlOBdMLsTREAM"

/*
 * execute_query_with_internal_lob_dml () - Execute INSERT/UPDATE with materialized Internal LOB parameters through
 *                                          the COPY-style, DML-owning stream session.
 *
 * Each BLOB/CLOB parameter becomes a typed slot marker and its bytes go as bounded slot frames; STREAM_END executes
 * the prepared XASL and returns the affected-row count.  Non-LOB statements and SA mode use plain execute_query.
 */
int
execute_query_with_internal_lob_dml (const XASL_ID * xasl_id, QUERY_ID * query_idp, int var_cnt,
				     const DB_VALUE * varptr, QFILE_LIST_ID ** list_idp, QUERY_FLAG flag,
				     CACHE_TIME * clt_cache_time, CACHE_TIME * srv_cache_time,
				     const OID * direct_class_oid, const bool * used_vars, const bool * direct_vars)
{
  /* [리뷰] 슬롯이 있으면 INIT·조각 전송·END로 실행, 없으면 execute_query.
   * 자동커밋 플래그를 빼고 보내며, 커밋은 END 뒤 여기서 한다.
   * INIT 전 세이브포인트로 실패·포기한 스트림이 쓴 체인을 되돌린다. 원 오류는 er_stack으로 보존한다. */
#if defined(CS_MODE)
  DB_VALUE *stream_values = NULL;
  INTERNAL_LOB_DML_INPUT *inputs = NULL;
  internal_lob_dml_slot_config *slot_configs = NULL;
  QFILE_LIST_ID *result_list = NULL;
  int slot_count = 0;
  QUERY_FLAG stream_flag;
  CACHE_TIME local_cache_time;
  INT64 affected_rows = 0;
  bool execute_with_commit;
  int query_timeout;
  int error;

  *list_idp = NULL;
  if (query_idp != NULL)
    {
      *query_idp = NULL_QUERY_ID;
    }

  if (var_cnt <= 0 || varptr == NULL)
    {
      return execute_query (xasl_id, query_idp, var_cnt, varptr, list_idp, flag, clt_cache_time, srv_cache_time);
    }

  if ((flag & RETURN_GENERATED_KEYS) != 0)
    {
      /* The generated-keys path bypasses the DML-owning stream session. A direct Internal LOB file source
       * would then be shipped to the server as a FILE_SOURCE marker and opened with the server process's own
       * credentials (arbitrary server-side file read). Reject rather than silently fall back; an in-memory
       * value carries its content and goes through as any other host variable. */
      for (int i = 0; i < var_cnt; i++)
	{
	  if ((used_vars == NULL || used_vars[i]) && query_is_internal_lob_file_source (&varptr[i]))
	    {
	      return stream_session_set_error ("generated keys are not supported with LOB file sources");
	    }
	}

      DB_VALUE *vars = NULL;

      error = query_copy_without_unused_file_sources (var_cnt, varptr, used_vars, &vars);
      if (error != NO_ERROR)
	{
	  return error;
	}
      error = execute_query (xasl_id, query_idp, var_cnt, vars != NULL ? vars : varptr, list_idp, flag,
			     clt_cache_time, srv_cache_time);
      free_and_init (vars);
      return error;
    }

  if (!execute_query_begin ())
    {
      return NO_ERROR;
    }

  error = query_prepare_internal_lob_dml_inputs (var_cnt, varptr, used_vars, &stream_values, &inputs, &slot_configs,
						 &slot_count, direct_class_oid, direct_vars);
  if (error != NO_ERROR)
    {
      return error;
    }
  if (slot_count == 0)
    {
      /* stream_values, when built, holds only skipped LOBs of other statements */
      error = execute_query (xasl_id, query_idp, var_cnt, stream_values != NULL ? stream_values : varptr, list_idp,
			     flag, clt_cache_time, srv_cache_time);
      query_free_internal_lob_dml_inputs (var_cnt, stream_values, inputs, slot_configs);
      return error;
    }

  /* the stream runs the XASL without execute_query (): the same check for a statement a stored procedure runs */
  if (sp_In_sql_depth > 0 && xasl_id != NULL)
    {
      error = check_sp_xasl_writes (xasl_id);
      if (error != NO_ERROR)
	{
	  goto exit;
	}
    }

  result_list = (QFILE_LIST_ID *) malloc (sizeof (QFILE_LIST_ID));
  if (result_list == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (QFILE_LIST_ID));
      error = ER_OUT_OF_VIRTUAL_MEMORY;
      goto exit;
    }
  QFILE_CLEAR_LIST_ID (result_list);

  execute_with_commit = IS_QUERY_EXECUTE_WITH_COMMIT (flag);
  stream_flag = flag & ~(EXECUTE_QUERY_WITH_COMMIT | TRAN_AUTO_COMMIT | EXECUTE_QUERY_WITHOUT_DATA_BUFFERS);
  if (clt_cache_time == NULL)
    {
      CACHE_TIME_RESET (&local_cache_time);
      clt_cache_time = &local_cache_time;
    }
  if (srv_cache_time != NULL)
    {
      CACHE_TIME_RESET (srv_cache_time);
    }
  query_timeout = tran_get_query_timeout ();

  error = tran_system_savepoint (QUERY_INTERNAL_LOB_DML_SAVEPOINT);
  if (error != NO_ERROR)
    {
      goto exit;
    }

  error = internal_lob_dml_from_init (xasl_id, var_cnt, stream_values, stream_flag, clt_cache_time, query_timeout,
				      slot_configs, slot_count);
  if (error != NO_ERROR)
    {
      /* a refused open may already have put work into the transaction */
      if (error != ER_LK_UNILATERALLY_ABORTED)
	{
	  er_stack_push ();
	  (void) tran_abort_upto_system_savepoint (QUERY_INTERNAL_LOB_DML_SAVEPOINT);
	  er_stack_pop ();
	}
      goto exit;
    }
  /* a refused chunk, a failed END or the ABORT below rolls back to it (stream_roll_back_given_up ()) */
  stream_from_set_savepoint (QUERY_INTERNAL_LOB_DML_SAVEPOINT);

  error = query_send_internal_lob_dml_inputs (inputs, slot_configs, slot_count);
  if (error == NO_ERROR)
    {
      error = internal_lob_dml_from_end (&affected_rows);
    }
  if (error != NO_ERROR)
    {
      int stream_error = error;

      if (stream_from_is_open ())
	{
	  /* the client gave up (its source failed); the server dropped the stream on any other failure */
	  er_stack_push ();
	  (void) stream_from_abort ();
	  er_stack_pop ();
	}
      if (execute_with_commit)
	{
	  (void) tran_abort ();
	}
      error = stream_error;
      goto exit;
    }

  if (execute_with_commit)
    {
      error = tran_commit (false);
      if (error != NO_ERROR)
	{
	  int commit_error = error;
	  (void) tran_abort ();
	  error = commit_error;
	  goto exit;
	}
      tran_set_latest_query_status (NO_ERROR, TRAN_UNACTIVE_COMMITTED, false);
    }

  result_list->tuple_cnt = affected_rows;
  *list_idp = result_list;
  result_list = NULL;

exit:
  query_free_internal_lob_dml_inputs (var_cnt, stream_values, inputs, slot_configs);
  free_and_init (result_list);
  return error;
#else /* CS_MODE */
  return execute_query (xasl_id, query_idp, var_cnt, varptr, list_idp, flag, clt_cache_time, srv_cache_time);
#endif /* !CS_MODE */
}

/*
 * query_set_one_shot_plan_key () - Key the plan of context to this execution only, for a plan that holds values read
 *   now, such as the file length of CLOB_LENGTH (CLOB_FROM_FILE (...)); drop it with query_drop_one_shot_plan ()
 *   return: error code
 */
int
query_set_one_shot_plan_key (COMPILE_CONTEXT * context)
{
  static CUB_THREAD_LOCAL unsigned int one_shot_count = 0;
  static CUB_THREAD_LOCAL char hash_text[64];

  snprintf (hash_text, sizeof (hash_text), "internal LOB one-shot DML %d %u", tm_Tran_index, ++one_shot_count);
  context->sql_hash_text = hash_text;
  /* insert even if the key were taken: never run another statement's plan */
  context->recompile_xasl = true;
  return SHA1Compute ((const unsigned char *) hash_text, strlen (hash_text), &context->sha1);
}

/*
 * query_drop_one_shot_plan () - Drop the plan cached under the key of query_set_one_shot_plan_key ()
 */
void
query_drop_one_shot_plan (const COMPILE_CONTEXT * context)
{
  char sha1_text[45];

  snprintf (sha1_text, sizeof (sha1_text), "%08x %08x %08x %08x %08x", SHA1_AS_ARGS (&context->sha1));
  er_stack_push ();
  (void) qmgr_drop_query_plans_by_sha1 (sha1_text);
  er_stack_pop ();
}

#if defined(CS_MODE)
/*
 * prepare_and_execute_query_with_internal_lob_dml () - prepare_and_execute_query () for an INSERT/UPDATE that was
 *   not prepared and has a LOB value to stream (query_needs_internal_lob_dml_stream ())
 *
 * The DML stream runs a cached plan, so this plan is cached under a key of this execution only and dropped after.
 */
int
prepare_and_execute_query_with_internal_lob_dml (char *stream, int stream_size, QUERY_ID * query_idp, int var_cnt,
						 const DB_VALUE * varptr, QFILE_LIST_ID ** list_idp, QUERY_FLAG flag,
						 const OID * direct_class_oid, const bool * used_vars,
						 const bool * direct_vars)
{
  COMPILE_CONTEXT context;
  XASL_STREAM xasl_stream;
  XASL_STMT_INFO stmt_info;
  int error;

  *list_idp = NULL;

  /* the rules prepare_and_execute_query () checks, and its frame for a stored procedure the statement calls */
  stmt_info.stmt_flags = xasl_stream_get_stmt_flags (stream);
  const bool has_sp_call = (stmt_info.stmt_flags & XASL_STMT_HAS_SP_CALL) != 0;

  if (has_sp_call || sp_In_sql_depth > 0)
    {
      xasl_stream_get_stmt_info (stream, stmt_info);
      error = sp_check_xasl_allowed (stmt_info);
      if (error != NO_ERROR)
	{
	  return error;
	}
    }

  sp_frame_guard frame_guard (has_sp_call, stmt_info);

  memset (&context, 0, sizeof (context));
  error = query_set_one_shot_plan_key (&context);
  if (error != NO_ERROR)
    {
      return error;
    }

  memset (&xasl_stream, 0, sizeof (xasl_stream));
  xasl_stream.buffer = stream;
  xasl_stream.buffer_size = stream_size;
  error = prepare_query (&context, &xasl_stream);
  if (error != NO_ERROR || xasl_stream.xasl_id == NULL)
    {
      /* no XASL id and no error: QO_PARAM_LEVEL asks for no execution */
      return error;
    }

  if (do_Trigger_involved && prm_get_integer_value (PRM_ID_SUPPLEMENTAL_LOG))
    {
      flag |= TRIGGER_IS_INVOLVED;
    }
  error = execute_query_with_internal_lob_dml (xasl_stream.xasl_id, query_idp, var_cnt, varptr, list_idp, flag, NULL,
					       NULL, direct_class_oid, used_vars, direct_vars);

  query_drop_one_shot_plan (&context);
  free_and_init (xasl_stream.xasl_id);
  return error;
}
#endif /* CS_MODE */

/*
 * prepare_and_execute_query () -
 *   return:
 *   stream(in) : packed XASL tree
 *   stream_size(in)   : size of stream
 *   query_id(in)       :
 *   var_cnt(in)        : number of input values for positional variables
 *   varptr(in) : pointer to the array of input values
 *   result(out): pointer to result list id pointer
 *   flag(in)   : flag
 *
 * Note: Prepares and executes a query, and the result is returned
 *       through a list id (actually the list file).
 *       For csql, var_cnt must be 0 and varptr be NULL.
 *       It is the caller's responsibility to free result QFILE_LIST_ID by
 *       calling regu_free_listid.
 */
int
prepare_and_execute_query (char *stream, int stream_size, QUERY_ID * query_id, int var_cnt, DB_VALUE * varptr,
			   QFILE_LIST_ID ** result, QUERY_FLAG flag)
{
  QFILE_LIST_ID *list_idptr;
  int query_timeout;
  int ret = NO_ERROR;

  if (qo_need_skip_execution ())
    {
      *result = NULL;

      return NO_ERROR;
    }

  if (do_Trigger_involved && prm_get_integer_value (PRM_ID_SUPPLEMENTAL_LOG))
    {
      cdc_Trigger_involved = true;
      flag |= TRIGGER_IS_INVOLVED;
    }
  else
    {
      cdc_Trigger_involved = false;
    }

  XASL_STMT_INFO stmt_info;

  stmt_info.stmt_flags = xasl_stream_get_stmt_flags (stream);
  const bool has_sp_call = (stmt_info.stmt_flags & XASL_STMT_HAS_SP_CALL) != 0;

  if (has_sp_call || sp_In_sql_depth > 0)
    {
      xasl_stream_get_stmt_info (stream, stmt_info);
      ret = sp_check_xasl_allowed (stmt_info);
      if (ret != NO_ERROR)
	{
	  return ret;
	}
    }

  sp_frame_guard frame_guard (has_sp_call, stmt_info);

  query_timeout = tran_get_query_timeout ();
  list_idptr = qmgr_prepare_and_execute_query (stream, stream_size, query_id, var_cnt, varptr, flag, query_timeout);
  if (list_idptr == NULL)
    {
      return ((ret = er_errid ()) == NO_ERROR) ? ER_FAILED : ret;
    }

  *result = list_idptr;

  assert (*result != NULL);
  assert (ret == NO_ERROR);

  return ret;
}
