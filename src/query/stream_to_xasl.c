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
 * stream_to_xasl.c - XASL tree restorer
 */

#ident "$Id$"

#include "config.h"

#include <assert.h>
#include <cstring>
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

#include "stream_to_xasl.h"

#include "dbtype.h"
#include "domain_rules.h"
#include "error_manager.h"
#include "memory_private_allocator.hpp"
#include "fetch.h"
#include "set_object.h"
#include "query_aggregate.hpp"
#include "query_analytic.hpp"
#include "query_hash_lookup.hpp"
#include "expr_compile.h"
#include "xasl.h"
#include "xasl_aggregate.hpp"
#include "xasl_analytic.hpp"
#include "xasl_predicate.hpp"
#include "xasl_stream.hpp"
#include "xasl_unpack_info.hpp"
#include "pl_signature.hpp"
#if !defined (NDEBUG)
#include <vector>
#endif

// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

static ACCESS_SPEC_TYPE *stx_restore_access_spec_type (THREAD_ENTRY * thread_p, char **ptr, void *arg);
static AGGREGATE_TYPE *stx_restore_aggregate_type (THREAD_ENTRY * thread_p, char *ptr);
static SP_TYPE *stx_restore_sp_type (THREAD_ENTRY * thread_p, char *ptr);
static FUNCTION_TYPE *stx_restore_function_type (THREAD_ENTRY * thread_p, char *ptr);
static ANALYTIC_TYPE *stx_restore_analytic_type (THREAD_ENTRY * thread_p, char *ptr);
static ANALYTIC_EVAL_TYPE *stx_restore_analytic_eval_type (THREAD_ENTRY * thread_p, char *ptr);
static QFILE_SORTED_LIST_ID *stx_restore_srlist_id (THREAD_ENTRY * thread_p, char *ptr);
static QFILE_LIST_ID *stx_restore_list_id (THREAD_ENTRY * thread_p, char *ptr);
static ARITH_TYPE *stx_restore_arith_type (THREAD_ENTRY * thread_p, char *ptr);
static INDX_INFO *stx_restore_indx_info (THREAD_ENTRY * thread_p, char *ptr);
static OUTPTR_LIST *stx_restore_outptr_list (THREAD_ENTRY * thread_p, char *ptr);
static SELUPD_LIST *stx_restore_selupd_list (THREAD_ENTRY * thread_p, char *ptr);
static UPDDEL_CLASS_INFO *stx_restore_update_class_info_array (THREAD_ENTRY * thread_p, char *ptr, int num_classes);
static UPDATE_ASSIGNMENT *stx_restore_update_assignment_array (THREAD_ENTRY * thread_p, char *ptr, int num_assigns);
static ODKU_INFO *stx_restore_odku_info (THREAD_ENTRY * thread_p, char *ptr);
static PRED_EXPR *stx_restore_pred_expr (THREAD_ENTRY * thread_p, char *ptr);
static REGU_VARIABLE *stx_restore_regu_variable (THREAD_ENTRY * thread_p, char *ptr);
static REGU_VARIABLE_LIST stx_restore_regu_variable_list (THREAD_ENTRY * thread_p, char *ptr);
static REGU_VARLIST_LIST stx_restore_regu_varlist_list (THREAD_ENTRY * thread_p, char *ptr);
static SORT_LIST *stx_restore_sort_list (THREAD_ENTRY * thread_p, char *ptr);
static VAL_LIST *stx_restore_val_list (THREAD_ENTRY * thread_p, char *ptr);
static DB_VALUE *stx_restore_db_value (THREAD_ENTRY * thread_p, char *ptr);
#if defined(ENABLE_UNUSED_FUNCTION)
static QPROC_DB_VALUE_LIST stx_restore_db_value_list (THREAD_ENTRY * thread_p, char *ptr);
#endif
static XASL_NODE *stx_restore_xasl_node (THREAD_ENTRY * thread_p, char *ptr);
static PRED_EXPR_WITH_CONTEXT *stx_restore_filter_pred_node (THREAD_ENTRY * thread_p, char *ptr);
static FUNC_PRED *stx_restore_func_pred (THREAD_ENTRY * thread_p, char *ptr);
static HEAP_CACHE_ATTRINFO *stx_restore_cache_attrinfo (THREAD_ENTRY * thread_p, char *ptr);
static DB_VALUE **stx_restore_db_value_array_extra (THREAD_ENTRY * thread_p, char *ptr, int size, int total_size);
static int *stx_restore_int_array (THREAD_ENTRY * thread_p, char *ptr, int size);
static OID *stx_restore_OID_array (THREAD_ENTRY * thread_p, char *ptr, int size);

static PL_SIGNATURE_ARRAY_TYPE *stx_restore_pl_sig_array (THREAD_ENTRY * thread_p, char *ptr);
static PL_SIGNATURE_TYPE *stx_restore_pl_sig (THREAD_ENTRY * thread_p, char *ptr);

static KEY_RANGE *stx_restore_key_range_array (THREAD_ENTRY * thread_p, char *ptr, int size);

static char *stx_build_xasl_node (THREAD_ENTRY * thread_p, char *tmp, XASL_NODE * ptr);
static char *stx_build_xasl_header (THREAD_ENTRY * thread_p, char *ptr, XASL_NODE_HEADER * xasl_header);
static char *stx_build_filter_pred_node (THREAD_ENTRY * thread_p, char *ptr, PRED_EXPR_WITH_CONTEXT * pred);
static char *stx_build_func_pred (THREAD_ENTRY * thread_p, char *tmp, FUNC_PRED * ptr);
static char *stx_build_cache_attrinfo (char *tmp);
static char *stx_build_list_id (THREAD_ENTRY * thread_p, char *tmp, QFILE_LIST_ID * ptr);
static char *stx_build_sub_xasl_id (THREAD_ENTRY * thread_p, char *tmp, XASL_ID * ptr);

static char *stx_build_pl_sig (THREAD_ENTRY * thread_p, char *ptr, PL_SIGNATURE_TYPE * sig);
static char *stx_build_pl_sig_array (THREAD_ENTRY * thread_p, char *ptr, PL_SIGNATURE_ARRAY_TYPE * sig_array);

static char *stx_build_union_proc (THREAD_ENTRY * thread_p, char *tmp, UNION_PROC_NODE * ptr);
static char *stx_build_fetch_proc (THREAD_ENTRY * thread_p, char *tmp, FETCH_PROC_NODE * ptr);
static char *stx_build_buildlist_proc (THREAD_ENTRY * thread_p, char *tmp, BUILDLIST_PROC_NODE * ptr);
static char *stx_build_buildvalue_proc (THREAD_ENTRY * thread_p, char *tmp, BUILDVALUE_PROC_NODE * ptr);
static int stx_attach_agg_prog_image (THREAD_ENTRY * thread_p, int offset, AGGREGATE_TYPE * agg_list);
static char *stx_build_mergelist_proc (THREAD_ENTRY * thread_p, char *tmp, MERGELIST_PROC_NODE * ptr);
static char *stx_build_hashbuild_proc (THREAD_ENTRY * thread_p, char *ptr, HASHBUILD_PROC_NODE * node_p);
static char *stx_build_ls_merge_info (THREAD_ENTRY * thread_p, char *tmp, QFILE_LIST_MERGE_INFO * ptr);
static char *stx_build_update_class_info (THREAD_ENTRY * thread_p, char *tmp, UPDDEL_CLASS_INFO * ptr);
static char *stx_build_update_assignment (THREAD_ENTRY * thread_p, char *tmp, UPDATE_ASSIGNMENT * ptr);
static char *stx_build_update_proc (THREAD_ENTRY * thread_p, char *tmp, UPDATE_PROC_NODE * ptr);
static char *stx_restore_remote_dml_sink (THREAD_ENTRY * thread_p, char *ptr, REMOTE_DML_SINK * sink);
static char *stx_build_delete_proc (THREAD_ENTRY * thread_p, char *tmp, DELETE_PROC_NODE * ptr);
static char *stx_build_insert_proc (THREAD_ENTRY * thread_p, char *tmp, INSERT_PROC_NODE * ptr);
static DB_TYPE stx_value_type_of (const TP_DOMAIN * domain);
static void stx_plan_assignment (UPDATE_ASSIGNMENT * assign, DB_TYPE value_type);
static TP_VALUE_CONVERTER stx_plan_limit_converter (DB_TYPE type, const TP_DOMAIN * target);
static bool stx_plan_bound_conversion (THREAD_ENTRY * thread_p, COMP_EVAL_TERM * term, DB_TYPE source,
				       const TP_DOMAIN * target);
static void stx_plan_update_assignments (XASL_NODE * xasl, bool has_delete);
static int stx_plan_insert_assignments (THREAD_ENTRY * thread_p, XASL_NODE * xasl);
static char *stx_build_merge_proc (THREAD_ENTRY * thread_p, char *tmp, MERGE_PROC_NODE * ptr);
static char *stx_build_cte_proc (THREAD_ENTRY * thread_p, char *tmp, CTE_PROC_NODE * ptr);
static char *stx_build_outptr_list (THREAD_ENTRY * thread_p, char *tmp, OUTPTR_LIST * ptr);
static char *stx_build_selupd_list (THREAD_ENTRY * thread_p, char *tmp, SELUPD_LIST * ptr);
static char *stx_build_pred_expr (THREAD_ENTRY * thread_p, char *tmp, PRED_EXPR * ptr);
static char *stx_build_pred (THREAD_ENTRY * thread_p, char *tmp, PRED * ptr);
static char *stx_build_eval_term (THREAD_ENTRY * thread_p, char *tmp, EVAL_TERM * ptr);
static char *stx_build_comp_eval_term (THREAD_ENTRY * thread_p, char *tmp, COMP_EVAL_TERM * ptr);
static char *stx_build_alsm_eval_term (THREAD_ENTRY * thread_p, char *tmp, ALSM_EVAL_TERM * ptr);
static char *stx_build_like_eval_term (THREAD_ENTRY * thread_p, char *tmp, LIKE_EVAL_TERM * ptr);
static char *stx_build_rlike_eval_term (THREAD_ENTRY * thread_p, char *tmp, RLIKE_EVAL_TERM * ptr);
static char *stx_build_access_spec_type (THREAD_ENTRY * thread_p, char *tmp, ACCESS_SPEC_TYPE * ptr, void *arg);
static char *stx_build_indx_info (THREAD_ENTRY * thread_p, char *tmp, INDX_INFO * ptr);
static char *stx_build_key_info (THREAD_ENTRY * thread_p, char *tmp, KEY_INFO * ptr);
static char *stx_build_cls_spec_type (THREAD_ENTRY * thread_p, char *tmp, CLS_SPEC_TYPE * ptr);
static char *stx_build_list_spec_type (THREAD_ENTRY * thread_p, char *tmp, LIST_SPEC_TYPE * ptr);
static char *stx_build_showstmt_spec_type (THREAD_ENTRY * thread_p, char *ptr, SHOWSTMT_SPEC_TYPE * spec);
static char *stx_build_rlist_spec_type (THREAD_ENTRY * thread_p, char *ptr, REGUVAL_LIST_SPEC_TYPE * spec,
					OUTPTR_LIST * outptr_list);
static char *stx_build_set_spec_type (THREAD_ENTRY * thread_p, char *tmp, SET_SPEC_TYPE * ptr);
static char *stx_build_method_spec_type (THREAD_ENTRY * thread_p, char *tmp, METHOD_SPEC_TYPE * ptr);
static char *stx_build_dblink_spec_type (THREAD_ENTRY * thread_p, char *ptr, DBLINK_SPEC_TYPE * dblink_spec);
static char *stx_build_hash_probe_spec_type (THREAD_ENTRY * thread_p, char *ptr, HASH_PROBE_SPEC_TYPE * spec);
static char *stx_build_val_list (THREAD_ENTRY * thread_p, char *tmp, VAL_LIST * ptr);
#if defined(ENABLE_UNUSED_FUNCTION)
static char *stx_build_db_value_list (THREAD_ENTRY * thread_p, char *tmp, QPROC_DB_VALUE_LIST ptr);
#endif
static char *stx_build_regu_variable (THREAD_ENTRY * thread_p, char *tmp, REGU_VARIABLE * ptr);
static char *stx_unpack_regu_variable_value (THREAD_ENTRY * thread_p, char *tmp, REGU_VARIABLE * ptr);
static char *stx_build_attr_descr (THREAD_ENTRY * thread_p, char *tmp, ATTR_DESCR * ptr);
static char *stx_build_pos_descr (char *tmp, QFILE_TUPLE_VALUE_POSITION * ptr);
static char *stx_unpack_domain (THREAD_ENTRY * thread_p, char *ptr, TP_DOMAIN ** domain);
static char *stx_build_arith_type (THREAD_ENTRY * thread_p, char *tmp, ARITH_TYPE * ptr);
static char *stx_build_aggregate_type (THREAD_ENTRY * thread_p, char *tmp, AGGREGATE_TYPE * ptr);
static char *stx_build_function_type (THREAD_ENTRY * thread_p, char *tmp, FUNCTION_TYPE * ptr);
static char *stx_build_analytic_type (THREAD_ENTRY * thread_p, char *tmp, ANALYTIC_TYPE * ptr);
static char *stx_build_analytic_eval_type (THREAD_ENTRY * thread_p, char *tmp, ANALYTIC_EVAL_TYPE * ptr);
static char *stx_build_srlist_id (THREAD_ENTRY * thread_p, char *tmp, QFILE_SORTED_LIST_ID * ptr);
static char *stx_build_sort_list (THREAD_ENTRY * thread_p, char *tmp, SORT_LIST * ptr);
static char *stx_build_connectby_proc (THREAD_ENTRY * thread_p, char *tmp, CONNECTBY_PROC_NODE * ptr);
static char *stx_build_sq_cache (THREAD_ENTRY * thread_p, char *ptr, SQ_CACHE ** sq_cache_p);
static char *stx_build_memoize_key (THREAD_ENTRY * thread_p, char *ptr, SQ_KEY ** key_p);
static char *stx_build_sp_type (THREAD_ENTRY * thread_p, char *tmp, SP_TYPE * ptr);

static REGU_VALUE_LIST *stx_regu_value_list_alloc_and_init (THREAD_ENTRY * thread_p);
static REGU_VALUE_ITEM *stx_regu_value_item_alloc_and_init (THREAD_ENTRY * thread_p);
static char *stx_build_regu_value_list (THREAD_ENTRY * thread_p, char *ptr, REGU_VALUE_LIST * regu_value_list,
					TP_DOMAIN * domain);
static void stx_init_regu_variable (REGU_VARIABLE * regu);

static char *stx_build_regu_variable_list (THREAD_ENTRY * thread_p, char *ptr, REGU_VARIABLE_LIST * regu_var_list);

#if defined(ENABLE_UNUSED_FUNCTION)
static char *stx_unpack_char (char *tmp, char *ptr);
static char *stx_unpack_long (char *tmp, long *ptr);
#endif

static HASH_LOOKUP_INFO *stx_alloc_hash_lookup_info (THREAD_ENTRY * thread_p, XASL_NODE * xasl);
static int stx_register_hash_lookup (THREAD_ENTRY * thread_p, XASL_UNPACK_INFO * xasl_unpack_info,
				     ALSM_EVAL_TERM * alsm_eval_term);

/*
 * stx_map_stream_to_xasl_node_header () - Obtain xasl node header from xasl
 *					   stream.
 *
 * return	       : error code.
 * thread_p (in)       : thread entry.
 * xasl_header_p (out) : pointer to xasl node header.
 * xasl_stream (in)    : xasl stream.
 */
int
stx_map_stream_to_xasl_node_header (THREAD_ENTRY * thread_p, xasl_node_header * xasl_header_p, char *xasl_stream)
{
  int xasl_stream_header_size = 0, offset = 0;
  char *ptr = NULL;

  if (xasl_stream == NULL || xasl_header_p == NULL)
    {
      assert (0);
      return ER_FAILED;
    }
  (void) or_unpack_int (xasl_stream, &xasl_stream_header_size);
  offset = OR_INT_SIZE +	/* xasl stream header size */
    xasl_stream_header_size +	/* xasl stream header data */
    OR_INT_SIZE;		/* xasl stream body size */
  offset = xasl_stream_make_align (offset);
  ptr = xasl_stream + offset;
  OR_UNPACK_XASL_NODE_HEADER (ptr, xasl_header_p);
  return NO_ERROR;
}

/*
 * stx_map_stream_to_xasl () -
 *   return: if successful, return 0, otherwise non-zero error code
 *   xasl_tree(in)      : pointer to where to return the
 *                        root of the unpacked XASL tree
 *   use_xasl_clone(in) : true, if XASL clone is used
 *   xasl_stream(in)    : pointer to xasl stream
 *   xasl_stream_size(in)       : # of bytes in xasl_stream
 *   xasl_unpack_info_ptr(in)   : pointer to where to return the pack info
 *
 * Note: map the linear byte stream in disk representation to an XASL tree.
 *
 * Note: the caller is responsible for freeing the memory of
 * xasl_unpack_info_ptr. The free function is free_xasl_unpack_info().
 */
int
stx_map_stream_to_xasl (THREAD_ENTRY * thread_p, xasl_node ** xasl_tree, bool use_xasl_clone, char *xasl_stream,
			int xasl_stream_size, XASL_UNPACK_INFO ** xasl_unpack_info_ptr)
{
  XASL_NODE *xasl;
  char *p;
  int header_size;
  int offset;
  XASL_UNPACK_INFO *unpack_info_p = NULL;
  XASL_UNPACK_INFO *unpack_info_p_orig = thread_p->xasl_unpack_info_ptr;

  if (!xasl_tree || !xasl_stream || !xasl_unpack_info_ptr || xasl_stream_size <= 0)
    {
      return ER_QPROC_INVALID_XASLNODE;
    }

  /* a tree that is half built cannot be cleared: the constants in it would be lost. They are not refused either. */
  cubmem::no_refusal scope (SIZE_MAX);

  stx_set_xasl_errcode (thread_p, NO_ERROR);
  if (stx_init_xasl_unpack_info (thread_p, xasl_stream, xasl_stream_size) != NO_ERROR)
    {
#if defined (SERVER_MODE)
      set_xasl_unpack_info_ptr (thread_p, unpack_info_p_orig);
#endif /* SERVER_MODE */
      return stx_get_xasl_errcode (thread_p);
    }
  unpack_info_p = get_xasl_unpack_info_ptr (thread_p);
  unpack_info_p->use_xasl_clone = use_xasl_clone;
  unpack_info_p->track_allocated_bufers = 1;

  /* calculate offset to XASL tree in the stream buffer */
  p = or_unpack_int (xasl_stream, &header_size);
  offset = sizeof (int)		/* [size of header data] */
    + header_size		/* [header data] */
    + sizeof (int);		/* [size of body data] */
  offset = xasl_stream_make_align (offset);

  /* restore XASL tree from body data of the stream buffer */
  xasl = stx_restore_xasl_node (thread_p, xasl_stream + offset);
  if (xasl == NULL || stx_get_xasl_errcode (thread_p) != NO_ERROR)
    {
      /* CBRD-29142: a restore that failed inside a part the caller does not check, such as a string, fails the tree */
      xasl = NULL;
      goto end;
    }
  /* CBRD-27817: the compilation decides every domain; a plan that left one to the values is refused before any row
   * runs, never decided by the values at the row */
  if (unpack_info_p->n_undecided > 0)
    {
      assert (false);
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_DOMAIN_UNRESOLVED, 4, "load", "", unpack_info_p->n_undecided,
	      pr_type_name ((DB_TYPE) unpack_info_p->undecided_type));
      stx_set_xasl_errcode (thread_p, ER_QPROC_DOMAIN_UNRESOLVED);
      xasl = NULL;
      goto end;
    }

  /* set result */
  *xasl_tree = xasl;
  *xasl_unpack_info_ptr = get_xasl_unpack_info_ptr (thread_p);

  /* restore header data of new XASL format */
  p = or_unpack_int (p, &xasl->dbval_cnt);
  OID_SET_NULL (&xasl->creator_oid);
  xasl->n_oid_list = 0;
  xasl->class_oid_list = NULL;
  xasl->class_locks = NULL;
  xasl->tcard_list = NULL;
  xasl->stmt_flags = 0;
  xasl->n_write_oid_list = 0;
  xasl->write_class_oid_list = NULL;
  xasl->n_read_oid_list = 0;
  xasl->read_class_oid_list = NULL;
  xasl->px_executor = NULL;
  xasl->memoize_storage = NULL;
  xasl->nl_batch = NULL;
  xasl->nl_state = 0;
  xasl->nl_sq_batch = NULL;
  xasl->rtf_list = NULL;
  xasl->px_exchange = NULL;
  xasl->precomp_parent = NULL;
  xasl->executed_parallelism = 0;

  /* initialize the query in progress flag to FALSE.  Note that this flag is not packed/unpacked.  It is strictly a
   * server side flag. */
  xasl->query_in_progress = false;
end:
  /* the visited-pointer blocks live in the unpack info: release them before the block itself */
  stx_free_visited_ptrs (thread_p, xasl != NULL);
  if (xasl == NULL)
    {
      free_xasl_unpack_info (thread_p, unpack_info_p);
#if !defined (SERVER_MODE)
      /* the stand-alone pointer is a global; a freed block must not stay behind it */
      set_xasl_unpack_info_ptr (thread_p, NULL);
#endif
    }
#if defined(SERVER_MODE)
  set_xasl_unpack_info_ptr (thread_p, unpack_info_p_orig);
#endif /* SERVER_MODE */

  return stx_get_xasl_errcode (thread_p);
}

/*
 * stx_map_stream_to_filter_pred () -
 *   return: if successful, return 0, otherwise non-zero error code
 *   pred(in): pointer to where to return the root of the unpacked
 *             filter predicate tree
 *   pred_stream(in): pointer to predicate stream
 *   pred_stream_size(in): # of bytes in predicate stream
 *   pred_unpack_info_ptr(in): pointer to where to return the pack info
 *
 * Note: map the linear byte stream in disk representation to an predicate
 *       with context. The caller is responsible for freeing the memory of
 *       (*pred)->unpack_info by calling free_xasl_unpack_info().
 *       *pred is private_alloced separatedly of (*pred)->unpack_info and
 *       needs to be freed after it
 */
int
stx_map_stream_to_filter_pred (THREAD_ENTRY * thread_p, pred_expr_with_context ** pred, char *pred_stream,
			       int pred_stream_size)
{
  PRED_EXPR_WITH_CONTEXT *pwc = NULL;
  char *p = NULL;
  int header_size;
  int offset;
  XASL_UNPACK_INFO *unpack_info_p = NULL;
  XASL_UNPACK_INFO *unpack_info_p_orig = thread_p->xasl_unpack_info_ptr;

  if (!pred || !pred_stream || pred_stream_size <= 0)
    {
      return ER_QPROC_INVALID_XASLNODE;
    }

  stx_set_xasl_errcode (thread_p, NO_ERROR);
  if (stx_init_xasl_unpack_info (thread_p, pred_stream, pred_stream_size) != NO_ERROR)
    {
#if defined (SERVER_MODE)
      set_xasl_unpack_info_ptr (thread_p, unpack_info_p_orig);
#endif /* SERVER_MODE */
      return stx_get_xasl_errcode (thread_p);
    }
  unpack_info_p = get_xasl_unpack_info_ptr (thread_p);
  unpack_info_p->use_xasl_clone = true;
  unpack_info_p->track_allocated_bufers = 1;
  unpack_info_p->index_stream = true;

  /* calculate offset to filter predicate in the stream buffer */
  p = or_unpack_int (pred_stream, &header_size);
  offset = sizeof (int)		/* [size of header data] */
    + header_size		/* [header data] */
    + sizeof (int);		/* [size of body data] */
  offset = xasl_stream_make_align (offset);

  /* restore XASL tree from body data of the stream buffer */
  pwc = stx_restore_filter_pred_node (thread_p, pred_stream + offset);
  if (pwc == NULL || stx_get_xasl_errcode (thread_p) != NO_ERROR)
    {
      /* CBRD-29142: a restore that failed inside a part the caller does not check, such as a string, fails the tree */
      pwc = NULL;
      goto end;
    }

  /* set result */
  pwc->unpack_info = unpack_info_p;
  *pred = pwc;

end:
  /* the visited-pointer blocks live in the unpack info: release them before the block itself */
  stx_free_visited_ptrs (thread_p, pwc != NULL);
  if (pwc == NULL)
    {
      free_xasl_unpack_info (thread_p, unpack_info_p);
#if !defined (SERVER_MODE)
      /* the stand-alone pointer is a global; a freed block must not stay behind it */
      set_xasl_unpack_info_ptr (thread_p, NULL);
#endif
    }
#if defined(SERVER_MODE)
  set_xasl_unpack_info_ptr (thread_p, unpack_info_p_orig);
#endif /* SERVER_MODE */

  return stx_get_xasl_errcode (thread_p);
}

/*
 * stx_map_stream_to_func_pred () -
 *   return: if successful, return 0, otherwise non-zero error code
 *   xasl(in)      : pointer to where to return the unpacked FUNC_PRED
 *   xasl_stream(in)    : pointer to xasl stream
 *   xasl_stream_size(in)       : # of bytes in xasl_stream
 *   xasl_unpack_info_ptr(in)   : pointer to where to return the pack info
 */
int
stx_map_stream_to_func_pred (THREAD_ENTRY * thread_p, func_pred ** xasl, char *xasl_stream, int xasl_stream_size,
			     XASL_UNPACK_INFO ** xasl_unpack_info_ptr)
{
  FUNC_PRED *p_xasl = NULL;
  char *p = NULL;
  int header_size;
  int offset;
  XASL_UNPACK_INFO *unpack_info_p = NULL;
  XASL_UNPACK_INFO *unpack_info_p_orig = thread_p->xasl_unpack_info_ptr;

  if (!xasl || !xasl_stream || !xasl_unpack_info_ptr || xasl_stream_size <= 0)
    {
      return ER_QPROC_INVALID_XASLNODE;
    }

  stx_set_xasl_errcode (thread_p, NO_ERROR);
  if (stx_init_xasl_unpack_info (thread_p, xasl_stream, xasl_stream_size) != NO_ERROR)
    {
#if defined (SERVER_MODE)
      set_xasl_unpack_info_ptr (thread_p, unpack_info_p_orig);
#endif /* SERVER_MODE */
      return stx_get_xasl_errcode (thread_p);
    }
  unpack_info_p = get_xasl_unpack_info_ptr (thread_p);
  unpack_info_p->use_xasl_clone = false;
  unpack_info_p->track_allocated_bufers = 1;
  unpack_info_p->index_stream = true;

  /* calculate offset to expr XASL in the stream buffer */
  p = or_unpack_int (xasl_stream, &header_size);
  offset = sizeof (int)		/* [size of header data] */
    + header_size		/* [header data] */
    + sizeof (int);		/* [size of body data] */
  offset = xasl_stream_make_align (offset);

  /* restore XASL tree from body data of the stream buffer */
  p_xasl = stx_restore_func_pred (thread_p, xasl_stream + offset);
  if (p_xasl == NULL || stx_get_xasl_errcode (thread_p) != NO_ERROR)
    {
      /* CBRD-29142: a restore that failed inside a part the caller does not check, such as a string, fails the tree */
      p_xasl = NULL;
      goto end;
    }

  /* set result */
  *xasl = p_xasl;
  *xasl_unpack_info_ptr = unpack_info_p;

end:
  /* the visited-pointer blocks live in the unpack info: release them before the block itself */
  stx_free_visited_ptrs (thread_p, p_xasl != NULL);
  if (p_xasl == NULL)
    {
      free_xasl_unpack_info (thread_p, unpack_info_p);
#if !defined (SERVER_MODE)
      /* the stand-alone pointer is a global; a freed block must not stay behind it */
      set_xasl_unpack_info_ptr (thread_p, NULL);
#endif
    }
#if defined(SERVER_MODE)
  set_xasl_unpack_info_ptr (thread_p, unpack_info_p_orig);
#endif /* SERVER_MODE */

  return stx_get_xasl_errcode (thread_p);
}

/*
 * stx_restore_func_postfix () -
 *   return: if successful, return the offset of position
 *           in disk object where the node is stored, otherwise
 *           return ER_FAILED and error code is set to xasl_errcode.
 *   ptr(in): pointer to an XASL tree node whose type is return type
 *
 * Note: store the XASL tree node pointed by 'ptr' into disk
 * object with the help of stx_build_func_postfix to process
 * the members of the node.
 */

static AGGREGATE_TYPE *
stx_restore_aggregate_type (THREAD_ENTRY * thread_p, char *ptr)
{
  AGGREGATE_TYPE *aggregate;

  if (ptr == NULL)
    {
      return NULL;
    }

  if (!stx_check_stream_range (thread_p, ptr, OR_INT_SIZE))
    {
      return NULL;
    }

  aggregate = (AGGREGATE_TYPE *) stx_get_struct_visited_ptr (thread_p, ptr);
  if (aggregate != NULL)
    {
      return aggregate;
    }

  aggregate = (AGGREGATE_TYPE *) stx_alloc_struct (thread_p, sizeof (*aggregate));
  if (aggregate == NULL)
    {
      stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
      return NULL;
    }

  if (stx_mark_struct_visited (thread_p, ptr, aggregate) == ER_FAILED
      || stx_build_aggregate_type (thread_p, ptr, aggregate) == NULL)
    {
      return NULL;
    }

  return aggregate;
}

static SP_TYPE *
stx_restore_sp_type (THREAD_ENTRY * thread_p, char *ptr)
{
  SP_TYPE *sp;

  if (ptr == NULL)
    {
      return NULL;
    }

  if (!stx_check_stream_range (thread_p, ptr, OR_INT_SIZE))
    {
      return NULL;
    }

  sp = (SP_TYPE *) stx_get_struct_visited_ptr (thread_p, ptr);
  if (sp != NULL)
    {
      return sp;
    }

  sp = (SP_TYPE *) stx_alloc_struct (thread_p, sizeof (*sp));
  if (sp == NULL)
    {
      stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
      return NULL;
    }

  if (stx_mark_struct_visited (thread_p, ptr, sp) == ER_FAILED || stx_build_sp_type (thread_p, ptr, sp) == NULL)
    {
      return NULL;
    }

  return sp;
}

static FUNCTION_TYPE *
stx_restore_function_type (THREAD_ENTRY * thread_p, char *ptr)
{
  FUNCTION_TYPE *function;

  if (ptr == NULL)
    {
      return NULL;
    }

  if (!stx_check_stream_range (thread_p, ptr, OR_INT_SIZE))
    {
      return NULL;
    }

  function = (FUNCTION_TYPE *) stx_get_struct_visited_ptr (thread_p, ptr);
  if (function != NULL)
    {
      return function;
    }

  function = (FUNCTION_TYPE *) stx_alloc_struct (thread_p, sizeof (*function));
  if (function == NULL)
    {
      stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
      return NULL;
    }

  if (stx_mark_struct_visited (thread_p, ptr, function) == ER_FAILED
      || stx_build_function_type (thread_p, ptr, function) == NULL)
    {
      return NULL;
    }

  return function;
}

static ANALYTIC_TYPE *
stx_restore_analytic_type (THREAD_ENTRY * thread_p, char *ptr)
{
  ANALYTIC_TYPE *analytic;

  if (ptr == NULL)
    {
      return NULL;
    }

  if (!stx_check_stream_range (thread_p, ptr, OR_INT_SIZE))
    {
      return NULL;
    }

  analytic = (ANALYTIC_TYPE *) stx_get_struct_visited_ptr (thread_p, ptr);
  if (analytic != NULL)
    {
      return analytic;
    }

  analytic = (ANALYTIC_TYPE *) stx_alloc_struct (thread_p, sizeof (*analytic));
  if (analytic == NULL)
    {
      stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
      return NULL;
    }

  if (stx_mark_struct_visited (thread_p, ptr, analytic) == ER_FAILED
      || stx_build_analytic_type (thread_p, ptr, analytic) == NULL)
    {
      return NULL;
    }

  analytic->init ();

  return analytic;
}

static ANALYTIC_EVAL_TYPE *
stx_restore_analytic_eval_type (THREAD_ENTRY * thread_p, char *ptr)
{
  ANALYTIC_EVAL_TYPE *analytic_eval;

  if (ptr == NULL)
    {
      return NULL;
    }

  if (!stx_check_stream_range (thread_p, ptr, OR_INT_SIZE))
    {
      return NULL;
    }

  analytic_eval = (ANALYTIC_EVAL_TYPE *) stx_get_struct_visited_ptr (thread_p, ptr);
  if (analytic_eval != NULL)
    {
      return analytic_eval;
    }

  analytic_eval = (ANALYTIC_EVAL_TYPE *) stx_alloc_struct (thread_p, sizeof (*analytic_eval));
  if (analytic_eval == NULL)
    {
      stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
      return NULL;
    }

  if (stx_mark_struct_visited (thread_p, ptr, analytic_eval) == ER_FAILED
      || stx_build_analytic_eval_type (thread_p, ptr, analytic_eval) == NULL)
    {
      return NULL;
    }

  return analytic_eval;
}

static QFILE_SORTED_LIST_ID *
stx_restore_srlist_id (THREAD_ENTRY * thread_p, char *ptr)
{
  QFILE_SORTED_LIST_ID *sort_list_id;

  if (ptr == NULL)
    {
      return NULL;
    }

  if (!stx_check_stream_range (thread_p, ptr, OR_INT_SIZE))
    {
      return NULL;
    }

  sort_list_id = (QFILE_SORTED_LIST_ID *) stx_get_struct_visited_ptr (thread_p, ptr);
  if (sort_list_id != NULL)
    {
      return sort_list_id;
    }

  sort_list_id = (QFILE_SORTED_LIST_ID *) stx_alloc_struct (thread_p, sizeof (*sort_list_id));
  if (sort_list_id == NULL)
    {
      stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
      return NULL;
    }

  if (stx_mark_struct_visited (thread_p, ptr, sort_list_id) == ER_FAILED
      || stx_build_srlist_id (thread_p, ptr, sort_list_id) == NULL)
    {
      return NULL;
    }

  return sort_list_id;
}

static ARITH_TYPE *
stx_restore_arith_type (THREAD_ENTRY * thread_p, char *ptr)
{
  ARITH_TYPE *arithmetic;

  if (ptr == NULL)
    {
      return NULL;
    }

  if (!stx_check_stream_range (thread_p, ptr, OR_INT_SIZE))
    {
      return NULL;
    }

  arithmetic = (ARITH_TYPE *) stx_get_struct_visited_ptr (thread_p, ptr);
  if (arithmetic != NULL)
    {
      return arithmetic;
    }

  arithmetic = (ARITH_TYPE *) stx_alloc_struct (thread_p, sizeof (*arithmetic));
  if (arithmetic == NULL)
    {
      stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
      return NULL;
    }

  if (stx_mark_struct_visited (thread_p, ptr, arithmetic) == ER_FAILED
      || stx_build_arith_type (thread_p, ptr, arithmetic) == NULL)
    {
      return NULL;
    }

  return arithmetic;
}

static INDX_INFO *
stx_restore_indx_info (THREAD_ENTRY * thread_p, char *ptr)
{
  INDX_INFO *indx_info;

  if (ptr == NULL)
    {
      return NULL;
    }

  if (!stx_check_stream_range (thread_p, ptr, OR_INT_SIZE))
    {
      return NULL;
    }

  indx_info = (INDX_INFO *) stx_get_struct_visited_ptr (thread_p, ptr);
  if (indx_info != NULL)
    {
      return indx_info;
    }

  indx_info = (INDX_INFO *) stx_alloc_struct (thread_p, sizeof (*indx_info));
  if (indx_info == NULL)
    {
      stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
      return NULL;
    }

  if (stx_mark_struct_visited (thread_p, ptr, indx_info) == ER_FAILED
      || stx_build_indx_info (thread_p, ptr, indx_info) == NULL)
    {
      return NULL;
    }

  return indx_info;
}

static OUTPTR_LIST *
stx_restore_outptr_list (THREAD_ENTRY * thread_p, char *ptr)
{
  OUTPTR_LIST *outptr_list;

  if (ptr == NULL)
    {
      return NULL;
    }

  if (!stx_check_stream_range (thread_p, ptr, OR_INT_SIZE))
    {
      return NULL;
    }

  outptr_list = (OUTPTR_LIST *) stx_get_struct_visited_ptr (thread_p, ptr);
  if (outptr_list != NULL)
    {
      return outptr_list;
    }

  outptr_list = (OUTPTR_LIST *) stx_alloc_struct (thread_p, sizeof (*outptr_list));
  if (outptr_list == NULL)
    {
      stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
      return NULL;
    }

  if (stx_mark_struct_visited (thread_p, ptr, outptr_list) == ER_FAILED
      || stx_build_outptr_list (thread_p, ptr, outptr_list) == NULL)
    {
      return NULL;
    }

  return outptr_list;
}

static SELUPD_LIST *
stx_restore_selupd_list (THREAD_ENTRY * thread_p, char *ptr)
{
  SELUPD_LIST *selupd_list;

  if (ptr == NULL)
    {
      return NULL;
    }

  if (!stx_check_stream_range (thread_p, ptr, OR_INT_SIZE))
    {
      return NULL;
    }

  selupd_list = (SELUPD_LIST *) stx_get_struct_visited_ptr (thread_p, ptr);
  if (selupd_list != NULL)
    {
      return selupd_list;
    }

  selupd_list = (SELUPD_LIST *) stx_alloc_struct (thread_p, sizeof (*selupd_list));
  if (selupd_list == NULL)
    {
      stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
      return NULL;
    }

  if (stx_mark_struct_visited (thread_p, ptr, selupd_list) == ER_FAILED
      || stx_build_selupd_list (thread_p, ptr, selupd_list) == NULL)
    {
      return NULL;
    }

  return selupd_list;
}

static PRED_EXPR *
stx_restore_pred_expr (THREAD_ENTRY * thread_p, char *ptr)
{
  PRED_EXPR *pred_expr;

  if (ptr == NULL)
    {
      return NULL;
    }

  if (!stx_check_stream_range (thread_p, ptr, OR_INT_SIZE))
    {
      return NULL;
    }

  pred_expr = (PRED_EXPR *) stx_get_struct_visited_ptr (thread_p, ptr);
  if (pred_expr != NULL)
    {
      return pred_expr;
    }

  pred_expr = (PRED_EXPR *) stx_alloc_struct (thread_p, sizeof (*pred_expr));
  if (pred_expr == NULL)
    {
      stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
      return NULL;
    }

  if (stx_mark_struct_visited (thread_p, ptr, pred_expr) == ER_FAILED
      || stx_build_pred_expr (thread_p, ptr, pred_expr) == NULL)
    {
      return NULL;
    }

  return pred_expr;
}

static REGU_VARIABLE *
stx_restore_regu_variable (THREAD_ENTRY * thread_p, char *ptr)
{
  REGU_VARIABLE *regu_var;

  if (ptr == NULL)
    {
      return NULL;
    }

  if (!stx_check_stream_range (thread_p, ptr, OR_INT_SIZE))
    {
      return NULL;
    }

  regu_var = (REGU_VARIABLE *) stx_get_struct_visited_ptr (thread_p, ptr);
  if (regu_var != NULL)
    {
      return regu_var;
    }

  regu_var = (REGU_VARIABLE *) stx_alloc_struct (thread_p, sizeof (*regu_var));
  if (regu_var == NULL)
    {
      stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
      return NULL;
    }

  if (stx_mark_struct_visited (thread_p, ptr, regu_var) == ER_FAILED
      || stx_build_regu_variable (thread_p, ptr, regu_var) == NULL)
    {
      return NULL;
    }

  return regu_var;
}

static SORT_LIST *
stx_restore_sort_list (THREAD_ENTRY * thread_p, char *ptr)
{
  SORT_LIST *sort_list;

  if (ptr == NULL)
    {
      return NULL;
    }

  if (!stx_check_stream_range (thread_p, ptr, OR_INT_SIZE))
    {
      return NULL;
    }

  sort_list = (SORT_LIST *) stx_get_struct_visited_ptr (thread_p, ptr);
  if (sort_list != NULL)
    {
      return sort_list;
    }

  sort_list = (SORT_LIST *) stx_alloc_struct (thread_p, sizeof (*sort_list));
  if (sort_list == NULL)
    {
      stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
      return NULL;
    }

  if (stx_mark_struct_visited (thread_p, ptr, sort_list) == ER_FAILED
      || stx_build_sort_list (thread_p, ptr, sort_list) == NULL)
    {
      return NULL;
    }

  return sort_list;
}

static VAL_LIST *
stx_restore_val_list (THREAD_ENTRY * thread_p, char *ptr)
{
  VAL_LIST *val_list;

  if (ptr == NULL)
    {
      return NULL;
    }

  if (!stx_check_stream_range (thread_p, ptr, OR_INT_SIZE))
    {
      return NULL;
    }

  val_list = (VAL_LIST *) stx_get_struct_visited_ptr (thread_p, ptr);
  if (val_list != NULL)
    {
      return val_list;
    }

  val_list = (VAL_LIST *) stx_alloc_struct (thread_p, sizeof (*val_list));
  if (val_list == NULL)
    {
      stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
      return NULL;
    }

  if (stx_mark_struct_visited (thread_p, ptr, val_list) == ER_FAILED
      || stx_build_val_list (thread_p, ptr, val_list) == NULL)
    {
      return NULL;
    }

  return val_list;
}

static DB_VALUE *
stx_restore_db_value (THREAD_ENTRY * thread_p, char *ptr)
{
  DB_VALUE *value;

  if (ptr == NULL)
    {
      return NULL;
    }

  if (!stx_check_stream_range (thread_p, ptr, OR_INT_SIZE))
    {
      return NULL;
    }

  value = (DB_VALUE *) stx_get_struct_visited_ptr (thread_p, ptr);
  if (value != NULL)
    {
      return value;
    }

  value = (DB_VALUE *) stx_alloc_struct (thread_p, sizeof (*value));
  if (value == NULL)
    {
      stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
      return NULL;
    }

  if (stx_mark_struct_visited (thread_p, ptr, value) == ER_FAILED || stx_build_db_value (thread_p, ptr, value) == NULL)
    {
      return NULL;
    }

  return value;
}

#if defined(ENABLE_UNUSED_FUNCTION)
static QPROC_DB_VALUE_LIST
stx_restore_db_value_list (THREAD_ENTRY * thread_p, char *ptr)
{
  QPROC_DB_VALUE_LIST value_list;

  if (ptr == NULL)
    {
      return NULL;
    }

  if (!stx_check_stream_range (thread_p, ptr, OR_INT_SIZE))
    {
      return NULL;
    }

  value_list = (QPROC_DB_VALUE_LIST) stx_get_struct_visited_ptr (thread_p, ptr);
  if (value_list != NULL)
    {
      return value_list;
    }

  value_list = (QPROC_DB_VALUE_LIST) stx_alloc_struct (thread_p, sizeof (*value_list));
  if (value_list == NULL)
    {
      stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
      return NULL;
    }

  if (stx_mark_struct_visited (thread_p, ptr, value_list) == ER_FAILED
      || stx_build_db_value_list (thread_p, ptr, value_list) == NULL)
    {
      return NULL;
    }

  return value_list;
}
#endif

static XASL_NODE *
stx_restore_xasl_node (THREAD_ENTRY * thread_p, char *ptr)
{
  XASL_NODE *xasl;

  if (ptr == NULL)
    {
      return NULL;
    }

  if (!stx_check_stream_range (thread_p, ptr, OR_INT_SIZE))
    {
      return NULL;
    }

  xasl = (XASL_NODE *) stx_get_struct_visited_ptr (thread_p, ptr);
  if (xasl != NULL)
    {
      return xasl;
    }

  xasl = (XASL_NODE *) stx_alloc_struct (thread_p, sizeof (*xasl));
  if (xasl == NULL)
    {
      stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
      return NULL;
    }

  if (stx_mark_struct_visited (thread_p, ptr, xasl) == ER_FAILED || stx_build_xasl_node (thread_p, ptr, xasl) == NULL)
    {
      return NULL;
    }

  return xasl;
}

/*
 * stx_restore_filter_pred_node () -
 *   return: unpacked pred_expr_with_context
 *   thread_entry(in):
 *   ptr(in): pointer to stream
 *
 * Note: returned pred is private_alloced and should be freed separately after
 *       pred->unpack_info.
 */
static PRED_EXPR_WITH_CONTEXT *
stx_restore_filter_pred_node (THREAD_ENTRY * thread_p, char *ptr)
{
  PRED_EXPR_WITH_CONTEXT *pred = NULL;

  if (ptr == NULL)
    {
      return NULL;
    }

  if (!stx_check_stream_range (thread_p, ptr, OR_INT_SIZE))
    {
      return NULL;
    }

  pred = (PRED_EXPR_WITH_CONTEXT *) db_private_alloc (thread_p, sizeof (*pred));
  if (pred == NULL)
    {
      stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
      return NULL;
    }

  if (stx_build_filter_pred_node (thread_p, ptr, pred) == NULL || stx_get_xasl_errcode (thread_p) != NO_ERROR)
    {
      db_private_free_and_init (thread_p, pred);
      return NULL;
    }

  return pred;
}

static FUNC_PRED *
stx_restore_func_pred (THREAD_ENTRY * thread_p, char *ptr)
{
  FUNC_PRED *func_pred = NULL;

  if (ptr == NULL)
    {
      return NULL;
    }

  if (!stx_check_stream_range (thread_p, ptr, OR_INT_SIZE))
    {
      return NULL;
    }

  func_pred = (FUNC_PRED *) stx_get_struct_visited_ptr (thread_p, ptr);
  if (func_pred != NULL)
    {
      return func_pred;
    }

  func_pred = (FUNC_PRED *) stx_alloc_struct (thread_p, sizeof (*func_pred));
  if (func_pred == NULL)
    {
      stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
      return NULL;
    }

  if (stx_mark_struct_visited (thread_p, ptr, func_pred) == ER_FAILED
      || stx_build_func_pred (thread_p, ptr, func_pred) == NULL)
    {
      return NULL;
    }

  return func_pred;
}

static HEAP_CACHE_ATTRINFO *
stx_restore_cache_attrinfo (THREAD_ENTRY * thread_p, char *ptr)
{
  HEAP_CACHE_ATTRINFO *cache_attrinfo;

  if (ptr == NULL)
    {
      return NULL;
    }

  if (!stx_check_stream_range (thread_p, ptr, OR_INT_SIZE))
    {
      return NULL;
    }

  cache_attrinfo = (HEAP_CACHE_ATTRINFO *) stx_get_struct_visited_ptr (thread_p, ptr);
  if (cache_attrinfo != NULL)
    {
      return cache_attrinfo;
    }

  cache_attrinfo = (HEAP_CACHE_ATTRINFO *) stx_alloc_struct (thread_p, sizeof (*cache_attrinfo));
  if (cache_attrinfo == NULL)
    {
      stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
      return NULL;
    }

  if (stx_mark_struct_visited (thread_p, ptr, cache_attrinfo) == ER_FAILED || stx_build_cache_attrinfo (ptr) == NULL)
    {
      return NULL;
    }

  return cache_attrinfo;
}

#if 0
/* there are currently no pointers to these type of structures in xasl
 * so there is no need to have a separate restore function.
 */

static MERGELIST_PROC_NODE *
stx_restore_merge_list_info (char *ptr)
{
  MERGELIST_PROC_NODE *merge_list_info;

  if (ptr == NULL)
    {
      return NULL;
    }

  merge_list_info = stx_get_struct_visited_ptr (thread_p, ptr);
  if (merge_list_info != NULL)
    {
      return merge_list_info;
    }

  merge_list_info = (MERGELIST_PROC_NODE *) stx_alloc_struct (sizeof (*merge_list_info));
  if (merge_list_info == NULL)
    {
      stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
      return NULL;
    }

  if (stx_mark_struct_visited (ptr, merge_list_info) == ER_FAILED
      || stx_build_merge_list_info (ptr, merge_list_info) == NULL)
    {
      return NULL;
    }

  return merge_list_info;
}

static QFILE_LIST_MERGE_INFO *
stx_restore_ls_merge_info (char *ptr)
{
  QFILE_LIST_MERGE_INFO *list_merge_info;

  if (ptr == NULL)
    {
      return NULL;
    }

  list_merge_info = stx_get_struct_visited_ptr (thread_p, ptr);
  if (list_merge_info != NULL)
    {
      return list_merge_info;
    }

  list_merge_info = (QFILE_LIST_MERGE_INFO *) stx_alloc_struct (sizeof (*list_merge_info));
  if (list_merge_info == NULL)
    {
      stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
      return NULL;
    }

  if (stx_mark_struct_visited (ptr, list_merge_info) == ER_FAILED
      || stx_build_ls_merge_info (ptr, list_merge_info) == NULL)
    {
      return NULL;
    }

  return list_merge_info;
}

static UPDATE_PROC_NODE *
stx_restore_update_info (char *ptr)
{
  UPDATE_PROC_NODE *update_info;

  if (ptr == NULL)
    {
      return NULL;
    }

  update_info = stx_get_struct_visited_ptr (thread_p, ptr);
  if (update_info != NULL)
    {
      return update_info;
    }

  update_info = (UPDATE_PROC_NODE *) stx_alloc_struct (sizeof (*update_info));
  if (update_info == NULL)
    {
      stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
      return NULL;
    }

  if (stx_mark_struct_visited (ptr, update_info) == ER_FAILED || stx_build_update_info (ptr, update_info) == NULL)
    {
      return NULL;
    }

  return update_info;
}

static DELETE_PROC_NODE *
stx_restore_delete_info (char *ptr)
{
  DELETE_PROC_NODE *delete_info;

  if (ptr == NULL)
    {
      return NULL;
    }

  delete_info = stx_get_struct_visited_ptr (thread_p, ptr);
  if (delete_info != NULL)
    {
      return delete_info;
    }

  delete_info = (DELETE_PROC_NODE *) stx_alloc_struct (sizeof (*delete_info));
  if (delete_info == NULL)
    {
      stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
      return NULL;
    }

  if (stx_mark_struct_visited (ptr, delete_info) == ER_FAILED || stx_build_delete_info (ptr, delete_info) == NULL)
    {
      return NULL;
    }

  return delete_info;
}

static INSERT_PROC_NODE *
stx_restore_insert_info (char *ptr)
{
  INSERT_PROC_NODE *insert_info;

  if (ptr == NULL)
    {
      return NULL;
    }

  insert_info = stx_get_struct_visited_ptr (thread_p, ptr);
  if (insert_info != NULL)
    {
      return insert_info;
    }

  insert_info = (INSERT_PROC_NODE *) stx_alloc_struct (sizeof (*insert_info));
  if (insert_info == NULL)
    {
      stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
      return NULL;
    }

  if (stx_mark_struct_visited (ptr, insert_info) == ER_FAILED || stx_build_insert_info (ptr, insert_info) == NULL)
    {
      return NULL;
    }

  return insert_info;
}
#endif /* 0 */

static QFILE_LIST_ID *
stx_restore_list_id (THREAD_ENTRY * thread_p, char *ptr)
{
  QFILE_LIST_ID *list_id;

  if (ptr == NULL)
    {
      return NULL;
    }

  if (!stx_check_stream_range (thread_p, ptr, OR_INT_SIZE))
    {
      return NULL;
    }

  list_id = (QFILE_LIST_ID *) stx_get_struct_visited_ptr (thread_p, ptr);
  if (list_id != NULL)
    {
      return list_id;
    }

  list_id = (QFILE_LIST_ID *) stx_alloc_struct (thread_p, sizeof (QFILE_LIST_ID));
  if (list_id == NULL)
    {
      stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
      return NULL;
    }
  if (stx_mark_struct_visited (thread_p, ptr, list_id) == ER_FAILED
      || stx_build_list_id (thread_p, ptr, list_id) == NULL)
    {
      return NULL;
    }

  return list_id;
}

/*
 * stx_restore_pl_sig () -
 *
 */
static void
stx_free_pl_sig (void *sig)
{
  delete (PL_SIGNATURE_TYPE *) sig;
}

static void
stx_free_pl_sig_array (void *sig_array)
{
  delete (PL_SIGNATURE_ARRAY_TYPE *) sig_array;
}

static PL_SIGNATURE_TYPE *
stx_restore_pl_sig (THREAD_ENTRY * thread_p, char *ptr)
{
  PL_SIGNATURE_TYPE *sig = NULL;

  if (ptr == NULL)
    {
      return NULL;
    }

  if (!stx_check_stream_range (thread_p, ptr, OR_INT_SIZE))
    {
      return NULL;
    }

  sig = (PL_SIGNATURE_TYPE *) stx_get_struct_visited_ptr (thread_p, ptr);
  if (sig != NULL)
    {
      return sig;
    }

#if defined(MMON_DEBUG_LEVEL)
  sig = new PL_SIGNATURE_TYPE;
#else
  sig = new (std::nothrow) PL_SIGNATURE_TYPE;
#endif

  if (sig == NULL)
    {
      stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
      return NULL;
    }
  sig->is_disposable = !get_xasl_unpack_info_ptr (thread_p)->use_xasl_clone;

  if (stx_own_part (thread_p, sig, stx_free_pl_sig) != NO_ERROR
      || stx_mark_struct_visited (thread_p, ptr, sig) == ER_FAILED || stx_build_pl_sig (thread_p, ptr, sig) == NULL)
    {
      return NULL;
    }

  return sig;
}

/*
 * stx_restore_pl_sig_array () -
 *
 */
static PL_SIGNATURE_ARRAY_TYPE *
stx_restore_pl_sig_array (THREAD_ENTRY * thread_p, char *ptr)
{
  PL_SIGNATURE_ARRAY_TYPE *sig_array = NULL;

  if (ptr == NULL)
    {
      return NULL;
    }

  if (!stx_check_stream_range (thread_p, ptr, OR_INT_SIZE))
    {
      return NULL;
    }

  sig_array = (PL_SIGNATURE_ARRAY_TYPE *) stx_get_struct_visited_ptr (thread_p, ptr);
  if (sig_array != NULL)
    {
      return sig_array;
    }

#if defined(MMON_DEBUG_LEVEL)
  sig_array = new PL_SIGNATURE_ARRAY_TYPE;
#else
  sig_array = new (std::nothrow) PL_SIGNATURE_ARRAY_TYPE;
#endif

  if (sig_array == NULL)
    {
      stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
      return NULL;
    }
  sig_array->is_disposable = !get_xasl_unpack_info_ptr (thread_p)->use_xasl_clone;

  if (stx_own_part (thread_p, sig_array, stx_free_pl_sig_array) != NO_ERROR
      || stx_mark_struct_visited (thread_p, ptr, sig_array) == ER_FAILED
      || stx_build_pl_sig_array (thread_p, ptr, sig_array) == NULL)
    {
      return NULL;
    }

  return sig_array;
}

static DB_VALUE **
stx_restore_db_value_array_extra (THREAD_ENTRY * thread_p, char *ptr, int nelements, int total_nelements)
{
  DB_VALUE **value_array;
  int *ints;
  int i;
  int offset;
  XASL_UNPACK_INFO *xasl_unpack_info = get_xasl_unpack_info_ptr (thread_p);

  if (!stx_check_stream_range (thread_p, ptr, (INT64) nelements * OR_INT_SIZE))
    {
      return NULL;
    }

  value_array = (DB_VALUE **) stx_alloc_struct (thread_p, sizeof (DB_VALUE *) * total_nelements);
  if (value_array == NULL)
    {
      stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
      return NULL;
    }
  ints = stx_restore_int_array (thread_p, ptr, nelements);
  if (ints == NULL)
    {
      return NULL;
    }

  for (i = 0; i < nelements; i++)
    {
      offset = ints[i];
      value_array[i] = stx_restore_db_value (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (value_array[i] == NULL)
	{
	  stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
	  return NULL;
	}
      assert (value_array[i]->need_clear == false);
    }

  for (; i < total_nelements; ++i)
    {
      value_array[i] = NULL;
    }
  return value_array;
}

static TP_DOMAIN **
stx_restore_domain_array (THREAD_ENTRY * thread_p, char *ptr, int nelements)
{
  int i;
  TP_DOMAIN **domains;

  if (!stx_check_stream_range (thread_p, ptr, (INT64) nelements * OR_INT_SIZE))
    {
      return NULL;
    }

  domains = (TP_DOMAIN **) stx_alloc_struct (thread_p, nelements * sizeof (TP_DOMAIN *));
  if (domains == NULL)
    {
      stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
      return NULL;
    }
  for (i = 0; i < nelements; ++i)
    {
      ptr = stx_unpack_domain (thread_p, ptr, &domains[i]);
    }

  return domains;
}

static int *
stx_restore_int_array (THREAD_ENTRY * thread_p, char *ptr, int nelements)
{
  int *int_array;
  int i;

  if (!stx_check_stream_range (thread_p, ptr, (INT64) nelements * OR_INT_SIZE))
    {
      return NULL;
    }

  int_array = (int *) stx_alloc_struct (thread_p, sizeof (int) * nelements);
  if (int_array == NULL)
    {
      stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
      return NULL;
    }
  for (i = 0; i < nelements; ++i)
    {
      ptr = or_unpack_int (ptr, &int_array[i]);
    }

  return int_array;
}

static HFID *
stx_restore_hfid_array (THREAD_ENTRY * thread_p, char *ptr, int nelements)
{
  HFID *hfid_array;
  int i;

  if (!stx_check_stream_range (thread_p, ptr, (INT64) nelements * OR_HFID_SIZE))
    {
      return NULL;
    }

  hfid_array = (HFID *) stx_alloc_struct (thread_p, sizeof (HFID) * nelements);
  if (hfid_array == NULL)
    {
      stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
      return NULL;
    }
  for (i = 0; i < nelements; ++i)
    {
      ptr = or_unpack_hfid (ptr, &hfid_array[i]);
    }

  return hfid_array;
}

static OID *
stx_restore_OID_array (THREAD_ENTRY * thread_p, char *ptr, int nelements)
{
  OID *oid_array;
  int i;

  if (!stx_check_stream_range (thread_p, ptr, (INT64) nelements * OR_OID_SIZE))
    {
      return NULL;
    }

  oid_array = (OID *) stx_alloc_struct (thread_p, sizeof (OID) * nelements);
  if (oid_array == NULL)
    {
      stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
      return NULL;
    }
  for (i = 0; i < nelements; i++)
    {
      ptr = or_unpack_oid (ptr, &oid_array[i]);
    }

  return oid_array;
}

static XASL_ID *
stx_restore_sub_xasl_id (THREAD_ENTRY * thread_p, char *ptr)
{
  int i, offset;
  XASL_ID *sub_xasl_id;

  if (ptr == NULL)
    {
      return NULL;
    }

  if (!stx_check_stream_range (thread_p, ptr, OR_INT_SIZE))
    {
      return NULL;
    }

  sub_xasl_id = (XASL_ID *) stx_get_struct_visited_ptr (thread_p, ptr);
  if (sub_xasl_id != NULL)
    {
      return sub_xasl_id;
    }

  sub_xasl_id = (XASL_ID *) stx_alloc_struct (thread_p, sizeof (XASL_ID));
  if (sub_xasl_id == NULL)
    {
      stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
      return NULL;
    }

  if (stx_mark_struct_visited (thread_p, ptr, sub_xasl_id) == ER_FAILED
      || stx_build_sub_xasl_id (thread_p, ptr, sub_xasl_id) == NULL)
    {
      return NULL;
    }

  return sub_xasl_id;
}

static KEY_VAL_RANGE *
stx_restore_key_val_array (THREAD_ENTRY * thread_p, char *ptr, int nelements)
{
  KEY_VAL_RANGE *key_val_array;
  int i;

  if (!stx_check_stream_range (thread_p, ptr, (INT64) nelements * 3 * OR_INT_SIZE))
    {
      return NULL;
    }

  key_val_array = (KEY_VAL_RANGE *) stx_alloc_struct (thread_p, sizeof (KEY_VAL_RANGE) * nelements);
  if (key_val_array == NULL)
    {
      stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
      return NULL;
    }
  for (i = 0; i < nelements; i++)
    {
      ptr = or_unpack_key_val_range (ptr, &key_val_array[i]);
      if (ptr == NULL)
	{
	  stx_set_xasl_errcode (thread_p, er_errid ());
	  (void) stx_own_db_value (thread_p, &key_val_array[i].key1);
	  return NULL;
	}
      if (stx_own_db_value (thread_p, &key_val_array[i].key1) != NO_ERROR)
	{
	  pr_clear_value (&key_val_array[i].key2);
	  return NULL;
	}
      if (stx_own_db_value (thread_p, &key_val_array[i].key2) != NO_ERROR)
	{
	  return NULL;
	}
    }

  return key_val_array;
}

#if defined(ENABLE_UNUSED_FUNCTION)
static char *
stx_restore_input_vals (THREAD_ENTRY * thread_p, char *ptr, int nelements)
{
  char *input_vals;

  input_vals = stx_alloc_struct (thread_p, nelements);
  if (input_vals == NULL)
    {
      stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
      return NULL;
    }
  memmove (input_vals, ptr, nelements);

  return input_vals;
}
#endif

/*
 * Restore the regu_variable_list as an array to avoid recursion in the server.
 * The array size is restored first, then the array.
 */
static REGU_VARIABLE_LIST
stx_restore_regu_variable_list (THREAD_ENTRY * thread_p, char *ptr)
{
  REGU_VARIABLE_LIST regu_var_list;
  int offset;
  int total;
  int i;
  char *ptr2;
  XASL_UNPACK_INFO *xasl_unpack_info = get_xasl_unpack_info_ptr (thread_p);

  if (!stx_check_stream_range (thread_p, ptr, OR_INT_SIZE))
    {
      return NULL;
    }

  regu_var_list = (REGU_VARIABLE_LIST) stx_get_struct_visited_ptr (thread_p, ptr);
  if (regu_var_list != NULL)
    {
      return regu_var_list;
    }

  ptr2 = or_unpack_int (ptr, &total);
  regu_var_list = (REGU_VARIABLE_LIST) stx_alloc_struct (thread_p, sizeof (struct regu_variable_list_node) * total);
  if (regu_var_list == NULL)
    {
      stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
      return NULL;
    }
  if (stx_mark_struct_visited (thread_p, ptr, regu_var_list) == ER_FAILED)
    {
      return NULL;
    }

  ptr = ptr2;
  for (i = 0; i < total; i++)
    {
      ptr = or_unpack_int (ptr, &offset);
      if (stx_build_regu_variable (thread_p, &xasl_unpack_info->packed_xasl[offset], &regu_var_list[i].value) == NULL)
	{
	  return NULL;
	}

      if (i < total - 1)
	{
	  regu_var_list[i].next = (struct regu_variable_list_node *) &regu_var_list[i + 1];
	}
      else
	{
	  regu_var_list[i].next = NULL;
	}
    }

  return regu_var_list;
}

static REGU_VARLIST_LIST
stx_restore_regu_varlist_list (THREAD_ENTRY * thread_p, char *ptr)
{
  REGU_VARLIST_LIST regu_var_list_list;
  int offset;
  int total;
  int i;
  char *ptr2;
  XASL_UNPACK_INFO *xasl_unpack_info = get_xasl_unpack_info_ptr (thread_p);

  if (!stx_check_stream_range (thread_p, ptr, OR_INT_SIZE))
    {
      return NULL;
    }

  regu_var_list_list = (REGU_VARLIST_LIST) stx_get_struct_visited_ptr (thread_p, ptr);
  if (regu_var_list_list != NULL)
    {
      return regu_var_list_list;
    }

  ptr2 = or_unpack_int (ptr, &total);
  regu_var_list_list = (REGU_VARLIST_LIST) stx_alloc_struct (thread_p, sizeof (struct regu_varlist_list_node) * total);
  if (regu_var_list_list == NULL)
    {
      stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
      return NULL;
    }
  if (stx_mark_struct_visited (thread_p, ptr, regu_var_list_list) == ER_FAILED)
    {
      return NULL;
    }

  ptr = ptr2;
  for (i = 0; i < total; i++)
    {
      ptr = or_unpack_int (ptr, &offset);
      regu_var_list_list[i].list = stx_restore_regu_variable_list (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (i < total - 1)
	{
	  regu_var_list_list[i].next = (REGU_VARLIST_LIST) (&regu_var_list_list[i + 1]);
	}
      else
	{
	  regu_var_list_list[i].next = NULL;
	}
    }

  return regu_var_list_list;
}

static KEY_RANGE *
stx_restore_key_range_array (THREAD_ENTRY * thread_p, char *ptr, int nelements)
{
  KEY_RANGE *key_range_array;
  int *ints;
  int i, j, offset;
  XASL_UNPACK_INFO *xasl_unpack_info = get_xasl_unpack_info_ptr (thread_p);

  if (!stx_check_stream_range (thread_p, ptr, (INT64) nelements * 3 * OR_INT_SIZE))
    {
      return NULL;
    }

  key_range_array = (KEY_RANGE *) stx_alloc_struct (thread_p, sizeof (KEY_RANGE) * nelements);
  if (key_range_array == NULL)
    {
      goto error;
    }

  ints = stx_restore_int_array (thread_p, ptr, 3 * nelements);
  if (ints == NULL)
    {
      return NULL;
    }

  for (i = 0, j = 0; i < nelements; i++, j++)
    {
      key_range_array[i].range = (RANGE) ints[j];

      offset = ints[++j];
      if (offset)
	{
	  key_range_array[i].key1 = stx_restore_regu_variable (thread_p, &xasl_unpack_info->packed_xasl[offset]);
	  if (key_range_array[i].key1 == NULL)
	    {
	      goto error;
	    }
	}
      else
	{
	  key_range_array[i].key1 = NULL;
	}

      offset = ints[++j];
      if (offset)
	{
	  key_range_array[i].key2 = stx_restore_regu_variable (thread_p, &xasl_unpack_info->packed_xasl[offset]);
	  if (key_range_array[i].key2 == NULL)
	    {
	      goto error;
	    }
	}
      else
	{
	  key_range_array[i].key2 = NULL;
	}
    }

  return key_range_array;

error:
  stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
  return NULL;
}

/*
 * Restore access spec type list as an array to avoid recursion in the server.
 * The array size is restored first, then the array.
 */
static ACCESS_SPEC_TYPE *
stx_restore_access_spec_type (THREAD_ENTRY * thread_p, char **ptr, void *arg)
{
  ACCESS_SPEC_TYPE *access_spec_type = NULL;
  int total, i;

  *ptr = or_unpack_int (*ptr, &total);
  if (total > 0)
    {
      access_spec_type = (ACCESS_SPEC_TYPE *) stx_alloc_struct (thread_p, sizeof (ACCESS_SPEC_TYPE) * total);
      if (access_spec_type == NULL)
	{
	  stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
	  return NULL;
	}
    }

  for (i = 0; i < total; i++)
    {
      *ptr = stx_build_access_spec_type (thread_p, *ptr, &access_spec_type[i], arg);
      if (*ptr == NULL)
	{
	  stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
	  return NULL;
	}
      if (i < total - 1)
	{
	  access_spec_type[i].next = (ACCESS_SPEC_TYPE *) (&access_spec_type[i + 1]);
	}
      else
	{
	  access_spec_type[i].next = NULL;
	}
    }

  return access_spec_type;
}

/* CBRD-27583: whether a domain fixes the type of its values and their collation */
static bool
stx_domain_is_fixed (const TP_DOMAIN * domain)
{
  return domain != NULL && TP_DOMAIN_TYPE (domain) != DB_TYPE_VARIABLE
    /* LEAVE takes the value's collation, ENFORCE leaves a non-string value as it is */
    && domain->collation_flag == TP_DOMAIN_COLL_NORMAL;
}

/*
 * stx_decide_compare () - CBRD-27583: the comparison of a value of each of two domains, as the type rule module
 *   picks it before any row - a pair implicit coercion refuses keeps its failing converter, which the row raises as
 *   tp_value_compare_with_error does (a constant fails only where a row compares it)
 *   return: NO_ERROR, or the error of the type rule module
 *   by_type(out): false for a side whose domain leaves its values' type or collation to the data (none, VARIABLE,
 *		   a collation LEAVE or ENFORCE); *decided is comparison method VALUES then, tp_value_compare_with_error on
 *		   the row's values (a NULL domain's comparison is VALUES by the type rule, NULL answering first)
 */
static int
stx_decide_compare (const TP_DOMAIN * const domain[2], DOMAIN_COMPARE * decided, bool * by_type)
{
  DOMAIN_COMPARE_KEY key[2];
  *by_type = true;
  for (int side = 0; side < 2 && *by_type; side++)
    {
      *by_type = stx_domain_is_fixed (domain[side]);
      if (*by_type)
	{
	  domain_compare_key_of (domain[side], &key[side]);
	}
    }
  if (!*by_type)
    {
      *decided = DOMAIN_COMPARE
      {
      };
      decided->method = DOMAIN_COMPARE_VALUES;
      decided->codeset_side = -1;
      return NO_ERROR;
    }
  const int error = domain_resolve_comparison (&key[0], &key[1], decided);
  if (error != NO_ERROR)
    {
      return error;
    }
  for (int side = 0; side < 2; side++)
    {
      if (decided->target[side] == NULL)
	{
	  /* a side compared as it is: its target is its own domain */
	  decided->target[side] = domain[side];
	}
    }
  domain_compare_set_operator_functions (decided);
  return NO_ERROR;
}

/*
 * stx_alloc_compares () - CBRD-27583: n decided comparisons in the unpack arena
 *   return: the comparisons; NULL with the unpack error set
 */
static DOMAIN_COMPARE *
stx_alloc_compares (THREAD_ENTRY * thread_p, int n)
{
  DOMAIN_COMPARE *compares = (DOMAIN_COMPARE *) stx_alloc_struct (thread_p, n * (int) sizeof (DOMAIN_COMPARE));
  if (compares == NULL)
    {
      stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
    }
  return compares;
}

/* CBRD-27583: a literal side's domain and key - its value's, with the codeset and collation a COLLATE modifier gives
 * it; false for any other side */
static bool
stx_literal_key (const REGU_VARIABLE * regu, const TP_DOMAIN ** domain, DOMAIN_COMPARE_KEY * key)
{
  if (regu == NULL || regu->type != TYPE_DBVAL)
    {
      return false;
    }
  const DB_VALUE *literal = &regu->value.dbval;
  TP_DOMAIN *value_domain = DB_IS_NULL (literal) ? &tp_Null_domain : tp_domain_resolve_value (literal, NULL);
  stx_check_domain (thread_get_thread_entry_info (), value_domain);	/* a JSON schema can find no memory */
  const bool collate = REGU_VARIABLE_IS_FLAGED (regu, REGU_VARIABLE_APPLY_COLLATION) && regu->domain != NULL
    && TP_TYPE_HAS_COLLATION (TP_DOMAIN_TYPE (regu->domain));
  domain_compare_key_of (value_domain, key);
  if (collate)
    {
      domain_compare_key_collate (key, regu->domain);
    }
  *domain = collate && !DB_IS_NULL (literal) ? regu->domain : value_domain;
  return true;
}

/*
 * stx_decide_stream_compare () - CBRD-27583: a comparison of a filter or function index stream, whose domains need not
 *   describe its values (the catalog keeps a stream compiled against a column's type across an ALTER that changes that
 *   type, filtered_index_basicfunction_delete_004): two literals by the type rule on their values' keys, any other pair
 *   by the two values' keys (comparison method KEYS)
 *   return: NO_ERROR, or the error of the type rule module
 */
static int
stx_decide_stream_compare (const char *site, const REGU_VARIABLE * lhs, const REGU_VARIABLE * rhs,
			   DOMAIN_COMPARE * decided)
{
  const TP_DOMAIN *domain[2];
  DOMAIN_COMPARE_KEY key[2];
  const bool literals = stx_literal_key (lhs, &domain[0], &key[0]) && stx_literal_key (rhs, &domain[1], &key[1]);
  if (!literals)
    {
      *decided = DOMAIN_COMPARE
      {
      };
      decided->method = DOMAIN_COMPARE_KEYS;
      decided->codeset_side = -1;
      return NO_ERROR;
    }
  const int error = domain_resolve_comparison (&key[0], &key[1], decided);
  if (error != NO_ERROR)
    {
      return error;
    }
  for (int side = 0; side < 2; side++)
    {
      if (decided->target[side] == NULL)
	{
	  /* a side compared as it is: its target is its own domain */
	  decided->target[side] = domain[side];
	}
    }
  domain_compare_set_operator_functions (decided);
  return NO_ERROR;
}

/*
 * stx_unpack_decided_compare () - CBRD-27583: a comparison XASL generation decided (xts_pack_decided_compare):
 *   its fields, the cmpval of the first value's type once converted and the converter of each converted side, looked
 *   up; nothing is decided here
 */
static char *
stx_unpack_decided_compare (char *ptr, DOMAIN_COMPARE * compare)
{
  int fields[3];
  for (int i = 0; i < 3; i++)
    {
      ptr = or_unpack_int (ptr, &fields[i]);
    }
  memset (compare, 0, sizeof (*compare));
  compare->method = (unsigned char) (fields[0] & 0xFF);
  compare->coercion = (unsigned char) ((fields[0] >> 8) & 0xFF);
  compare->first = (unsigned char) ((fields[0] >> 16) & 0xFF);
  const int converts = (fields[0] >> 24) & 0xFF;
  compare->source[0] = (unsigned char) (fields[1] & 0xFF);
  compare->source[1] = (unsigned char) ((fields[1] >> 8) & 0xFF);
  compare->converted_first = (unsigned char) ((fields[1] >> 16) & 0xFF);
  compare->rank = (signed char) (((fields[1] >> 24) & 0xFF) - 2);
  compare->collation = (short) (fields[2] & 0xFFFF);
  compare->codeset_side = (signed char) (((fields[2] >> 16) & 0xFF) - 1);
  TP_DOMAIN *target = NULL;
  if (converts != 0)
    {
      ptr = stx_unpack_domain (NULL, ptr, &target);
    }
  for (int side = 0; side < 2; side++)
    {
      if (converts & (1 << side))
	{
	  compare->target[side] = target;
	  compare->conv[side] = domain_compare_converter ((DB_TYPE) compare->source[side], target);
	}
    }
  if (compare->method == DOMAIN_COMPARE_DIRECT || compare->method == DOMAIN_COMPARE_CONVERT
      || compare->method == DOMAIN_COMPARE_COLLATIONS)
    {
      compare->cmp = domain_compare_cmp (compare);
    }
  return ptr;
}

/*
 * stx_unpack_compare () - CBRD-27583: a comparison the compiler decided (xts_pack_compare): none - comparison
 *   method VALUES - or the decided comparison, whose cmpval, converters and operator functions are looked up
 *   by_type(out): decided
 */
static char *
stx_unpack_compare (char *ptr, DOMAIN_COMPARE * compare, bool * by_type)
{
  int decided;
  ptr = or_unpack_int (ptr, &decided);
  *by_type = decided != 0;
  if (!*by_type)
    {
      *compare = DOMAIN_COMPARE
      {
      };
      compare->method = DOMAIN_COMPARE_VALUES;
      compare->codeset_side = -1;
      return ptr;
    }
  ptr = stx_unpack_decided_compare (ptr, compare);
  domain_compare_set_operator_functions (compare);
  return ptr;
}

/*
 * CBRD-27583: a plan of the server's arithmetic outside a node, as the compiler decided it
 *   (xts_pack_conversion, xts_pack_coercion_plan, xts_pack_accumulator_plan): its fields and domains; the converters
 *   are looked up (domain_find_conversion), nothing is decided here
 */
static char *
stx_unpack_conversion (char *ptr, DOMAIN_CONVERSION * conversion)
{
  int bits;
  ptr = or_unpack_int (ptr, &bits);
  *conversion = DOMAIN_CONVERSION ();
  if (bits != 0)
    {
      TP_DOMAIN *target = NULL;
      ptr = stx_unpack_domain (NULL, ptr, &target);
      conversion->source = (DB_TYPE) ((bits >> 8) & 0xFF);
      conversion->mode = (DOMAIN_CONVERT_MODE) ((bits >> 4) & 0xF);
      conversion->target = target;
    }
  return ptr;
}

/* a coercion plan xts_pack_coercion_plan packed */
static char *
stx_unpack_coercion_plan (char *ptr, DOMAIN_COERCION_PLAN * plan)
{
  int bits;
  *plan = DOMAIN_COERCION_PLAN ();
  ptr = or_unpack_int (ptr, &bits);
  plan->arith.kind = (DOMAIN_ARITH_KIND) (bits & 0xFF);
  plan->arith.type = (DB_TYPE) ((bits >> 8) & 0xFF);
  for (int i = 0; i < 2; i++)
    {
      ptr = or_unpack_int (ptr, &bits);
      if (bits & 1)
	{
	  TP_DOMAIN *domain = NULL;
	  ptr = stx_unpack_domain (NULL, ptr, &domain);
	  plan->operand_domain[i] = domain;
	}
      if (bits & 2)
	{
	  plan->conv[i].source = (DB_TYPE) ((bits >> 8) & 0xFF);
	  plan->conv[i].mode = (DOMAIN_CONVERT_MODE) ((bits >> 4) & 0xF);
	  plan->conv[i].target = plan->operand_domain[i];
	}
    }
  return stx_unpack_conversion (ptr, &plan->result);
}

/* an accumulator's plan (xts_pack_accumulator_plan) into its domains, the converters looked up */
static char *
stx_unpack_accumulator_domain (char *ptr, cubxasl::aggregate_accumulator_domain * acc_dom)
{
  DOMAIN_ACCUMULATOR_PLAN plan = DOMAIN_ACCUMULATOR_PLAN ();
  int bits;
  ptr = or_unpack_int (ptr, &bits);
  TP_DOMAIN *domain[2] = { NULL, NULL };
  for (int i = 0; i < 2; i++)
    {
      if (bits & (1 << i))
	{
	  ptr = stx_unpack_domain (NULL, ptr, &domain[i]);
	}
    }
  ptr = stx_unpack_coercion_plan (ptr, &plan.operand_coercion);
  ptr = stx_unpack_coercion_plan (ptr, &plan.distinct_coercion);
  ptr = stx_unpack_coercion_plan (ptr, &plan.divide_coercion);
  ptr = stx_unpack_conversion (ptr, &plan.first_conv);
  ptr = stx_unpack_conversion (ptr, &plan.final_conv);
  acc_dom->value_dom = domain[0];
  acc_dom->value2_dom = domain[1];
  domain_coercion_of_plan (&plan.operand_coercion, &acc_dom->operand_coercion);
  domain_coercion_of_plan (&plan.distinct_coercion, &acc_dom->distinct_coercion);
  domain_coercion_of_plan (&plan.divide_coercion, &acc_dom->divide_coercion);
  acc_dom->first_conv = domain_find_conversion (&plan.first_conv);
  acc_dom->final_conv = domain_find_conversion (&plan.final_conv);
  acc_dom->accumulator_takes = (bits & 4) != 0;
  return ptr;
}

/*
 * stx_build_analytic_offsets () - CBRD-27583: each LEAD / LAG / NTH_VALUE's offset and default conversions
 *   (xts_pack_analytic_offsets), in the order of the analytic evaluations and their functions
 */
static char *
stx_build_analytic_offsets (char *ptr, BUILDLIST_PROC_NODE * node)
{
  for (ANALYTIC_EVAL_TYPE * eval = node->a_eval_list; eval != NULL; eval = eval->next)
    {
      for (ANALYTIC_TYPE * func_p = eval->head; func_p != NULL; func_p = func_p->next)
	{
	  if (QPROC_ANALYTIC_IS_OFFSET_FUNCTION (func_p))
	    {
	      DOMAIN_COERCION_PLAN plan;
	      ptr = stx_unpack_coercion_plan (ptr, &plan);
	      domain_coercion_of_plan (&plan, &func_p->accumulator_domain.operand_coercion);
	    }
	}
    }
  return ptr;
}

/*
 * stx_plan_interpolation_sort_keys () - CBRD-27583: a MEDIAN / PERCENTILE whose sorted operand is a string
 *   compares it in the function's type: that domain and the converter into it, from the domain of the operand's key
 *   in its group's sort list (qexec_initialize_analytic_state sets them on the key)
 */
static void
stx_plan_interpolation_sort_keys (BUILDLIST_PROC_NODE * node)
{
  for (ANALYTIC_EVAL_TYPE * eval = node->a_eval_list; eval != NULL; eval = eval->next)
    {
      for (ANALYTIC_TYPE * func_p = eval->head; func_p != NULL; func_p = func_p->next)
	{
	  func_p->sort_key_cmp_dom = NULL;
	  func_p->sort_key_conv = NULL;
	  if (!QPROC_IS_INTERPOLATION_FUNC (func_p) || func_p->sort_list_size <= func_p->sort_prefix_size)
	    {
	      continue;
	    }
	  const SORT_LIST *key = eval->sort_list;
	  for (int i = 0; key != NULL && i < func_p->sort_prefix_size; i++)
	    {
	      key = key->next;
	    }
	  if (key == NULL || key->pos_descr.dom == NULL || !TP_IS_STRING_TYPE (TP_DOMAIN_TYPE (key->pos_descr.dom)))
	    {
	      continue;
	    }
	  func_p->sort_key_cmp_dom = tp_domain_resolve_default (TP_DOMAIN_TYPE (func_p->domain));
	  func_p->sort_key_conv =
	    tp_value_find_converter (TP_DOMAIN_TYPE (key->pos_descr.dom), func_p->sort_key_cmp_dom,
				     DOMAIN_CONVERT_ASSIGN);
	}
    }
}

/*
 * stx_build_orderbynum_bounds () - CBRD-27583: the operand coercion of bound - 1 of each ORDERBY_NUM () < bound
 *   of the predicate (xts_pack_orderbynum_bounds), set on its term
 */
static char *
stx_build_orderbynum_bounds (THREAD_ENTRY * thread_p, char *ptr, PRED_EXPR * pred)
{
  int count, walked = 0;
  ptr = or_unpack_int (ptr, &count);
  /* *INDENT-OFF* */
  xasl_for_each_orderbynum_less_than (pred, [&walked] (COMP_EVAL_TERM *, const REGU_VARIABLE *) { walked++; });
  /* *INDENT-ON* */
  if (walked != count)
    {
      /* the compiler picked other terms: a stream this unpack does not read */
      assert (false);
      stx_set_xasl_errcode (thread_p, ER_QPROC_INVALID_XASLNODE);
      return NULL;
    }
  bool failed = false;
  /* *INDENT-OFF* */
  xasl_for_each_orderbynum_less_than (pred, [&] (COMP_EVAL_TERM * term, const REGU_VARIABLE * bound)
    {
      DOMAIN_COERCION_PLAN plan;
      ptr = stx_unpack_coercion_plan (ptr, &plan);
      DOMAIN_OPERAND_COERCION *coercion =
	(DOMAIN_OPERAND_COERCION *) stx_alloc_struct (thread_p, sizeof (DOMAIN_OPERAND_COERCION));
      if (coercion == NULL)
	{
	  failed = true;
	  return;
	}
      domain_coercion_of_plan (&plan, coercion);
      term->bound_coercion = coercion;
    });
  /* *INDENT-ON* */
  if (failed)
    {
      stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
      return NULL;
    }
  return ptr;
}

/*
 * stx_mark_aggregate_operands () - flag the expressions that only feed a SUM / AVG (REGU_VARIABLE_AGG_OPERAND), once
 *   per unpack (each XASL clone and each PX worker's copy unpacks its own)
 *
 * BUILDLIST reaches the aggregate through a TYPE_CONSTANT operand pointing to the DB_VALUE the scan's expression writes
 * (regu->vfetch_to); BUILDVALUE's operand is the expression itself. fetch_peek_arith evaluates a flagged expression in
 * one register pass; the shape check reads the compiled domains. Analytic functions read their operands from list
 * columns: nothing to mark there.
 */
static void
stx_mark_aggregate_operands (XASL_NODE * xasl)
{
  const int budget = prm_get_integer_value (PRM_ID_MAX_RECURSION_SQL_DEPTH);
  if (xasl->type == BUILDVALUE_PROC)
    {
      for (AGGREGATE_TYPE * agg = xasl->proc.buildvalue.agg_list; agg != NULL; agg = agg->next)
	{
	  if ((agg->function == PT_SUM || agg->function == PT_AVG) && agg->option != Q_DISTINCT
	      && agg->operands != NULL && agg->operands->value.type == TYPE_INARITH
	      && fetch_is_agg_expr_shape (&agg->operands->value, budget))
	    {
	      REGU_VARIABLE_SET_FLAG (&agg->operands->value, REGU_VARIABLE_AGG_OPERAND);
	    }
	}
      return;
    }
  if (xasl->type != BUILDLIST_PROC || xasl->proc.buildlist.g_agg_list == NULL || xasl->outptr_list == NULL)
    {
      return;
    }
  for (REGU_VARIABLE_LIST regu = xasl->outptr_list->valptrp; regu != NULL; regu = regu->next)
    {
      if (regu->value.type != TYPE_INARITH || regu->value.vfetch_to == NULL)
	{
	  continue;
	}
      for (AGGREGATE_TYPE * agg = xasl->proc.buildlist.g_agg_list; agg != NULL; agg = agg->next)
	{
	  if ((agg->function == PT_SUM || agg->function == PT_AVG) && agg->option != Q_DISTINCT
	      && agg->operands != NULL && agg->operands->value.type == TYPE_CONSTANT
	      && agg->operands->value.value.dbvalptr == regu->value.vfetch_to)
	    {
	      if (fetch_is_agg_expr_shape (&regu->value, budget))
		{
		  REGU_VARIABLE_SET_FLAG (&regu->value, REGU_VARIABLE_AGG_OPERAND);
		}
	      break;
	    }
	}
    }
}

/*
 * stx_build_xasl_header () - Unpack XASL node header from buffer.
 *
 * return	     : buffer pointer after the unpacked XASL node header
 * thread_p (in)     : thread entry
 * ptr (in)	     : buffer pointer where XASL node header is packed
 * xasl_header (out) : Unpacked XASL node header
 */
static char *
stx_build_xasl_header (THREAD_ENTRY * thread_p, char *ptr, XASL_NODE_HEADER * xasl_header)
{
  if (ptr == NULL)
    {
      return NULL;
    }
  ASSERT_ALIGN (ptr, INT_ALIGNMENT);

  OR_UNPACK_XASL_NODE_HEADER (ptr, xasl_header);
  return ptr;
}

static char *
stx_build_xasl_node (THREAD_ENTRY * thread_p, char *ptr, XASL_NODE * xasl)
{
  int flag_value;
  xasl->limit_compare = NULL;
  int offset;
  int tmp, i;
  XASL_NODE *head, *node;
  XASL_UNPACK_INFO *xasl_unpack_info = get_xasl_unpack_info_ptr (thread_p);

  /* the outer node's, kept for the terms it unpacks after this node: this node sets its own below */
  XASL_NODE *save_hash_lookup_eval_xasl = xasl_unpack_info->hash_lookup_eval_xasl;
  bool save_hash_lookup_eval_in_scan = xasl_unpack_info->hash_lookup_eval_in_scan;

  /* initialize query_in_progress flag */
  xasl->query_in_progress = false;

  /* made by the unpack below only when a hash lookup term concerns this node (stx_alloc_hash_lookup_info ()) */
  xasl->hash_lookup_info = NULL;

  /* the hash lookup terms the unpack below reaches register with this node (stx_register_hash_lookup ()) */
  xasl_unpack_info->hash_lookup_eval_xasl = xasl;
  xasl_unpack_info->hash_lookup_eval_in_scan = false;

  /* XASL node header is packed first */
  ptr = stx_build_xasl_header (thread_p, ptr, &xasl->header);

  ptr = or_unpack_int64 (ptr, &xasl->flag);

  ptr = or_unpack_int (ptr, &tmp);
  xasl->type = (PROC_TYPE) tmp;

  /* initialize xasl status */
  xasl->status = XASL_BUILD;
  /* ************************************************************************** 
   *  === Status transition diagram   
   *       |------------------>----------------------------------|
   *  XASL_BUILD -> XASL_SUCCESS/XASL_FAILURE -> XASL_INITIALIZED/XASL_CLEARED  
   *                            |--------------<-----------------|
   *  
   * 1. When you first create an XASL, it starts with the XASL_BUILD status.
   * 2. If the created XASL is executed successfully, it becomes XASL_SUCCESS, and if an error occurs, it becomes XASL_FAILURE.
   *    When an error occurs, the status of XASLs that have not yet been executed does not change.
   * 3. When the task execution is completed, whether successful or failed, 
   *    it changes to XASL_INITIALIZED or XASL_CLEARED through qexec_clear_xasl().
   * 4. If the XASL is cached and reused, steps 2 and 3 are repeated.
   ************************************************************************** */

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      xasl->list_id = NULL;
    }
  else
    {
      xasl->list_id = stx_restore_list_id (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (xasl->list_id == NULL)
	{
	  goto error;
	}
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      xasl->after_iscan_list = NULL;
    }
  else
    {
      xasl->after_iscan_list = stx_restore_sort_list (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (xasl->after_iscan_list == NULL)
	{
	  goto error;
	}
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      xasl->orderby_list = NULL;
    }
  else
    {
      xasl->orderby_list = stx_restore_sort_list (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (xasl->orderby_list == NULL)
	{
	  goto error;
	}
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      xasl->ordbynum_pred = NULL;
    }
  else
    {
      xasl->ordbynum_pred = stx_restore_pred_expr (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (xasl->ordbynum_pred == NULL)
	{
	  goto error;
	}
    }
  /* CBRD-27583: its upper bounds' subtractions */
  ptr = stx_build_orderbynum_bounds (thread_p, ptr, xasl->ordbynum_pred);
  if (ptr == NULL)
    {
      return NULL;
    }
  {
    /* CBRD-27583: each upper bound's conversion from its own type into BIGINT, which a top-N takes
     * (qexec_setup_topn_proc) */
    bool planned = true;
    /* *INDENT-OFF* */
    xasl_for_each_orderbynum_upper_bound (xasl->ordbynum_pred, [&] (COMP_EVAL_TERM * term, const REGU_VARIABLE * bound,
								      REL_OP op)
      {
	planned = planned && stx_plan_bound_conversion (thread_p, term, stx_value_type_of (bound->domain),
							&tp_Bigint_domain);
      });
    /* *INDENT-ON* */
    if (!planned)
      {
	return NULL;
      }
  }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      xasl->ordbynum_val = NULL;
    }
  else
    {
      xasl->ordbynum_val = stx_restore_db_value (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (xasl->ordbynum_val == NULL)
	{
	  goto error;
	}
      assert (xasl->ordbynum_val->need_clear == false);
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      xasl->orderby_limit = NULL;
    }
  else
    {
      xasl->orderby_limit = stx_restore_regu_variable (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (xasl->orderby_limit == NULL)
	{
	  goto error;
	}
    }
  xasl->orderby_limit_conv = xasl->orderby_limit == NULL ? NULL
    : stx_plan_limit_converter (stx_value_type_of (xasl->orderby_limit->domain), &tp_Bigint_domain);

  ptr = or_unpack_int (ptr, (int *) &xasl->ordbynum_flag);

  xasl->topn_items = NULL;

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      xasl->limit_offset = NULL;
    }
  else
    {
      xasl->limit_offset = stx_restore_regu_variable (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (xasl->limit_offset == NULL)
	{
	  goto error;
	}
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      xasl->limit_row_count = NULL;
    }
  else
    {
      xasl->limit_row_count = stx_restore_regu_variable (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (xasl->limit_row_count == NULL)
	{
	  goto error;
	}
      /* CBRD-27583: qexec_check_limit_clause runs the query only for a row count greater than an INT 0, by the
       * comparison the compiler decided */
      DOMAIN_COMPARE *compare = stx_alloc_compares (thread_p, 1);
      bool by_type;
      if (compare == NULL)
	{
	  return NULL;
	}
      ptr = stx_unpack_compare (ptr, compare, &by_type);
      /* CBRD-27583: the compiler decides the comparison from the domains */
      assert (by_type);
      xasl->limit_compare = compare;
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      xasl->single_tuple = NULL;
    }
  else
    {
      xasl->single_tuple = stx_restore_val_list (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (xasl->single_tuple == NULL)
	{
	  goto error;
	}
    }

  ptr = or_unpack_int (ptr, &flag_value);
  xasl->is_single_tuple = (flag_value != 0);

  /* owning predicate-operand regu of an uncorrelated scalar subquery (offset 0 = none);
   * offset-dedup aliasing restores the exact predicate regu. */
  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      xasl->precomp_owner_regu = NULL;
    }
  else
    {
      xasl->precomp_owner_regu = stx_restore_regu_variable (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (xasl->precomp_owner_regu == NULL)
	{
	  goto error;
	}
    }

  /* enclosing query block sharing precomputed aptr subqueries (offset 0 = none);
   * visited-ptr dedup resolves the back-pointer to the already-allocated parent XASL_NODE. */
  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      xasl->precomp_parent = NULL;
    }
  else
    {
      xasl->precomp_parent = stx_restore_xasl_node (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (xasl->precomp_parent == NULL)
	{
	  goto error;
	}
    }

  ptr = or_unpack_int (ptr, &tmp);
  xasl->option = (QUERY_OPTIONS) tmp;

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      xasl->outptr_list = NULL;
    }
  else
    {
      xasl->outptr_list = stx_restore_outptr_list (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (xasl->outptr_list == NULL)
	{
	  goto error;
	}
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      xasl->ordby_post_outptr_list = NULL;
    }
  else
    {
      xasl->ordby_post_outptr_list = stx_restore_outptr_list (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (xasl->ordby_post_outptr_list == NULL)
	{
	  goto error;
	}
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      xasl->ordby_post_regu_list = NULL;
    }
  else
    {
      xasl->ordby_post_regu_list = stx_restore_regu_variable_list (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (xasl->ordby_post_regu_list == NULL)
	{
	  goto error;
	}
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      xasl->selected_upd_list = NULL;
    }
  else
    {
      xasl->selected_upd_list = stx_restore_selupd_list (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (xasl->selected_upd_list == NULL)
	{
	  goto error;
	}
    }

  xasl->spec_list = stx_restore_access_spec_type (thread_p, &ptr, (void *) xasl->outptr_list);

  xasl->merge_spec = stx_restore_access_spec_type (thread_p, &ptr, NULL);
  if (ptr == NULL)
    {
      stx_set_xasl_errcode (thread_p, ER_QPROC_INVALID_XASLNODE);
      return NULL;
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      xasl->val_list = NULL;
    }
  else
    {
      xasl->val_list = stx_restore_val_list (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (xasl->val_list == NULL)
	{
	  goto error;
	}
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      xasl->merge_val_list = NULL;
    }
  else
    {
      xasl->merge_val_list = stx_restore_val_list (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (xasl->merge_val_list == NULL)
	{
	  goto error;
	}
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      xasl->aptr_list = NULL;
    }
  else
    {
      xasl->aptr_list = stx_restore_xasl_node (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (xasl->aptr_list == NULL)
	{
	  goto error;
	}
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      xasl->bptr_list = NULL;
    }
  else
    {
      xasl->bptr_list = stx_restore_xasl_node (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (xasl->bptr_list == NULL)
	{
	  goto error;
	}
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      xasl->dptr_list = NULL;
    }
  else
    {
      xasl->dptr_list = stx_restore_xasl_node (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (xasl->dptr_list == NULL)
	{
	  goto error;
	}
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      xasl->during_join_pred = NULL;
    }
  else
    {
      xasl->during_join_pred = stx_restore_pred_expr (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (xasl->during_join_pred == NULL)
	{
	  goto error;
	}
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      xasl->after_join_pred = NULL;
    }
  else
    {
      xasl->after_join_pred = stx_restore_pred_expr (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (xasl->after_join_pred == NULL)
	{
	  goto error;
	}
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      xasl->if_pred = NULL;
    }
  else
    {
      xasl->if_pred = stx_restore_pred_expr (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (xasl->if_pred == NULL)
	{
	  goto error;
	}
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      xasl->instnum_pred = NULL;
    }
  else
    {
      xasl->instnum_pred = stx_restore_pred_expr (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (xasl->instnum_pred == NULL)
	{
	  goto error;
	}
      /* CBRD-27583: an INST_NUM () < or <= limit's conversion into BIGINT, which a parallel scan's limit takes
       * (resolve_instnum_limit; get_instnum_upper_limit_rhs picks this term) */
      if (xasl->instnum_pred->type == T_EVAL_TERM && xasl->instnum_pred->pe.m_eval_term.et_type == T_COMP_EVAL_TERM)
	{
	  COMP_EVAL_TERM *term = &xasl->instnum_pred->pe.m_eval_term.et.et_comp;
	  if (term->lhs != NULL && term->rhs != NULL && term->lhs->type == TYPE_CONSTANT
	      && (term->rhs->type == TYPE_POS_VALUE || term->rhs->type == TYPE_DBVAL)
	      && (term->rel_op == R_LT || term->rel_op == R_LE)
	      && !stx_plan_bound_conversion (thread_p, term, stx_value_type_of (term->rhs->domain), &tp_Bigint_domain))
	    {
	      return NULL;
	    }
	}
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      xasl->instnum_val = NULL;
    }
  else
    {
      xasl->instnum_val = stx_restore_db_value (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (xasl->instnum_val == NULL)
	{
	  goto error;
	}
      assert (xasl->instnum_val->need_clear == false);
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      xasl->save_instnum_val = NULL;
    }
  else
    {
      xasl->save_instnum_val = stx_restore_db_value (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (xasl->save_instnum_val == NULL)
	{
	  goto error;
	}
      assert (xasl->save_instnum_val->need_clear == false);
    }

  ptr = or_unpack_int (ptr, (int *) &xasl->instnum_flag);

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      xasl->fptr_list = NULL;
    }
  else
    {
      xasl->fptr_list = stx_restore_xasl_node (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (xasl->fptr_list == NULL)
	{
	  goto error;
	}
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      xasl->scan_ptr = NULL;
    }
  else
    {
      xasl->scan_ptr = stx_restore_xasl_node (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (xasl->scan_ptr == NULL)
	{
	  goto error;
	}
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      xasl->connect_by_ptr = NULL;
    }
  else
    {
      xasl->connect_by_ptr = stx_restore_xasl_node (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (xasl->connect_by_ptr == NULL)
	{
	  goto error;
	}
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      xasl->level_val = NULL;
    }
  else
    {
      xasl->level_val = stx_restore_db_value (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (xasl->level_val == NULL)
	{
	  goto error;
	}
      assert (xasl->level_val->need_clear == false);
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      xasl->level_regu = NULL;
    }
  else
    {
      xasl->level_regu = stx_restore_regu_variable (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (xasl->level_regu == NULL)
	{
	  goto error;
	}
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      xasl->isleaf_val = NULL;
    }
  else
    {
      xasl->isleaf_val = stx_restore_db_value (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (xasl->isleaf_val == NULL)
	{
	  goto error;
	}
      assert (xasl->isleaf_val->need_clear == false);
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      xasl->isleaf_regu = NULL;
    }
  else
    {
      xasl->isleaf_regu = stx_restore_regu_variable (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (xasl->isleaf_regu == NULL)
	{
	  goto error;
	}
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      xasl->iscycle_val = NULL;
    }
  else
    {
      xasl->iscycle_val = stx_restore_db_value (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (xasl->iscycle_val == NULL)
	{
	  goto error;
	}
      assert (xasl->iscycle_val->need_clear == false);
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      xasl->iscycle_regu = NULL;
    }
  else
    {
      xasl->iscycle_regu = stx_restore_regu_variable (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (xasl->iscycle_regu == NULL)
	{
	  goto error;
	}
    }

  xasl->curr_spec = stx_restore_access_spec_type (thread_p, &ptr, NULL);

  ptr = or_unpack_int (ptr, &tmp);
  xasl->scan_op_type = (SCAN_OPERATION_TYPE) tmp;

  ptr = or_unpack_int (ptr, &xasl->upd_del_class_cnt);

  ptr = or_unpack_int (ptr, &xasl->mvcc_reev_extra_cls_cnt);

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      xasl->sub_xasl_id = NULL;
    }
  else
    {
      xasl->sub_xasl_id = stx_restore_sub_xasl_id (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (xasl->sub_xasl_id == NULL)
	{
	  goto error;
	}
    }

  ptr = or_unpack_int (ptr, &xasl->sub_host_var_count);
  if (xasl->sub_host_var_count > 0)
    {
      xasl->sub_host_var_index = (int *) stx_alloc_struct (thread_p, sizeof (int) * xasl->sub_host_var_count);
      if (xasl->sub_host_var_index == NULL)
	{
	  goto error;
	}

      for (i = 0; i < xasl->sub_host_var_count; i++)
	{
	  ptr = or_unpack_int (ptr, &xasl->sub_host_var_index[i]);
	}
    }

#if defined (ENABLE_COMPOSITE_LOCK)
  /*
   * Note that the composite lock block is strictly a server side block
   * and was not packed.  We'll simply clear the memory.
   */
  memset (&xasl->composite_lock, 0, sizeof (LK_COMPOSITE_LOCK));
#endif /* defined (ENABLE_COMPOSITE_LOCK) */

  switch (xasl->type)
    {
    case CONNECTBY_PROC:
      ptr = stx_build_connectby_proc (thread_p, ptr, &xasl->proc.connect_by);
      break;

    case BUILDLIST_PROC:
      ptr = stx_build_buildlist_proc (thread_p, ptr, &xasl->proc.buildlist);
      break;

    case BUILDVALUE_PROC:
      ptr = stx_build_buildvalue_proc (thread_p, ptr, &xasl->proc.buildvalue);
      break;

    case MERGELIST_PROC:
      ptr = stx_build_mergelist_proc (thread_p, ptr, &xasl->proc.mergelist);
      break;

    case HASHBUILD_PROC:
      ptr = stx_build_hashbuild_proc (thread_p, ptr, &xasl->proc.hashbuild);
      break;

    case UPDATE_PROC:
      ptr = stx_build_update_proc (thread_p, ptr, &xasl->proc.update);
      if (ptr != NULL)
	{
	  /* a MERGE with DELETE plans its UPDATE again (stx_build_merge_proc) */
	  stx_plan_update_assignments (xasl, false);
	}
      break;

    case DELETE_PROC:
      ptr = stx_build_delete_proc (thread_p, ptr, &xasl->proc.delete_);
      break;

    case INSERT_PROC:
      ptr = stx_build_insert_proc (thread_p, ptr, &xasl->proc.insert);
      if (ptr != NULL && stx_plan_insert_assignments (thread_p, xasl) != NO_ERROR)
	{
	  return NULL;
	}
      break;

    case UNION_PROC:
    case DIFFERENCE_PROC:
    case INTERSECTION_PROC:
      ptr = stx_build_union_proc (thread_p, ptr, &xasl->proc.union_);
      break;

    case OBJFETCH_PROC:
      ptr = stx_build_fetch_proc (thread_p, ptr, &xasl->proc.fetch);
      break;

    case SCAN_PROC:
      break;

    case DO_PROC:
      break;

    case BUILD_SCHEMA_PROC:
      break;

    case MERGE_PROC:
      ptr = stx_build_merge_proc (thread_p, ptr, &xasl->proc.merge);
      break;

    case CTE_PROC:
      ptr = stx_build_cte_proc (thread_p, ptr, &xasl->proc.cte);
      break;

    default:
      stx_set_xasl_errcode (thread_p, ER_QPROC_INVALID_XASLNODE);
      return NULL;
    }

  if (ptr == NULL)
    {
      return NULL;
    }
  stx_mark_aggregate_operands (xasl);

  /* Prevent faults when qdump_print_xasl is called. */
  xasl->n_oid_list = 0;

  ptr = or_unpack_int (ptr, &tmp);
  xasl->iscan_oid_order = (bool) tmp;

  xasl->query_alias = stx_restore_string (thread_p, ptr);
  if (xasl->query_alias == NULL)
    {
      return NULL;
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      xasl->next = NULL;
    }
  else
    {
      xasl->next = stx_restore_xasl_node (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (xasl->next == NULL)
	{
	  goto error;
	}
    }
  ptr = stx_build_sq_cache (thread_p, ptr, &xasl->sq_cache);
  if (ptr == NULL)
    {
      goto error;
    }
  ptr = stx_build_memoize_key (thread_p, ptr, &xasl->memoize_key);
  if (ptr == NULL)
    {
      goto error;
    }

  ptr = or_unpack_int (ptr, &xasl->parallelism);

  memset (&xasl->orderby_stats, 0, sizeof (xasl->orderby_stats));
  memset (&xasl->groupby_stats, 0, sizeof (xasl->groupby_stats));
  memset (&xasl->xasl_stats, 0, sizeof (xasl->xasl_stats));
  memset (&xasl->func_stats, 0, sizeof (xasl->func_stats));
  memset (&xasl->memoize_stats, 0, sizeof (xasl->memoize_stats));
  xasl->analytic_stats = NULL;
  xasl->max_iterations = -1;
  xasl->px_executor = NULL;
  xasl->memoize_storage = NULL;
  xasl->nl_batch = NULL;
  xasl->nl_state = 0;
  xasl->nl_sq_batch = NULL;
  xasl->rtf_list = NULL;
  xasl->px_exchange = NULL;
  xasl->executed_parallelism = 0;
  /* asked of every node the block would be made of if this node is its first: a block runs the uncorrelated
   * subqueries of all its nodes before its scans open. A node of a longer join is asked again when the join's first
   * node is unpacked, after it */
  for (head = xasl; head != NULL; head = (head == xasl ? xasl->connect_by_ptr : NULL))
    {
      for (node = head; node != NULL; node = node->scan_ptr)
	{
	  node->runs_query_per_row = expr_xasl_node_runs_query (node, xasl);
	}
    }

  /* back to the outer node's, for the terms it unpacks after this node */
  xasl_unpack_info->hash_lookup_eval_xasl = save_hash_lookup_eval_xasl;
  xasl_unpack_info->hash_lookup_eval_in_scan = save_hash_lookup_eval_in_scan;

  return ptr;

error:
  stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
  return NULL;
}

static char *
stx_build_filter_pred_node (THREAD_ENTRY * thread_p, char *ptr, PRED_EXPR_WITH_CONTEXT * pred)
{
  int offset;
  XASL_UNPACK_INFO *xasl_unpack_info = get_xasl_unpack_info_ptr (thread_p);

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      pred->pred = NULL;
    }
  else
    {
      pred->pred = stx_restore_pred_expr (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (pred->pred == NULL)
	{
	  goto error;
	}
    }

  ptr = or_unpack_int (ptr, &pred->num_attrs_pred);
  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0 || pred->num_attrs_pred == 0)
    {
      pred->attrids_pred = NULL;
    }
  else
    {
      pred->attrids_pred =
	stx_restore_int_array (thread_p, &xasl_unpack_info->packed_xasl[offset], pred->num_attrs_pred);
      if (pred->attrids_pred == NULL)
	{
	  goto error;
	}
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      pred->cache_pred = NULL;
    }
  else
    {
      pred->cache_pred = stx_restore_cache_attrinfo (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (pred->cache_pred == NULL)
	{
	  goto error;
	}
    }

  return ptr;
error:
  stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
  return NULL;
}

static char *
stx_build_func_pred (THREAD_ENTRY * thread_p, char *ptr, FUNC_PRED * func_pred)
{
  int offset;
  XASL_UNPACK_INFO *xasl_unpack_info = get_xasl_unpack_info_ptr (thread_p);

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      func_pred->func_regu = NULL;
    }
  else
    {
      func_pred->func_regu = stx_restore_regu_variable (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (func_pred->func_regu == NULL)
	{
	  goto error;
	}
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      func_pred->cache_attrinfo = NULL;
    }
  else
    {
      func_pred->cache_attrinfo = stx_restore_cache_attrinfo (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (func_pred->cache_attrinfo == NULL)
	{
	  goto error;
	}
    }

  return ptr;
error:
  stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
  return NULL;
}

static char *
stx_build_cache_attrinfo (char *ptr)
{
  int dummy;

  /* unpack the zero int that is sent mainly as a placeholder */
  ptr = or_unpack_int (ptr, &dummy);

  return ptr;
}

static char *
stx_build_sub_xasl_id (THREAD_ENTRY * thread_p, char *ptr, XASL_ID * sub_xasl_id)
{
  int i;

  ptr = or_unpack_sha1 (ptr, &sub_xasl_id->sha1);

  sub_xasl_id->cache_flag = OR_GET_INT (ptr);
  ptr += OR_INT_SIZE;

  sub_xasl_id->time_stored.sec = OR_GET_INT (ptr);
  ptr += OR_INT_SIZE;

  sub_xasl_id->time_stored.usec = OR_GET_INT (ptr);
  ptr += OR_INT_SIZE;

  return ptr;
}

/* CBRD-27993: xts_process_memoize_key; the slots unpack to the same DB_VALUEs as the outer scans' val_lists */
static char *
stx_build_memoize_key (THREAD_ENTRY * thread_p, char *ptr, SQ_KEY ** key_p)
{
  XASL_UNPACK_INFO *xasl_unpack_info = get_xasl_unpack_info_ptr (thread_p);
  SQ_KEY *key;
  int n_elements, offset;

  *key_p = NULL;
  ptr = or_unpack_int (ptr, &n_elements);
  if (n_elements < 0)
    {
      return ptr;
    }

  key = (SQ_KEY *) stx_alloc_struct (thread_p, sizeof (SQ_KEY));
  if (key == NULL)
    {
      stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
      return NULL;
    }
  key->n_elements = n_elements;
  key->dbv_array = NULL;

  if (n_elements > 0)
    {
      ptr = or_unpack_int (ptr, &offset);
      key->dbv_array =
	stx_restore_db_value_array_extra (thread_p, &xasl_unpack_info->packed_xasl[offset], n_elements, n_elements);
      if (key->dbv_array == NULL)
	{
	  stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
	  return NULL;
	}
    }

  *key_p = key;
  return ptr;
}

static char *
stx_build_sq_cache (THREAD_ENTRY * thread_p, char *ptr, SQ_CACHE ** sq_cache_p)
{
  XASL_UNPACK_INFO *xasl_unpack_info = get_xasl_unpack_info_ptr (thread_p);
  SQ_CACHE *new_sq_cache = NULL;
  int n_elements, offset;

  *sq_cache_p = NULL;
  ptr = or_unpack_int (ptr, &n_elements);
  ptr = or_unpack_int (ptr, &offset);

  if (n_elements > 0)
    {
      new_sq_cache = (SQ_CACHE *) stx_alloc_struct (thread_p, sizeof (SQ_CACHE));
      if (new_sq_cache == NULL)
	{
	  stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
	  return NULL;
	}
      memset (new_sq_cache, 0, sizeof (SQ_CACHE));

      new_sq_cache->sq_key_struct = (SQ_KEY *) stx_alloc_struct (thread_p, sizeof (SQ_KEY));
      if (new_sq_cache->sq_key_struct == NULL)
	{
	  stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
	  return NULL;
	}
      new_sq_cache->sq_key_struct->dbv_array =
	stx_restore_db_value_array_extra (thread_p, &xasl_unpack_info->packed_xasl[offset], n_elements, n_elements);
      if (new_sq_cache->sq_key_struct->dbv_array == NULL)
	{
	  stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
	  return NULL;
	}

      new_sq_cache->sq_key_struct->n_elements = n_elements;
      *sq_cache_p = new_sq_cache;
    }

  return ptr;
}

static char *
stx_build_list_id (THREAD_ENTRY * thread_p, char *ptr, QFILE_LIST_ID * listid)
{
  ptr = or_unpack_listid (ptr, listid);

  if (listid->type_list.type_cnt < 0)
    {
      goto error;
    }

  assert_release (listid->type_list.type_cnt == 0);
  assert_release (listid->type_list.domp == NULL);

#if 0				/* DEAD CODE - for defense code */
  if (listid->type_list.type_cnt > 0)
    {
      int count, i;

      count = listid->type_list.type_cnt;

      /* TODO - need to replace with stx_alloc_struct to make tracking */
      listid->type_list.domp = (TP_DOMAIN **) db_private_alloc (thread_p, sizeof (TP_DOMAIN *) * count);

      if (listid->type_list.domp == NULL)
	{
	  goto error;
	}

      for (i = 0; i < count; i++)
	{
	  ptr = stx_unpack_domain (thread_p, ptr, &listid->type_list.domp[i]);
	}
    }
#endif

  return ptr;
error:
  stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
  return NULL;
}

// FIXME: use template
static char *
stx_build_pl_sig (THREAD_ENTRY * thread_p, char *ptr, PL_SIGNATURE_TYPE * sig)
{
  int size, offset;

  ptr = or_unpack_int (ptr, (int *) &size);
  packing_unpacker unpacker (ptr, size);
  unpacker.unpack_all (*sig);

  return (char *) unpacker.get_curr_ptr ();
}

// FIXME: use template
static char *
stx_build_pl_sig_array (THREAD_ENTRY * thread_p, char *ptr, PL_SIGNATURE_ARRAY_TYPE * sig_array)
{
  int size, offset;

  ptr = or_unpack_int (ptr, (int *) &size);
  packing_unpacker unpacker (ptr, size);
  unpacker.unpack_all (*sig_array);

  return (char *) unpacker.get_curr_ptr ();
}

static char *
stx_build_union_proc (THREAD_ENTRY * thread_p, char *ptr, UNION_PROC_NODE * union_proc)
{
  int offset;
  XASL_UNPACK_INFO *xasl_unpack_info = get_xasl_unpack_info_ptr (thread_p);

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      union_proc->left = NULL;
    }
  else
    {
      union_proc->left = stx_restore_xasl_node (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (union_proc->left == NULL)
	{
	  stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
	  return NULL;
	}
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      union_proc->right = NULL;
    }
  else
    {
      union_proc->right = stx_restore_xasl_node (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (union_proc->right == NULL)
	{
	  stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
	  return NULL;
	}
    }

  return ptr;
}

static char *
stx_build_fetch_proc (THREAD_ENTRY * thread_p, char *ptr, FETCH_PROC_NODE * obj_set_fetch_proc)
{
  int offset;
  XASL_UNPACK_INFO *xasl_unpack_info = get_xasl_unpack_info_ptr (thread_p);
  int i;

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      obj_set_fetch_proc->arg = NULL;
    }
  else
    {
      obj_set_fetch_proc->arg = stx_restore_db_value (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (obj_set_fetch_proc->arg == NULL)
	{
	  stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
	  return NULL;
	}
      assert (obj_set_fetch_proc->arg->need_clear == false);
    }

  ptr = or_unpack_int (ptr, &i);
  obj_set_fetch_proc->fetch_res = (bool) i;

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      obj_set_fetch_proc->set_pred = NULL;
    }
  else
    {
      obj_set_fetch_proc->set_pred = stx_restore_pred_expr (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (obj_set_fetch_proc->set_pred == NULL)
	{
	  stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
	  return NULL;
	}
    }

  ptr = or_unpack_int (ptr, &i);
  obj_set_fetch_proc->ql_flag = (bool) i;

  return ptr;
}

static char *
stx_build_buildlist_proc (THREAD_ENTRY * thread_p, char *ptr, BUILDLIST_PROC_NODE * stx_build_list_proc)
{
  int flag_value;
  int offset;
  XASL_UNPACK_INFO *xasl_unpack_info = get_xasl_unpack_info_ptr (thread_p);

  stx_build_list_proc->output_columns = (DB_VALUE **) 0;
  stx_build_list_proc->upddel_oid_locator_ehids = NULL;
  stx_build_list_proc->gby_skip_state = NULL;
  stx_build_list_proc->upd_deferred_rows = NULL;

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      stx_build_list_proc->eptr_list = NULL;
    }
  else
    {
      stx_build_list_proc->eptr_list = stx_restore_xasl_node (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (stx_build_list_proc->eptr_list == NULL)
	{
	  goto error;
	}
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      stx_build_list_proc->groupby_list = NULL;
    }
  else
    {
      stx_build_list_proc->groupby_list = stx_restore_sort_list (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (stx_build_list_proc->groupby_list == NULL)
	{
	  goto error;
	}
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      stx_build_list_proc->after_groupby_list = NULL;
    }
  else
    {
      stx_build_list_proc->after_groupby_list =
	stx_restore_sort_list (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (stx_build_list_proc->after_groupby_list == NULL)
	{
	  goto error;
	}
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      stx_build_list_proc->push_list_id = NULL;
    }
  else
    {
      stx_build_list_proc->push_list_id = stx_restore_list_id (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (stx_build_list_proc->push_list_id == NULL)
	{
	  goto error;
	}
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      stx_build_list_proc->g_outptr_list = NULL;
    }
  else
    {
      stx_build_list_proc->g_outptr_list = stx_restore_outptr_list (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (stx_build_list_proc->g_outptr_list == NULL)
	{
	  goto error;
	}
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      stx_build_list_proc->g_regu_list = NULL;
    }
  else
    {
      stx_build_list_proc->g_regu_list =
	stx_restore_regu_variable_list (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (stx_build_list_proc->g_regu_list == NULL)
	{
	  goto error;
	}
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      stx_build_list_proc->g_val_list = NULL;
    }
  else
    {
      stx_build_list_proc->g_val_list = stx_restore_val_list (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (stx_build_list_proc->g_val_list == NULL)
	{
	  goto error;
	}
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      stx_build_list_proc->g_having_pred = NULL;
    }
  else
    {
      stx_build_list_proc->g_having_pred = stx_restore_pred_expr (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (stx_build_list_proc->g_having_pred == NULL)
	{
	  goto error;
	}
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      stx_build_list_proc->g_grbynum_pred = NULL;
    }
  else
    {
      stx_build_list_proc->g_grbynum_pred = stx_restore_pred_expr (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (stx_build_list_proc->g_grbynum_pred == NULL)
	{
	  goto error;
	}
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      stx_build_list_proc->g_grbynum_val = NULL;
    }
  else
    {
      stx_build_list_proc->g_grbynum_val = stx_restore_db_value (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (stx_build_list_proc->g_grbynum_val == NULL)
	{
	  goto error;
	}
      assert (stx_build_list_proc->g_grbynum_val->need_clear == false);
    }

  ptr = or_unpack_int (ptr, &flag_value);
  stx_build_list_proc->g_hash_eligible = (flag_value != 0);
  stx_build_list_proc->agg_hash_context =
    (AGGREGATE_HASH_CONTEXT *) stx_alloc_struct (thread_p, sizeof (*stx_build_list_proc->agg_hash_context));
  if (stx_build_list_proc->agg_hash_context == NULL)
    {
      goto error;
    }
  std::memset (stx_build_list_proc->agg_hash_context, 0, sizeof (*stx_build_list_proc->agg_hash_context));

  ptr = or_unpack_int (ptr, (int *) &stx_build_list_proc->g_first_tuple);
  ptr = or_unpack_int (ptr, (int *) &stx_build_list_proc->g_order_free);
  ptr = or_unpack_int (ptr, (int *) &stx_build_list_proc->g_hkey_size);

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      stx_build_list_proc->g_hk_scan_regu_list = NULL;
    }
  else
    {
      stx_build_list_proc->g_hk_scan_regu_list =
	stx_restore_regu_variable_list (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (stx_build_list_proc->g_hk_scan_regu_list == NULL)
	{
	  goto error;
	}
    }

  /* each hash key column compares in its compiled domain (qdata_agg_hkey_compare) */
  stx_build_list_proc->g_hk_compares = NULL;
  if (stx_build_list_proc->g_hash_eligible && stx_build_list_proc->g_hkey_size > 0)
    {
      const int n_keys = stx_build_list_proc->g_hkey_size;
      const TP_DOMAIN **compares = (const TP_DOMAIN **) stx_alloc_struct (thread_p, sizeof (TP_DOMAIN *) * n_keys);
      if (compares == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (TP_DOMAIN *) * n_keys);
	  goto error;
	}
      int k = 0;
      for (REGU_VARIABLE_LIST key = stx_build_list_proc->g_hk_scan_regu_list; k < n_keys; key = key->next)
	{
	  assert (key != NULL);
	  assert (domain_fixes_values (key->value.domain));
	  compares[k++] = key->value.domain;
	}
      stx_build_list_proc->g_hk_compares = compares;
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      stx_build_list_proc->g_hk_sort_regu_list = NULL;
    }
  else
    {
      stx_build_list_proc->g_hk_sort_regu_list =
	stx_restore_regu_variable_list (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (stx_build_list_proc->g_hk_sort_regu_list == NULL)
	{
	  goto error;
	}
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      stx_build_list_proc->g_scan_regu_list = NULL;
    }
  else
    {
      stx_build_list_proc->g_scan_regu_list =
	stx_restore_regu_variable_list (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (stx_build_list_proc->g_scan_regu_list == NULL)
	{
	  goto error;
	}
    }

  ptr = or_unpack_int (ptr, (int *) &stx_build_list_proc->g_func_count);
  ptr = or_unpack_int (ptr, (int *) &stx_build_list_proc->g_grbynum_flag);
  ptr = or_unpack_int (ptr, &flag_value);
  stx_build_list_proc->g_with_rollup = (flag_value != 0);

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      stx_build_list_proc->g_agg_list = NULL;
    }
  else
    {
      stx_build_list_proc->g_agg_list = stx_restore_aggregate_type (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (stx_build_list_proc->g_agg_list == NULL)
	{
	  goto error;
	}
    }

  ptr = or_unpack_int (ptr, &offset);
  if (stx_attach_agg_prog_image (thread_p, offset, stx_build_list_proc->g_agg_list) != NO_ERROR)
    {
      goto error;
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      stx_build_list_proc->a_eval_list = NULL;
    }
  else
    {
      stx_build_list_proc->a_eval_list =
	stx_restore_analytic_eval_type (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (stx_build_list_proc->a_eval_list == NULL)
	{
	  goto error;
	}
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      stx_build_list_proc->a_regu_list = NULL;
    }
  else
    {
      stx_build_list_proc->a_regu_list =
	stx_restore_regu_variable_list (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (stx_build_list_proc->a_regu_list == NULL)
	{
	  goto error;
	}
    }
  /* CBRD-27583: a LEAD / LAG / NTH_VALUE's offset and default, read through a_regu_list */
  ptr = stx_build_analytic_offsets (ptr, stx_build_list_proc);
  stx_plan_interpolation_sort_keys (stx_build_list_proc);

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      stx_build_list_proc->a_scan_regu_list = NULL;
    }
  else
    {
      stx_build_list_proc->a_scan_regu_list =
	stx_restore_regu_variable_list (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (stx_build_list_proc->a_scan_regu_list == NULL)
	{
	  goto error;
	}
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      stx_build_list_proc->a_outptr_list = NULL;
    }
  else
    {
      stx_build_list_proc->a_outptr_list = stx_restore_outptr_list (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (stx_build_list_proc->a_outptr_list == NULL)
	{
	  goto error;
	}
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      stx_build_list_proc->a_outptr_list_ex = NULL;
    }
  else
    {
      stx_build_list_proc->a_outptr_list_ex =
	stx_restore_outptr_list (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (stx_build_list_proc->a_outptr_list_ex == NULL)
	{
	  goto error;
	}
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      stx_build_list_proc->a_outptr_list_interm = NULL;
    }
  else
    {
      stx_build_list_proc->a_outptr_list_interm =
	stx_restore_outptr_list (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (stx_build_list_proc->a_outptr_list_interm == NULL)
	{
	  goto error;
	}
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      stx_build_list_proc->a_val_list = NULL;
    }
  else
    {
      stx_build_list_proc->a_val_list = stx_restore_val_list (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (stx_build_list_proc->a_val_list == NULL)
	{
	  goto error;
	}
    }

  return ptr;

error:
  stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
  return NULL;
}

/*
 * stx_attach_agg_prog_image () - CBRD-27361: the aggregate list's operand program XASL generation compiled
 *   (xts_save_agg_prog_image), set on the list head for its first evaluation
 *   return: NO_ERROR, or ER_FAILED out of memory
 *   offset(in): the image's offset in the stream, 0 for none
 *   agg_list(in): the list
 */
static int
stx_attach_agg_prog_image (THREAD_ENTRY * thread_p, int offset, AGGREGATE_TYPE * agg_list)
{
  XASL_UNPACK_INFO *xasl_unpack_info = get_xasl_unpack_info_ptr (thread_p);
  int size;

  if (offset == 0 || agg_list == NULL)
    {
      return NO_ERROR;
    }
  if (!stx_check_stream_range (thread_p, &xasl_unpack_info->packed_xasl[offset], OR_INT_SIZE))
    {
      return ER_FAILED;
    }
  (void) or_unpack_int (&xasl_unpack_info->packed_xasl[offset], &size);
  if (size > 0)
    {
      char *image;

      if (!stx_check_stream_range (thread_p, &xasl_unpack_info->packed_xasl[offset], OR_INT_SIZE + (INT64) size))
	{
	  return ER_FAILED;
	}
      image = stx_copy_prog_image (thread_p, &xasl_unpack_info->packed_xasl[offset + OR_INT_SIZE], size);

      if (image == NULL)
	{
	  stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
	  return ER_FAILED;
	}
      agg_list->operand_prog_image = image;
    }
  else
    {
      /* the operands keep their interpreted fetch */
      agg_list->operand_prog_image = "";
    }
  agg_list->operand_prog_image_size = size;
  return NO_ERROR;
}

static char *
stx_build_buildvalue_proc (THREAD_ENTRY * thread_p, char *ptr, BUILDVALUE_PROC_NODE * stx_build_value_proc)
{
  int flag_value;
  int offset;
  XASL_UNPACK_INFO *xasl_unpack_info = get_xasl_unpack_info_ptr (thread_p);

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      stx_build_value_proc->having_pred = NULL;
    }
  else
    {
      stx_build_value_proc->having_pred = stx_restore_pred_expr (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (stx_build_value_proc->having_pred == NULL)
	{
	  stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
	  return NULL;
	}
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      stx_build_value_proc->grbynum_val = NULL;
    }
  else
    {
      stx_build_value_proc->grbynum_val = stx_restore_db_value (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (stx_build_value_proc->grbynum_val == NULL)
	{
	  stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
	  return NULL;
	}
      assert (stx_build_value_proc->grbynum_val->need_clear == false);
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      stx_build_value_proc->agg_list = NULL;
    }
  else
    {
      stx_build_value_proc->agg_list = stx_restore_aggregate_type (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (stx_build_value_proc->agg_list == NULL)
	{
	  stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
	  return NULL;
	}
    }

  ptr = or_unpack_int (ptr, &offset);
  if (stx_attach_agg_prog_image (thread_p, offset, stx_build_value_proc->agg_list) != NO_ERROR)
    {
      return NULL;
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      stx_build_value_proc->outarith_list = NULL;
    }
  else
    {
      stx_build_value_proc->outarith_list = stx_restore_arith_type (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (stx_build_value_proc->outarith_list == NULL)
	{
	  stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
	  return NULL;
	}
    }

  ptr = or_unpack_int (ptr, &flag_value);
  stx_build_value_proc->is_always_false = (flag_value != 0);

  /* the copy of the last aggregated row lives with one execution (qexec_keep_last_row ()) */
  stx_build_value_proc->last_row = NULL;
  stx_build_value_proc->last_row_cnt = 0;
  stx_build_value_proc->last_row_kept = false;

  return ptr;
}

static char *
stx_build_mergelist_proc (THREAD_ENTRY * thread_p, char *ptr, MERGELIST_PROC_NODE * merge_list_info)
{
  int offset;
  XASL_UNPACK_INFO *xasl_unpack_info = get_xasl_unpack_info_ptr (thread_p);

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      merge_list_info->outer_xasl = NULL;
    }
  else
    {
      merge_list_info->outer_xasl = stx_restore_xasl_node (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (merge_list_info->outer_xasl == NULL)
	{
	  goto error;
	}
    }

  merge_list_info->outer_spec_list = stx_restore_access_spec_type (thread_p, &ptr, NULL);
  if (ptr == NULL)
    {
      stx_set_xasl_errcode (thread_p, ER_QPROC_INVALID_XASLNODE);
      return NULL;
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      merge_list_info->outer_val_list = NULL;
    }
  else
    {
      merge_list_info->outer_val_list = stx_restore_val_list (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (merge_list_info->outer_val_list == NULL)
	{
	  goto error;
	}
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      merge_list_info->inner_xasl = NULL;
    }
  else
    {
      merge_list_info->inner_xasl = stx_restore_xasl_node (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (merge_list_info->inner_xasl == NULL)
	{
	  goto error;
	}
    }

  merge_list_info->inner_spec_list = stx_restore_access_spec_type (thread_p, &ptr, NULL);

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      merge_list_info->inner_val_list = NULL;
    }
  else
    {
      merge_list_info->inner_val_list = stx_restore_val_list (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (merge_list_info->inner_val_list == NULL)
	{
	  goto error;
	}
    }

  ptr = stx_build_ls_merge_info (thread_p, ptr, &merge_list_info->ls_merge);
  merge_list_info->merge_compares = NULL;
  if (ptr == NULL)
    {
      return NULL;
    }

  /* CBRD-27583: each merge column pair's comparison the compiler decided from the two lists' column domains */
  if (merge_list_info->ls_merge.ls_column_cnt > 0 && merge_list_info->outer_xasl != NULL
      && merge_list_info->inner_xasl != NULL)
    {
      const int n_pairs = merge_list_info->ls_merge.ls_column_cnt;
      DOMAIN_COMPARE *compares = stx_alloc_compares (thread_p, n_pairs);
      if (compares == NULL)
	{
	  return NULL;
	}
      for (int k = 0; k < n_pairs; k++)
	{
	  bool by_type;
	  ptr = stx_unpack_compare (ptr, &compares[k], &by_type);
	  /* CBRD-27583: the compiler decides the comparison from the domains */
	  assert (by_type);
	}
      merge_list_info->merge_compares = compares;
    }

  return ptr;

error:
  stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
  return NULL;
}

/*
 * stx_build_hashbuild_proc () -
 *   return: The buffer pointer after the unpacked XASL node.
 *   thread_p(in): The current thread entry.
 *   ptr(in): The buffer pointer where the XASL node is packed.
 *   node_p(in): The pointer to the unpacked XASL node.
 */
static char *
stx_build_hashbuild_proc (THREAD_ENTRY * thread_p, char *ptr, HASHBUILD_PROC_NODE * node_p)
{
  int tmp = 0;
  INT64 mem_limit = 0;

  (void) thread_p;
  memset (node_p, 0, sizeof (HASHBUILD_PROC_NODE));
  node_p->stats.rtf_keys = -1;

  ptr = or_unpack_int (ptr, &node_p->key_cnt);
  ptr = or_unpack_int (ptr, &tmp);
  node_p->join_type = (JOIN_TYPE) tmp;
  ptr = or_unpack_int (ptr, &tmp);
  node_p->has_during_join_pred = (tmp != 0);
  ptr = or_unpack_int (ptr, &tmp);
  node_p->swapped = (tmp != 0);
  ptr = or_unpack_int64 (ptr, &mem_limit);
  node_p->mem_limit = (mem_limit > 0) ? (UINT64) mem_limit : 0ULL;

  return ptr;
}

static char *
stx_build_hash_probe_spec_type (THREAD_ENTRY * thread_p, char *ptr, HASH_PROBE_SPEC_TYPE * spec)
{
  XASL_UNPACK_INFO *xasl_unpack_info = get_xasl_unpack_info_ptr (thread_p);
  int offset = 0;
  int tmp = 0;
  int decided = 0;
  int error = NO_ERROR;

  memset (spec, 0, sizeof (HASH_PROBE_SPEC_TYPE));

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      error = ER_QPROC_INVALID_XASLNODE;
      stx_set_xasl_errcode (thread_p, error);
      goto exit_on_error;
    }
  spec->build_xasl = stx_restore_xasl_node (thread_p, &xasl_unpack_info->packed_xasl[offset]);
  if (spec->build_xasl == NULL || spec->build_xasl->type != HASHBUILD_PROC)
    {
      error = ER_QPROC_INVALID_XASLNODE;
      stx_set_xasl_errcode (thread_p, error);
      goto exit_on_error;
    }

  ptr = or_unpack_int (ptr, &tmp);
  spec->join_type = (JOIN_TYPE) tmp;
  ptr = or_unpack_int (ptr, &tmp);
  spec->swapped = (tmp != 0);
  ptr = or_unpack_int (ptr, &spec->key_cnt);

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0 || spec->key_cnt <= 0)
    {
      error = ER_QPROC_INVALID_XASLNODE;
      stx_set_xasl_errcode (thread_p, error);
      goto exit_on_error;
    }
  spec->probe_key_list = stx_restore_regu_variable_list (thread_p, &xasl_unpack_info->packed_xasl[offset]);
  if (spec->probe_key_list == NULL)
    {
      goto exit_on_error;
    }

  ptr = or_unpack_int (ptr, &spec->build_val_cnt);
  if (spec->build_val_cnt < 0)
    {
      error = ER_QPROC_INVALID_XASLNODE;
      stx_set_xasl_errcode (thread_p, error);
      goto exit_on_error;
    }
  if (spec->build_val_cnt > 0)
    {
      spec->build_val_pos = (int *) stx_alloc_struct (thread_p, sizeof (int) * spec->build_val_cnt);
      if (spec->build_val_pos == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (int) * spec->build_val_cnt);
	  goto exit_on_error;
	}
      for (int i = 0; i < spec->build_val_cnt; i++)
	{
	  ptr = or_unpack_int (ptr, &spec->build_val_pos[i]);
	}
    }

  spec->key_domains = (HJOIN_KEY_DOMAIN *) stx_alloc_struct (thread_p, sizeof (HJOIN_KEY_DOMAIN) * spec->key_cnt);
  if (spec->key_domains == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (HJOIN_KEY_DOMAIN) * spec->key_cnt);
      goto exit_on_error;
    }
  memset (spec->key_domains, 0, sizeof (HJOIN_KEY_DOMAIN) * spec->key_cnt);

  ptr = or_unpack_int (ptr, &decided);
  if (!decided)
    {
      error = domain_unresolved_error (-1, DB_TYPE_VARIABLE);
      stx_set_xasl_errcode (thread_p, error);
      goto exit_on_error;
    }

  for (int i = 0; i < spec->key_cnt; i++)
    {
      HJOIN_KEY_DOMAIN *kd = &spec->key_domains[i];
      int kinds = 0;

      ptr = stx_unpack_domain (thread_p, ptr, &kd->probe_dom);
      ptr = stx_unpack_domain (thread_p, ptr, &kd->build_dom);
      if (ptr == NULL || kd->probe_dom == NULL || kd->build_dom == NULL)
	{
	  goto exit_on_error;
	}
      ptr = or_unpack_int (ptr, &kinds);
      kd->probe_conv_kind = kinds & 0xFF;
      kd->build_conv_kind = (kinds >> 8) & 0xFF;
      if ((kinds >> 16) & 1)
	{
	  ptr = stx_unpack_domain (thread_p, ptr, &kd->common_dom);
	  if (ptr == NULL || kd->common_dom == NULL)
	    {
	      goto exit_on_error;
	    }
	}
      kd->probe_conv = hjoin_key_converter (kd->probe_conv_kind, TP_DOMAIN_TYPE (kd->probe_dom), kd->common_dom);
      kd->build_conv = hjoin_key_converter (kd->build_conv_kind, TP_DOMAIN_TYPE (kd->build_dom), kd->common_dom);
      ptr = stx_unpack_decided_compare (ptr, &kd->compare);
      if (ptr == NULL)
	{
	  goto exit_on_error;
	}

      assert ((kd->probe_conv_kind != DOMAIN_HASH_KEY_COERCED || TP_DOMAIN_TYPE (kd->probe_dom) == DB_TYPE_JSON)
	      && (kd->build_conv_kind != DOMAIN_HASH_KEY_COERCED || TP_DOMAIN_TYPE (kd->build_dom) == DB_TYPE_JSON));
    }

  spec->build_xasl->proc.hashbuild.key_domains = spec->key_domains;
  return ptr;

exit_on_error:
  if (error == NO_ERROR)
    {
      error = stx_get_xasl_errcode (thread_p);
      if (error == NO_ERROR)
	{
	  stx_set_xasl_errcode (thread_p, ER_QPROC_INVALID_XASLNODE);
	}
    }
  return NULL;
}

static char *
stx_build_ls_merge_info (THREAD_ENTRY * thread_p, char *ptr, QFILE_LIST_MERGE_INFO * list_merge_info)
{
  int tmp, offset;
  int single_fetch;
  XASL_UNPACK_INFO *xasl_unpack_info = get_xasl_unpack_info_ptr (thread_p);

  ptr = or_unpack_int (ptr, &tmp);
  list_merge_info->join_type = (JOIN_TYPE) tmp;

  ptr = or_unpack_int (ptr, &single_fetch);
  list_merge_info->single_fetch = (QPROC_SINGLE_FETCH) single_fetch;

  ptr = or_unpack_int (ptr, &list_merge_info->ls_column_cnt);

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0 || list_merge_info->ls_column_cnt == 0)
    {
      list_merge_info->ls_outer_column = NULL;
    }
  else
    {
      list_merge_info->ls_outer_column =
	stx_restore_int_array (thread_p, &xasl_unpack_info->packed_xasl[offset], list_merge_info->ls_column_cnt);
      if (list_merge_info->ls_outer_column == NULL)
	{
	  goto error;
	}
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0 || list_merge_info->ls_column_cnt == 0)
    {
      list_merge_info->ls_outer_unique = NULL;
    }
  else
    {
      list_merge_info->ls_outer_unique =
	stx_restore_int_array (thread_p, &xasl_unpack_info->packed_xasl[offset], list_merge_info->ls_column_cnt);
      if (list_merge_info->ls_outer_unique == NULL)
	{
	  goto error;
	}
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0 || list_merge_info->ls_column_cnt == 0)
    {
      list_merge_info->ls_inner_column = NULL;
    }
  else
    {
      list_merge_info->ls_inner_column =
	stx_restore_int_array (thread_p, &xasl_unpack_info->packed_xasl[offset], list_merge_info->ls_column_cnt);
      if (list_merge_info->ls_inner_column == NULL)
	{
	  goto error;
	}
    }

  ptr = or_unpack_int (ptr, &offset);
  if ((offset == 0) || (list_merge_info->ls_column_cnt == 0))
    {
      list_merge_info->ls_inner_unique = NULL;
    }
  else
    {
      list_merge_info->ls_inner_unique =
	stx_restore_int_array (thread_p, &xasl_unpack_info->packed_xasl[offset], list_merge_info->ls_column_cnt);
      if (list_merge_info->ls_inner_unique == NULL)
	{
	  goto error;
	}
    }

  ptr = or_unpack_int (ptr, &list_merge_info->ls_pos_cnt);

  ptr = or_unpack_int (ptr, &offset);
  if ((offset == 0) || (list_merge_info->ls_pos_cnt == 0))
    {
      list_merge_info->ls_pos_list = NULL;
    }
  else
    {
      list_merge_info->ls_pos_list =
	stx_restore_int_array (thread_p, &xasl_unpack_info->packed_xasl[offset], list_merge_info->ls_pos_cnt);
      if (list_merge_info->ls_pos_list == NULL)
	{
	  goto error;
	}
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0 || list_merge_info->ls_pos_cnt == 0)
    {
      list_merge_info->ls_outer_inner_list = NULL;
    }
  else
    {
      list_merge_info->ls_outer_inner_list =
	stx_restore_int_array (thread_p, &xasl_unpack_info->packed_xasl[offset], list_merge_info->ls_pos_cnt);
      if (list_merge_info->ls_outer_inner_list == NULL)
	{
	  goto error;
	}
    }

  return ptr;

error:
  stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
  return NULL;
}

static char *
stx_build_update_class_info (THREAD_ENTRY * thread_p, char *ptr, UPDDEL_CLASS_INFO * upd_cls)
{
  int offset = 0;
  int i;
  char *p;

  XASL_UNPACK_INFO *xasl_unpack_info = get_xasl_unpack_info_ptr (thread_p);

  /* num_subclasses */
  ptr = or_unpack_int (ptr, &upd_cls->num_subclasses);

  /* class_oid */
  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0 || upd_cls->num_subclasses == 0)
    {
      upd_cls->class_oid = NULL;
    }
  else
    {
      upd_cls->class_oid =
	stx_restore_OID_array (thread_p, &xasl_unpack_info->packed_xasl[offset], upd_cls->num_subclasses);
      if (upd_cls->class_oid == NULL)
	{
	  return NULL;
	}
    }

  /* class_hfid */
  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0 || upd_cls->num_subclasses == 0)
    {
      upd_cls->class_hfid = NULL;
    }
  else
    {
      upd_cls->class_hfid =
	stx_restore_hfid_array (thread_p, &xasl_unpack_info->packed_xasl[offset], upd_cls->num_subclasses);
      if (upd_cls->class_hfid == NULL)
	{
	  return NULL;
	}
    }

  /* num_attrs & att_id */
  ptr = or_unpack_int (ptr, &upd_cls->num_attrs);
  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0 || upd_cls->num_attrs == 0)
    {
      upd_cls->att_id = NULL;
    }
  else
    {
      upd_cls->att_id =
	stx_restore_int_array (thread_p, &xasl_unpack_info->packed_xasl[offset],
			       upd_cls->num_attrs * upd_cls->num_subclasses);
      if (upd_cls->att_id == NULL)
	{
	  return NULL;
	}
    }

  /* partition pruning info */
  ptr = or_unpack_int (ptr, &upd_cls->needs_pruning);
  /* has_uniques */
  ptr = or_unpack_int (ptr, &upd_cls->has_uniques);

  /* num_lobfile_attrs */
  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0 || upd_cls->num_subclasses == 0)
    {
      upd_cls->num_lobfile_attrs = NULL;
    }
  else
    {
      upd_cls->num_lobfile_attrs =
	stx_restore_int_array (thread_p, &xasl_unpack_info->packed_xasl[offset], upd_cls->num_subclasses);
      if (upd_cls->num_lobfile_attrs == NULL)
	{
	  return NULL;
	}
    }
  /* lobfile_attr_ids */
  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0 || upd_cls->num_subclasses == 0)
    {
      upd_cls->lobfile_attr_ids = NULL;
    }
  else if (upd_cls->num_lobfile_attrs == NULL)
    {
      /* CBRD-29142: the lists need their counts */
      stx_set_invalid_stream (thread_p);
      return NULL;
    }
  else
    {
      upd_cls->lobfile_attr_ids = (int **) stx_alloc_struct (thread_p, upd_cls->num_subclasses * sizeof (int *));
      if (!upd_cls->lobfile_attr_ids)
	{
	  stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
	  return NULL;
	}
      p = &xasl_unpack_info->packed_xasl[offset];
      if (!stx_check_stream_range (thread_p, p, (INT64) upd_cls->num_subclasses * OR_INT_SIZE))
	{
	  return NULL;
	}
      for (i = 0; i < upd_cls->num_subclasses; i++)
	{
	  p = or_unpack_int (p, &offset);
	  if (offset == 0 && upd_cls->num_lobfile_attrs[i] > 0)
	    {
	      /* CBRD-29142: a subclass with LOB columns must have their list; without it DELETE reads a NULL list */
	      stx_set_invalid_stream (thread_p);
	      return NULL;
	    }
	  if (offset == 0 || upd_cls->num_lobfile_attrs[i] == 0)
	    {
	      upd_cls->lobfile_attr_ids[i] = NULL;
	    }
	  else
	    {
	      upd_cls->lobfile_attr_ids[i] =
		stx_restore_int_array (thread_p, &xasl_unpack_info->packed_xasl[offset], upd_cls->num_lobfile_attrs[i]);
	      if (upd_cls->lobfile_attr_ids[i] == NULL)
		{
		  return NULL;
		}
	    }
	}
    }
  /* make sure num_lobfile_attrs and lobfile_attr_ids are both NULL or are both not NULL */
  assert ((upd_cls->num_lobfile_attrs && upd_cls->lobfile_attr_ids)
	  || (!upd_cls->num_lobfile_attrs && !upd_cls->lobfile_attr_ids));

  /* num_extra_assign_reev & mvcc_extra_assign_reev */
  ptr = or_unpack_int (ptr, &upd_cls->num_extra_assign_reev);
  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0 || upd_cls->num_extra_assign_reev == 0)
    {
      upd_cls->mvcc_extra_assign_reev = NULL;
    }
  else
    {
      upd_cls->mvcc_extra_assign_reev =
	stx_restore_int_array (thread_p, &xasl_unpack_info->packed_xasl[offset], upd_cls->num_extra_assign_reev);
      if (upd_cls->mvcc_extra_assign_reev == NULL)
	{
	  return NULL;
	}
    }

  return ptr;
}

static UPDDEL_CLASS_INFO *
stx_restore_update_class_info_array (THREAD_ENTRY * thread_p, char *ptr, int num_classes)
{
  int idx;
  UPDDEL_CLASS_INFO *classes = NULL;

  if (!stx_check_stream_range (thread_p, ptr, (INT64) num_classes * OR_INT_SIZE))
    {
      return NULL;
    }

  classes = (UPDDEL_CLASS_INFO *) stx_alloc_struct (thread_p, sizeof (*classes) * num_classes);
  if (classes == NULL)
    {
      stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
      return NULL;
    }

  for (idx = 0; idx < num_classes; idx++)
    {
      ptr = stx_build_update_class_info (thread_p, ptr, &classes[idx]);
      if (ptr == NULL)
	{
	  return NULL;
	}
    }

  return classes;
}

static char *
stx_build_update_assignment (THREAD_ENTRY * thread_p, char *ptr, UPDATE_ASSIGNMENT * assign)
{
  int offset = 0;
  XASL_UNPACK_INFO *xasl_unpack_info_p = get_xasl_unpack_info_ptr (thread_p);

  /* cls_idx */
  ptr = or_unpack_int (ptr, &assign->cls_idx);

  /* att_idx */
  ptr = or_unpack_int (ptr, &assign->att_idx);

  /* constant */
  assign->clear_value_at_clone_decache = false;
  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      assign->constant = NULL;
    }
  else
    {
      assign->constant = stx_restore_db_value (thread_p, &xasl_unpack_info_p->packed_xasl[offset]);
      if (assign->constant == NULL)
	{
	  return NULL;
	}
      if (xasl_unpack_info_p->use_xasl_clone && !db_value_is_null (assign->constant))
	{
	  assign->clear_value_at_clone_decache = true;
	}
    }

  /* regu_var */
  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      assign->regu_var = NULL;
    }
  else
    {
      assign->regu_var = stx_restore_regu_variable (thread_p, &xasl_unpack_info_p->packed_xasl[offset]);
      if (assign->regu_var == NULL)
	{
	  return NULL;
	}
    }

  /* domain; the converter is planned where the value's domain is known (stx_plan_assignment) */
  ptr = stx_unpack_domain (thread_p, ptr, &assign->domain);
  assign->value_type = DB_TYPE_VARIABLE;
  assign->conv = NULL;

  return ptr;
}

static UPDATE_ASSIGNMENT *
stx_restore_update_assignment_array (THREAD_ENTRY * thread_p, char *ptr, int num_assigns)
{
  int idx;
  UPDATE_ASSIGNMENT *assigns = NULL;

  if (!stx_check_stream_range (thread_p, ptr, (INT64) num_assigns * OR_INT_SIZE))
    {
      return NULL;
    }

  assigns = (UPDATE_ASSIGNMENT *) stx_alloc_struct (thread_p, sizeof (*assigns) * num_assigns);
  if (assigns == NULL)
    {
      stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
      return NULL;
    }

  for (idx = 0; idx < num_assigns; idx++)
    {
      ptr = stx_build_update_assignment (thread_p, ptr, &assigns[idx]);
      if (ptr == NULL)
	{
	  return NULL;
	}
    }

  return assigns;
}

static ODKU_INFO *
stx_restore_odku_info (THREAD_ENTRY * thread_p, char *ptr)
{
  ODKU_INFO *odku_info = NULL;
  int offset;

  if (!stx_check_stream_range (thread_p, ptr, OR_INT_SIZE))
    {
      return NULL;
    }

  XASL_UNPACK_INFO *xasl_unpack_info = get_xasl_unpack_info_ptr (thread_p);

  odku_info = (ODKU_INFO *) stx_alloc_struct (thread_p, sizeof (ODKU_INFO));
  if (odku_info == NULL)
    {
      stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
      return NULL;
    }

  /* num_assigns */
  ptr = or_unpack_int (ptr, &odku_info->num_assigns);

  /* attr_ids */
  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      odku_info->attr_ids = NULL;
    }
  else
    {
      odku_info->attr_ids =
	stx_restore_int_array (thread_p, &xasl_unpack_info->packed_xasl[offset], odku_info->num_assigns);
      if (odku_info->attr_ids == NULL)
	{
	  return NULL;
	}
    }

  /* assignments */
  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      odku_info->assignments = NULL;
    }
  else
    {
      odku_info->assignments =
	stx_restore_update_assignment_array (thread_p, &xasl_unpack_info->packed_xasl[offset], odku_info->num_assigns);
      if (odku_info->assignments == NULL)
	{
	  return NULL;
	}
      for (int i = 0; i < odku_info->num_assigns; i++)
	{
	  UPDATE_ASSIGNMENT *assign = &odku_info->assignments[i];
	  stx_plan_assignment (assign, assign->constant != NULL ? DB_VALUE_DOMAIN_TYPE (assign->constant)
			       : stx_value_type_of (assign->regu_var != NULL ? assign->regu_var->domain : NULL));
	}
    }

  /* constraint predicate */
  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      odku_info->cons_pred = NULL;
    }
  else
    {
      odku_info->cons_pred = stx_restore_pred_expr (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (odku_info->cons_pred == NULL)
	{
	  return NULL;
	}
    }

  /* cache attr info */
  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      odku_info->attr_info = NULL;
    }
  else
    {
      odku_info->attr_info = stx_restore_cache_attrinfo (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (odku_info->attr_info == NULL)
	{
	  return NULL;
	}
    }

  return odku_info;
}

static char *
stx_build_update_proc (THREAD_ENTRY * thread_p, char *ptr, UPDATE_PROC_NODE * update_info)
{
  int flag_value;
  int offset;
  XASL_UNPACK_INFO *xasl_unpack_info = get_xasl_unpack_info_ptr (thread_p);

  /* classes */
  ptr = or_unpack_int (ptr, &update_info->num_classes);
  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0 || update_info->num_classes == 0)
    {
      /* the remote UPDATE + local subquery sink has no local class, as the DELETE sink does not */
      update_info->classes = NULL;
    }
  else
    {
      update_info->classes =
	stx_restore_update_class_info_array (thread_p, &xasl_unpack_info->packed_xasl[offset],
					     update_info->num_classes);
      if (update_info->classes == NULL)
	{
	  goto error;
	}
    }

  /* assigns */
  ptr = or_unpack_int (ptr, &update_info->num_assigns);
  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0 || update_info->num_classes == 0)
    {
      update_info->assigns = NULL;
    }
  else
    {
      update_info->assigns =
	stx_restore_update_assignment_array (thread_p, &xasl_unpack_info->packed_xasl[offset],
					     update_info->num_assigns);
      if (update_info->assigns == NULL)
	{
	  goto error;
	}
    }

  /* cons_pred */
  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      update_info->cons_pred = NULL;
    }
  else
    {
      update_info->cons_pred = stx_restore_pred_expr (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (update_info->cons_pred == NULL)
	{
	  goto error;
	}
    }

  ptr = or_unpack_int (ptr, &update_info->wait_msecs);
  ptr = or_unpack_int (ptr, &flag_value);
  update_info->no_logging = (flag_value != 0);
  ptr = or_unpack_int (ptr, &flag_value);
  update_info->no_supplemental_log = (flag_value != 0);
  ptr = or_unpack_int (ptr, &update_info->num_orderby_keys);

  /* restore MVCC condition reevaluation data */
  ptr = or_unpack_int (ptr, &update_info->num_assign_reev_classes);
  ptr = or_unpack_int (ptr, &update_info->num_reev_classes);
  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0 || update_info->num_reev_classes == 0)
    {
      update_info->mvcc_reev_classes = NULL;
    }
  else
    {
      update_info->mvcc_reev_classes =
	stx_restore_int_array (thread_p, &xasl_unpack_info->packed_xasl[offset], update_info->num_reev_classes);
      if (update_info->mvcc_reev_classes == NULL)
	{
	  goto error;
	}
    }

  /* remote UPDATE + local subquery sink fields */
  ptr = stx_restore_remote_dml_sink (thread_p, ptr, &update_info->sink);

  update_info->remote_set_text = stx_restore_string (thread_p, ptr);
  ptr = or_unpack_int (ptr, &update_info->remote_num_set_binds);

  return ptr;

error:
  stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
  return NULL;
}

/*
 * stx_restore_remote_dml_sink () - restore the common DBLink remote push-sink fields (is_remote flag +
 *   url/user/pwd/table_name + the remote WHERE key column and operator + the USING INDEX clause), shared
 *   by the INSERT SELECT,
 *   DELETE and UPDATE local-subquery procs, and the MERGE local-source proc.
 *   return: advanced ptr
 */
static char *
stx_restore_remote_dml_sink (THREAD_ENTRY * thread_p, char *ptr, REMOTE_DML_SINK * sink)
{
  int is_remote;

  ptr = or_unpack_int (ptr, &is_remote);
  sink->is_remote = (bool) is_remote;

  sink->url = stx_restore_string (thread_p, ptr);
  sink->user = stx_restore_string (thread_p, ptr);
  sink->pwd = stx_restore_string (thread_p, ptr);
  sink->table_name = stx_restore_string (thread_p, ptr);
  sink->remote_key_col = stx_restore_string (thread_p, ptr);
  sink->remote_op = stx_restore_string (thread_p, ptr);
  sink->remote_key_cast_type = stx_restore_string (thread_p, ptr);
  sink->remote_using_index = stx_restore_string (thread_p, ptr);

  return ptr;
}

static char *
stx_build_delete_proc (THREAD_ENTRY * thread_p, char *ptr, DELETE_PROC_NODE * delete_info)
{
  int offset;
  XASL_UNPACK_INFO *xasl_unpack_info = get_xasl_unpack_info_ptr (thread_p);

  ptr = or_unpack_int (ptr, &delete_info->num_classes);

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0 || delete_info->num_classes == 0)
    {
      delete_info->classes = NULL;
    }
  else
    {
      delete_info->classes =
	stx_restore_update_class_info_array (thread_p, &xasl_unpack_info->packed_xasl[offset],
					     delete_info->num_classes);
      if (delete_info->classes == NULL)
	{
	  goto error;
	}
    }

  ptr = or_unpack_int (ptr, &delete_info->wait_msecs);
  ptr = or_unpack_int (ptr, &delete_info->no_logging);
  ptr = or_unpack_int (ptr, &delete_info->no_supplemental_log);

  /* restore MVCC condition reevaluation data */
  ptr = or_unpack_int (ptr, &delete_info->num_reev_classes);
  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0 || delete_info->num_reev_classes == 0)
    {
      delete_info->mvcc_reev_classes = NULL;
    }
  else
    {
      delete_info->mvcc_reev_classes =
	stx_restore_int_array (thread_p, &xasl_unpack_info->packed_xasl[offset], delete_info->num_reev_classes);
      if (delete_info->mvcc_reev_classes == NULL)
	{
	  goto error;
	}
    }

  /* remote DELETE + local subquery sink fields */
  ptr = stx_restore_remote_dml_sink (thread_p, ptr, &delete_info->sink);

  return ptr;

error:
  stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
  return NULL;
}

static char *
stx_build_insert_proc (THREAD_ENTRY * thread_p, char *ptr, INSERT_PROC_NODE * insert_info)
{
  int flag_value;
  int offset;
  int i;
  XASL_UNPACK_INFO *xasl_unpack_info = get_xasl_unpack_info_ptr (thread_p);

  ptr = or_unpack_oid (ptr, &insert_info->class_oid);

  ptr = or_unpack_hfid (ptr, &insert_info->class_hfid);

  ptr = or_unpack_int (ptr, &insert_info->num_vals);

  ptr = or_unpack_int (ptr, &insert_info->num_default_expr);

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0 || insert_info->num_vals == 0)
    {
      insert_info->att_id = NULL;
    }
  else
    {
      insert_info->att_id =
	stx_restore_int_array (thread_p, &xasl_unpack_info->packed_xasl[offset], insert_info->num_vals);
      if (insert_info->att_id == NULL)
	{
	  goto error;
	}
    }

  /* Make space for the subquery values. */
  insert_info->vals = (DB_VALUE **) stx_alloc_struct (thread_p, sizeof (DB_VALUE *) * insert_info->num_vals);
  if (insert_info->num_vals)
    {
      if (insert_info->vals == NULL)
	{
	  goto error;
	}
      for (i = 0; i < insert_info->num_vals; ++i)
	{
	  insert_info->vals[i] = (DB_VALUE *) 0;
	}
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      insert_info->cons_pred = NULL;
    }
  else
    {
      insert_info->cons_pred = stx_restore_pred_expr (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (insert_info->cons_pred == NULL)
	{
	  goto error;
	}
    }

  ptr = or_unpack_int (ptr, &flag_value);
  insert_info->has_uniques = (flag_value != 0);
  ptr = or_unpack_int (ptr, &insert_info->wait_msecs);
  ptr = or_unpack_int (ptr, &flag_value);
  insert_info->no_logging = (flag_value != 0);
  ptr = or_unpack_int (ptr, &flag_value);
  insert_info->do_replace = (flag_value != 0);
  ptr = or_unpack_int (ptr, &insert_info->pruning_type);

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      insert_info->odku = NULL;
    }
  else
    {
      insert_info->odku = stx_restore_odku_info (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (insert_info->odku == NULL)
	{
	  return NULL;
	}
    }

  ptr = or_unpack_int (ptr, &insert_info->num_val_lists);
  if (insert_info->num_val_lists == 0)
    {
      insert_info->valptr_lists = NULL;
    }
  else
    {
      assert (insert_info->num_val_lists > 0);

      insert_info->valptr_lists =
	(OUTPTR_LIST **) stx_alloc_struct (thread_p, sizeof (OUTPTR_LIST *) * insert_info->num_val_lists);
      if (insert_info->valptr_lists == NULL)
	{
	  stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
	  return NULL;
	}
      for (i = 0; i < insert_info->num_val_lists; i++)
	{
	  ptr = or_unpack_int (ptr, &offset);
	  if (ptr == 0)
	    {
	      assert (0);
	      return NULL;
	    }
	  else
	    {
	      insert_info->valptr_lists[i] = stx_restore_outptr_list (thread_p, &xasl_unpack_info->packed_xasl[offset]);
	      if (insert_info->valptr_lists[i] == NULL)
		{
		  return NULL;
		}
	    }
	}
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      insert_info->obj_oid = NULL;
    }
  else
    {
      insert_info->obj_oid = stx_restore_db_value (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (insert_info->obj_oid == NULL)
	{
	  return NULL;
	}
      assert (insert_info->obj_oid->need_clear == false);
    }

  /* remote INSERT SELECT fields */
  ptr = stx_restore_remote_dml_sink (thread_p, ptr, &insert_info->sink);

  ptr = or_unpack_int (ptr, &insert_info->remote_num_attrs);
  if (insert_info->remote_num_attrs == 0)
    {
      insert_info->remote_attr_names = NULL;
    }
  else
    {
      insert_info->remote_attr_names =
	(char **) stx_alloc_struct (thread_p, sizeof (char *) * insert_info->remote_num_attrs);
      if (insert_info->remote_attr_names == NULL)
	{
	  stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
	  return NULL;
	}
      for (i = 0; i < insert_info->remote_num_attrs; i++)
	{
	  insert_info->remote_attr_names[i] = stx_restore_string (thread_p, ptr);
	}
    }

  ptr = or_unpack_int (ptr, &insert_info->remote_num_odku);
  ptr = or_unpack_int (ptr, &insert_info->remote_odku_val_start);
  ptr = or_unpack_int (ptr, &insert_info->remote_num_odku_bound);
  if (insert_info->remote_num_odku == 0)
    {
      insert_info->remote_odku_cols = NULL;
      insert_info->remote_odku_exprs = NULL;
    }
  else
    {
      insert_info->remote_odku_cols =
	(char **) stx_alloc_struct (thread_p, sizeof (char *) * insert_info->remote_num_odku);
      insert_info->remote_odku_exprs =
	(char **) stx_alloc_struct (thread_p, sizeof (char *) * insert_info->remote_num_odku);
      if (insert_info->remote_odku_cols == NULL || insert_info->remote_odku_exprs == NULL)
	{
	  stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
	  return NULL;
	}
      for (i = 0; i < insert_info->remote_num_odku; i++)
	{
	  insert_info->remote_odku_cols[i] = stx_restore_string (thread_p, ptr);
	  insert_info->remote_odku_exprs[i] = stx_restore_string (thread_p, ptr);
	}
    }

  ptr = or_unpack_int (ptr, &offset);
  insert_info->att_domains = NULL;
  if (offset != 0 && insert_info->num_vals > 0)
    {
      insert_info->att_domains =
	stx_restore_domain_array (thread_p, &xasl_unpack_info->packed_xasl[offset], insert_info->num_vals);
      if (insert_info->att_domains == NULL)
	{
	  return NULL;
	}
    }
  /* planned with the node's value list (stx_plan_insert_assignments) */
  insert_info->value_types = NULL;
  insert_info->convs = NULL;

  ptr = or_unpack_int (ptr, &insert_info->num_default_slots);
  if (insert_info->num_default_slots == 0)
    {
      insert_info->default_slots = NULL;
    }
  else
    {
      insert_info->default_slots =
	(INSERT_DEFAULT_SLOT *) stx_alloc_struct (thread_p,
						  sizeof (INSERT_DEFAULT_SLOT) * insert_info->num_default_slots);
      if (insert_info->default_slots == NULL)
	{
	  goto error;
	}
      for (i = 0; i < insert_info->num_default_slots; i++)
	{
	  int volatility;

	  ptr = or_unpack_int (ptr, &insert_info->default_slots[i].att_index);
	  ptr = or_unpack_int (ptr, &volatility);
	  insert_info->default_slots[i].volatility = (PT_VOLATILITY) volatility;
	  ptr = or_unpack_int (ptr, &offset);
	  insert_info->default_slots[i].expr =
	    stx_restore_regu_variable (thread_p, &xasl_unpack_info->packed_xasl[offset]);
	  if (insert_info->default_slots[i].expr == NULL)
	    {
	      return NULL;
	    }
	  ptr = or_unpack_int (ptr, &offset);
	  if (offset == 0)
	    {
	      insert_info->default_slots[i].value = NULL;
	    }
	  else
	    {
	      insert_info->default_slots[i].value =
		stx_restore_db_value (thread_p, &xasl_unpack_info->packed_xasl[offset]);
	      if (insert_info->default_slots[i].value == NULL)
		{
		  return NULL;
		}
	    }
	}
    }

  return ptr;

error:
  stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
  return NULL;
}

/* CBRD-27583: the type a value of the domain comes in, VARIABLE for one the compiler does not know */
static DB_TYPE
stx_value_type_of (const TP_DOMAIN * domain)
{
  return domain == NULL || domain_is_variable (domain) ? DB_TYPE_VARIABLE : TP_DOMAIN_TYPE (domain);
}

/*
 * stx_plan_assignment () - CBRD-27583: an assignment's converter of the type its value comes in into the
 *   attribute's domain (ASSIGN); none for NULL and for a type the compiler does not know, whose rows look it up
 */
static void
stx_plan_assignment (UPDATE_ASSIGNMENT * assign, DB_TYPE value_type)
{
  assign->value_type = value_type;
  assign->conv = assign->domain == NULL || value_type == DB_TYPE_VARIABLE || value_type == DB_TYPE_NULL ? NULL
    : tp_value_find_converter (value_type, assign->domain, DOMAIN_CONVERT_ASSIGN);
}

/*
 * stx_plan_limit_converter () - CBRD-27583: the converter of a limit's values of type - a key limit, a sort
 *   limit, an ORDERBY_NUM or INST_NUM bound, of its regu's type - into the integer domain its reader coerces it into
 *   (IMPLICIT, as tp_value_coerce); none for a limit of that type and for a type the compiler does not know
 */
static TP_VALUE_CONVERTER
stx_plan_limit_converter (DB_TYPE type, const TP_DOMAIN * target)
{
  return type == DB_TYPE_VARIABLE || type == DB_TYPE_NULL || type == TP_DOMAIN_TYPE (target) ? NULL
    : tp_value_find_converter (type, target, DOMAIN_CONVERT_IMPLICIT);
}

/*
 * stx_plan_bound_conversion () - CBRD-27583: an upper bound term's conversion of its bound, of type source,
 *   into target (an ORDERBY_NUM bound or an INST_NUM limit into BIGINT), set on the term
 *   return: false with the unpack error set
 */
static bool
stx_plan_bound_conversion (THREAD_ENTRY * thread_p, COMP_EVAL_TERM * term, DB_TYPE source, const TP_DOMAIN * target)
{
  DOMAIN_BOUND_CONVERSION *conversion =
    (DOMAIN_BOUND_CONVERSION *) stx_alloc_struct (thread_p, (int) sizeof (DOMAIN_BOUND_CONVERSION));
  if (conversion == NULL)
    {
      stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
      return false;
    }
  conversion->source = source;
  conversion->conv = stx_plan_limit_converter (source, target);
  term->bound_conversion = conversion;
  return true;
}

/*
 * stx_plan_update_assignments () - CBRD-27583: an UPDATE's converters, from the domains of the slots of the
 *   node's value list its scan of the SELECT's list fills - after the OID - class OID pairs of its classes and of
 *   the other classes its MVCC reevaluation reads, and a MERGE's should_delete, as qexec_execute_update walks them -
 *   or of a constant
 */
static void
stx_plan_update_assignments (XASL_NODE * xasl, bool has_delete)
{
  UPDATE_PROC_NODE *update = &xasl->proc.update;
  /* not the SELECT's outptr_list: a multi-table UPDATE's SELECT groups by the OIDs and lists its g_outptr_list */
  QPROC_DB_VALUE_LIST slot = xasl->val_list != NULL ? xasl->val_list->valp : NULL;
  /* not the SELECT's upd_del_class_cnt, 0 in an UPDATE with a session variable */
  int reev_idx = 0;
  for (int c = 0; c < update->num_classes; c++)
    {
      slot = slot != NULL && slot->next != NULL ? slot->next->next : NULL;
      if (reev_idx < update->num_reev_classes && update->mvcc_reev_classes[reev_idx] == c)
	{
	  reev_idx++;
	}
    }
  for (; reev_idx < update->num_reev_classes; reev_idx++)
    {
      slot = slot != NULL && slot->next != NULL ? slot->next->next : NULL;
    }
  if (has_delete && slot != NULL)
    {
      slot = slot->next;
    }
  for (int i = 0; i < update->num_assigns; i++)
    {
      UPDATE_ASSIGNMENT *assign = &update->assigns[i];
      if (assign->constant != NULL)
	{
	  stx_plan_assignment (assign, DB_VALUE_DOMAIN_TYPE (assign->constant));
	  continue;
	}
      stx_plan_assignment (assign, stx_value_type_of (slot != NULL ? slot->dom : NULL));
      slot = slot != NULL ? slot->next : NULL;
    }
}

/*
 * stx_plan_insert_assignments () - CBRD-27583: an INSERT's converters of each value into its attribute's
 *   domain: a default comes in the attribute's domain (a DEFAULT slot casts its value into it), a row of values
 *   from its regus, a SELECT's (and a MERGE's) from the slots of the node's value list its scan fills
 *   return: NO_ERROR, or ER_FAILED out of memory
 */
static int
stx_plan_insert_assignments (THREAD_ENTRY * thread_p, XASL_NODE * xasl)
{
  INSERT_PROC_NODE *insert = &xasl->proc.insert;
  if (insert->num_vals == 0 || insert->att_domains == NULL)
    {
      return NO_ERROR;
    }
  const bool from_select = xasl->spec_list != NULL;
  const int rows = from_select || insert->num_val_lists == 0 ? 1 : insert->num_val_lists;
  insert->value_types = (DB_TYPE *) stx_alloc_struct (thread_p, sizeof (DB_TYPE) * rows * insert->num_vals);
  insert->convs =
    (TP_VALUE_CONVERTER *) stx_alloc_struct (thread_p, sizeof (TP_VALUE_CONVERTER) * rows * insert->num_vals);
  if (insert->value_types == NULL || insert->convs == NULL)
    {
      stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
      return ER_FAILED;
    }
  for (int r = 0; r < rows; r++)
    {
      REGU_VARIABLE_LIST regu = !from_select && insert->num_val_lists > 0 ? insert->valptr_lists[r]->valptrp : NULL;
      QPROC_DB_VALUE_LIST slot = from_select && xasl->val_list != NULL ? xasl->val_list->valp : NULL;
      for (int k = 0; k < insert->num_vals; k++)
	{
	  const TP_DOMAIN *domain = insert->att_domains[k];
	  DB_TYPE value_type = stx_value_type_of (domain);
	  if (k >= insert->num_default_expr)
	    {
	      value_type = stx_value_type_of (regu != NULL ? regu->value.domain : slot != NULL ? slot->dom : NULL);
	      regu = regu != NULL ? regu->next : NULL;
	      slot = slot != NULL ? slot->next : NULL;
	    }
	  insert->value_types[r * insert->num_vals + k] = value_type;
	  insert->convs[r * insert->num_vals + k] = value_type == DB_TYPE_VARIABLE || value_type == DB_TYPE_NULL ? NULL
	    : tp_value_find_converter (value_type, domain, DOMAIN_CONVERT_ASSIGN);
	}
    }
  return NO_ERROR;
}

static char *
stx_build_merge_proc (THREAD_ENTRY * thread_p, char *ptr, MERGE_PROC_NODE * merge_info)
{
  int offset, i;
  XASL_UNPACK_INFO *xasl_unpack_info = get_xasl_unpack_info_ptr (thread_p);
  int tmp;

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      merge_info->update_xasl = NULL;
    }
  else
    {
      merge_info->update_xasl = stx_restore_xasl_node (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (merge_info->update_xasl == NULL)
	{
	  goto error;
	}
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      merge_info->insert_xasl = NULL;
    }
  else
    {
      merge_info->insert_xasl = stx_restore_xasl_node (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (merge_info->insert_xasl == NULL)
	{
	  goto error;
	}
    }

  ptr = or_unpack_int (ptr, &tmp);
  merge_info->has_delete = (bool) tmp;
  if (merge_info->has_delete && merge_info->update_xasl != NULL)
    {
      /* the UPDATE's SELECT carries should_delete before the values assigned */
      stx_plan_update_assignments (merge_info->update_xasl, true);
    }

  /* remote MERGE + local source sink fields */
  ptr = stx_restore_remote_dml_sink (thread_p, ptr, &merge_info->sink);

  merge_info->remote_target_alias = stx_restore_string (thread_p, ptr);
  merge_info->remote_source_alias = stx_restore_string (thread_p, ptr);
  merge_info->remote_clause_text = stx_restore_string (thread_p, ptr);

  ptr = or_unpack_int (ptr, &merge_info->remote_num_binds);
  if (merge_info->remote_num_binds < 0)
    {
      /* packing never writes a negative count */
      assert (false);
      stx_set_xasl_errcode (thread_p, ER_QPROC_INVALID_XASLNODE);
      return NULL;
    }
  else if (merge_info->remote_num_binds == 0)
    {
      merge_info->remote_bind_cast = NULL;
    }
  else
    {
      merge_info->remote_bind_cast =
	(char **) stx_alloc_struct (thread_p, sizeof (char *) * merge_info->remote_num_binds);
      if (merge_info->remote_bind_cast == NULL)
	{
	  goto error;
	}
      for (i = 0; i < merge_info->remote_num_binds; i++)
	{
	  merge_info->remote_bind_cast[i] = stx_restore_string (thread_p, ptr);
	}
    }

  /* Packing writes the per-column and per-key arrays whenever their count is non-zero.
   * A zero offset with a count means the stream is not what was packed. */
  ptr = or_unpack_int (ptr, &offset);
  if (merge_info->remote_num_binds == 0)
    {
      merge_info->remote_bind_char_len = NULL;
    }
  else if (offset == 0)
    {
      assert (false);
      stx_set_xasl_errcode (thread_p, ER_QPROC_INVALID_XASLNODE);
      return NULL;
    }
  else
    {
      merge_info->remote_bind_char_len =
	stx_restore_int_array (thread_p, &xasl_unpack_info->packed_xasl[offset], merge_info->remote_num_binds);
      if (merge_info->remote_bind_char_len == NULL)
	{
	  goto error;
	}
    }

  ptr = or_unpack_int (ptr, &merge_info->remote_num_keys);
  ptr = or_unpack_int (ptr, &offset);
  if (merge_info->remote_num_keys < 0)
    {
      /* packing never writes a negative count */
      assert (false);
      stx_set_xasl_errcode (thread_p, ER_QPROC_INVALID_XASLNODE);
      return NULL;
    }
  else if (merge_info->remote_num_keys == 0)
    {
      merge_info->remote_key_pos = NULL;
    }
  else if (offset == 0)
    {
      assert (false);
      stx_set_xasl_errcode (thread_p, ER_QPROC_INVALID_XASLNODE);
      return NULL;
    }
  else
    {
      merge_info->remote_key_pos =
	stx_restore_int_array (thread_p, &xasl_unpack_info->packed_xasl[offset], merge_info->remote_num_keys);
      if (merge_info->remote_key_pos == NULL)
	{
	  goto error;
	}
    }

  return ptr;

error:
  stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
  return NULL;
}

static char *
stx_build_cte_proc (THREAD_ENTRY * thread_p, char *ptr, CTE_PROC_NODE * cte_info)
{
  int offset;
  XASL_UNPACK_INFO *xasl_unpack_info = get_xasl_unpack_info_ptr (thread_p);

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      cte_info->non_recursive_part = NULL;	/* may have false_where */
    }
  else
    {
      cte_info->non_recursive_part = stx_restore_xasl_node (thread_p, &xasl_unpack_info->packed_xasl[offset]);

      if (cte_info->non_recursive_part == NULL)
	{
	  goto error;
	}
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      cte_info->recursive_part = NULL;
    }
  else
    {
      cte_info->recursive_part = stx_restore_xasl_node (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (cte_info->recursive_part == NULL)
	{
	  goto error;
	}
    }

  return ptr;

error:
  stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
  return NULL;
}

static char *
stx_build_outptr_list (THREAD_ENTRY * thread_p, char *ptr, OUTPTR_LIST * outptr_list)
{
  int offset;
  XASL_UNPACK_INFO *xasl_unpack_info = get_xasl_unpack_info_ptr (thread_p);

  outptr_list->eval_prog = NULL;
  outptr_list->eval_prog_idx = NULL;
  outptr_list->eval_prog_state = 0;
  outptr_list->eval_prog_row_ready = false;
  outptr_list->eval_prog_row_external = false;
  outptr_list->eval_prog_share_spec = NULL;
  outptr_list->eval_prog_image = NULL;
  outptr_list->eval_prog_image_size = 0;

  ptr = or_unpack_int (ptr, &outptr_list->valptr_cnt);

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      outptr_list->valptrp = NULL;
    }
  else
    {
      outptr_list->valptrp = stx_restore_regu_variable_list (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (outptr_list->valptrp == NULL)
	{
	  stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
	  return NULL;
	}
    }

  /* CBRD-27361: the program compiled at XASL generation (xts_save_valptr_prog_image), bound on its first evaluation */
  ptr = or_unpack_int (ptr, &offset);
  if (offset != 0)
    {
      int size;

      if (!stx_check_stream_range (thread_p, &xasl_unpack_info->packed_xasl[offset], OR_INT_SIZE))
	{
	  return NULL;
	}
      (void) or_unpack_int (&xasl_unpack_info->packed_xasl[offset], &size);
      if (size > 0)
	{
	  char *image;

	  if (!stx_check_stream_range (thread_p, &xasl_unpack_info->packed_xasl[offset], OR_INT_SIZE + (INT64) size))
	    {
	      return NULL;
	    }
	  image = stx_copy_prog_image (thread_p, &xasl_unpack_info->packed_xasl[offset + OR_INT_SIZE], size);
	  if (image == NULL)
	    {
	      stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
	      return NULL;
	    }
	  outptr_list->eval_prog_image = image;
	}
      else
	{
	  /* the list keeps its interpreted fetch */
	  outptr_list->eval_prog_image = "";
	}
      outptr_list->eval_prog_image_size = size;
    }

  return ptr;
}

static char *
stx_build_selupd_list (THREAD_ENTRY * thread_p, char *ptr, SELUPD_LIST * selupd_list)
{
  int offset;
  XASL_UNPACK_INFO *xasl_unpack_info = get_xasl_unpack_info_ptr (thread_p);

  ptr = or_unpack_oid (ptr, &selupd_list->class_oid);
  ptr = or_unpack_hfid (ptr, &selupd_list->class_hfid);
  ptr = or_unpack_int (ptr, &selupd_list->select_list_size);
  ptr = or_unpack_int (ptr, &selupd_list->wait_msecs);

  ptr = or_unpack_int (ptr, &offset);
  selupd_list->select_list = stx_restore_regu_varlist_list (thread_p, &xasl_unpack_info->packed_xasl[offset]);

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      selupd_list->next = NULL;
    }
  else
    {
      selupd_list->next = stx_restore_selupd_list (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (selupd_list->next == NULL)
	{
	  stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
	  return NULL;
	}
    }

  return ptr;
}

static char *
stx_build_pred_expr (THREAD_ENTRY * thread_p, char *ptr, PRED_EXPR * pred_expr)
{
  int tmp, offset;
  XASL_UNPACK_INFO *xasl_unpack_info = get_xasl_unpack_info_ptr (thread_p);

  ptr = or_unpack_int (ptr, &tmp);
  pred_expr->type = (TYPE_PRED_EXPR) tmp;

  /* server-side only: compiled lazily on the first evaluation (eval_data_filter ()) */
  pred_expr->scan_prog = NULL;
  pred_expr->scan_prog_state = 0;
  pred_expr->scan_prog_gen = 0;
  pred_expr->scan_prog_image = NULL;	/* set by the access spec that filters with this tree */
  pred_expr->scan_prog_image_size = 0;

  switch (pred_expr->type)
    {
    case T_PRED:
      ptr = stx_build_pred (thread_p, ptr, &pred_expr->pe.m_pred);
      break;

    case T_EVAL_TERM:
      ptr = stx_build_eval_term (thread_p, ptr, &pred_expr->pe.m_eval_term);
      break;

    case T_NOT_TERM:
      ptr = or_unpack_int (ptr, &offset);
      if (offset == 0)
	{
	  pred_expr->pe.m_not_term = NULL;
	}
      else
	{
	  pred_expr->pe.m_not_term = stx_restore_pred_expr (thread_p, &xasl_unpack_info->packed_xasl[offset]);
	  if (pred_expr->pe.m_not_term == NULL)
	    {
	      stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
	      return NULL;
	    }
	}
      break;

    default:
      stx_set_xasl_errcode (thread_p, ER_QPROC_INVALID_XASLNODE);
      return NULL;
    }

  return ptr;
}

static char *
stx_build_pred (THREAD_ENTRY * thread_p, char *ptr, PRED * pred)
{
  int tmp, offset;
  int rhs_type;
  PRED_EXPR *rhs;
  XASL_UNPACK_INFO *xasl_unpack_info = get_xasl_unpack_info_ptr (thread_p);

  /* lhs */
  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      pred->lhs = NULL;
    }
  else
    {
      pred->lhs = stx_restore_pred_expr (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (pred->lhs == NULL)
	{
	  goto error;
	}
    }

  ptr = or_unpack_int (ptr, &tmp);
  pred->bool_op = (BOOL_OP) tmp;

  ptr = or_unpack_int (ptr, &rhs_type);	/* rhs-type */

  /* Traverse right-linear chains of AND/OR terms */
  while (rhs_type == T_PRED)
    {
      pred->rhs = (PRED_EXPR *) stx_alloc_struct (thread_p, sizeof (PRED_EXPR));
      if (pred->rhs == NULL)
	{
	  goto error;
	}

      rhs = pred->rhs;

      rhs->type = T_PRED;

      pred = &rhs->pe.m_pred;

      /* lhs */
      ptr = or_unpack_int (ptr, &offset);
      if (offset == 0)
	{
	  pred->lhs = NULL;
	}
      else
	{
	  pred->lhs = stx_restore_pred_expr (thread_p, &xasl_unpack_info->packed_xasl[offset]);
	  if (pred->lhs == NULL)
	    {
	      goto error;
	    }
	}

      ptr = or_unpack_int (ptr, &tmp);
      pred->bool_op = (BOOL_OP) tmp;	/* bool_op */

      ptr = or_unpack_int (ptr, &rhs_type);	/* rhs-type */
    }

  /* rhs */
  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      pred->rhs = NULL;
    }
  else
    {
      pred->rhs = stx_restore_pred_expr (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (pred->rhs == NULL)
	{
	  goto error;
	}
    }

  return ptr;

error:
  stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
  return NULL;
}

static char *
stx_build_eval_term (THREAD_ENTRY * thread_p, char *ptr, EVAL_TERM * eval_term)
{
  int tmp;

  ptr = or_unpack_int (ptr, &tmp);
  eval_term->et_type = (TYPE_EVAL_TERM) tmp;

  switch (eval_term->et_type)
    {
    case T_COMP_EVAL_TERM:
      ptr = stx_build_comp_eval_term (thread_p, ptr, &eval_term->et.et_comp);
      break;

    case T_ALSM_EVAL_TERM:
      ptr = stx_build_alsm_eval_term (thread_p, ptr, &eval_term->et.et_alsm);
      break;

    case T_LIKE_EVAL_TERM:
      ptr = stx_build_like_eval_term (thread_p, ptr, &eval_term->et.et_like);
      break;

    case T_RLIKE_EVAL_TERM:
      ptr = stx_build_rlike_eval_term (thread_p, ptr, &eval_term->et.et_rlike);
      break;

    default:
      stx_set_xasl_errcode (thread_p, ER_QPROC_INVALID_XASLNODE);
      return NULL;
    }

  return ptr;
}

/* CBRD-27583: a comparison whose side implicit coercion refuses - its converter is the failing one */
static bool
stx_compare_refused (const DOMAIN_COMPARE * decided)
{
  for (int side = 0; side < 2; side++)
    {
      if (decided->conv[side] != NULL
	  && decided->conv[side] == tp_value_find_converter ((DB_TYPE) decided->source[side], NULL,
							     DOMAIN_CONVERT_ASSIGN))
	{
	  return true;
	}
    }
  return false;
}

/* CBRD-27583: a term that compares two values - not a set comparison, not a list side (xts_term_compares_values) */
static bool
stx_term_compares_values (const COMP_EVAL_TERM * term)
{
  switch (term->rel_op)
    {
    case R_EQ:
    case R_NE:
    case R_GT:
    case R_GE:
    case R_LT:
    case R_LE:
    case R_EQ_TORDER:
    case R_NULLSAFE_EQ:
      return term->lhs != NULL && term->rhs != NULL && term->lhs->type != TYPE_LIST_ID
	&& term->rhs->type != TYPE_LIST_ID;
    default:
      return false;
    }
}

/*
 * stx_build_term_compare () - CBRD-27583: the comparison of a term's two values - the one the compiler decided
 *   (xts_pack_compare), looked up; a filter or function index stream's, which carries none (it is stored in the
 *   catalog), from the two sides' domains and literals here (a bind arrives in its regu's domain: the client cast it
 *   before it sent it; a value
 *   pointer or a list position reads what its producer wrote in the domain XASL generation took from it). No
 *   comparison for a term that compares no two values.
 *   return: the stream after it; NULL with the unpack error set
 */
static char *
stx_build_term_compare (THREAD_ENTRY * thread_p, char *ptr, COMP_EVAL_TERM * term)
{
  term->compare = NULL;
  const bool compares_values = stx_term_compares_values (term);
  DOMAIN_COMPARE decided;
  bool by_type = false;
  if (!get_xasl_unpack_info_ptr (thread_p)->index_stream)
    {
      ptr = stx_unpack_compare (ptr, &decided, &by_type);
      assert (compares_values || !by_type);
    }
  else if (compares_values)
    {
      /* a filter or function index stream (stored in the catalog) carries no decision: its domains decide only what
       * compares as it is or converts */
      const TP_DOMAIN *domain[2] = { term->lhs->domain, term->rhs->domain };
      int error = stx_decide_compare (domain, &decided, &by_type);
      if (error == NO_ERROR
	  && (!by_type || (decided.method != DOMAIN_COMPARE_DIRECT && decided.method != DOMAIN_COMPARE_CONVERT)
	      || stx_compare_refused (&decided)))
	{
	  error = stx_decide_stream_compare ("term", term->lhs, term->rhs, &decided);
	  by_type = true;
	}
      if (error != NO_ERROR)
	{
	  stx_set_xasl_errcode (thread_p, error);
	  return NULL;
	}
    }
  if (!by_type)
    {
      /* a term that compares no values; the compiler decides every term that compares two (CBRD-27583) */
      assert (!compares_values);
      return ptr;
    }
  DOMAIN_COMPARE *compare = stx_alloc_compares (thread_p, 1);
  if (compare == NULL)
    {
      stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
      return NULL;
    }
  *compare = decided;
  term->compare = compare;
  return ptr;
}

/*
 * stx_unpack_prune_conversion () - CBRD-27583: the conversion a partitioned class's pruning puts a term's value
 *   (an IN list's elements) through: the domain XASL generation decided, and the converter from the value's domain
 *   into it, looked up here (none for the same type, which pruning does not cast)
 *   return: ptr past it, NULL on error
 *   from(in): the domain the value is read in
 */
static char *
stx_unpack_prune_conversion (THREAD_ENTRY * thread_p, char *ptr, const TP_DOMAIN * from,
			     const DOMAIN_PRUNE_CONVERSION ** prune, TP_DOMAIN * prune_domain)
{
  DOMAIN_PRUNE_CONVERSION *conversion =
    (DOMAIN_PRUNE_CONVERSION *) stx_alloc_struct (thread_p, (int) sizeof (DOMAIN_PRUNE_CONVERSION));
  if (conversion == NULL)
    {
      stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
      return NULL;
    }
  conversion->conv = TP_DOMAIN_TYPE (from) == TP_DOMAIN_TYPE (prune_domain) ? NULL
    : tp_value_find_converter (TP_DOMAIN_TYPE (from), prune_domain, DOMAIN_CONVERT_ASSIGN);
  conversion->source = TP_DOMAIN_TYPE (from);
  *prune = conversion;
  return ptr;
}

static char *
stx_build_comp_eval_term (THREAD_ENTRY * thread_p, char *ptr, COMP_EVAL_TERM * comp_eval_term)
{
  int tmp, offset;
  XASL_UNPACK_INFO *xasl_unpack_info = get_xasl_unpack_info_ptr (thread_p);

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      comp_eval_term->lhs = NULL;
    }
  else
    {
      comp_eval_term->lhs = stx_restore_regu_variable (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (comp_eval_term->lhs == NULL)
	{
	  stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
	  return NULL;
	}
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      comp_eval_term->rhs = NULL;
    }
  else
    {
      comp_eval_term->rhs = stx_restore_regu_variable (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (comp_eval_term->rhs == NULL)
	{
	  stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
	  return NULL;
	}
    }

  ptr = or_unpack_int (ptr, &tmp);
  comp_eval_term->rel_op = (REL_OP) tmp;

  ptr = or_unpack_int (ptr, &tmp);
  comp_eval_term->type = (DB_TYPE) tmp;

  /* an ORDERBY_NUM upper bound's: set after its predicate (stx_build_orderbynum_bounds) */
  comp_eval_term->bound_coercion = NULL;
  comp_eval_term->bound_conversion = NULL;

  ptr = stx_build_term_compare (thread_p, ptr, comp_eval_term);
  comp_eval_term->prune_side = -1;
  comp_eval_term->prune_domain = NULL;
  comp_eval_term->prune = NULL;
  if (ptr == NULL || get_xasl_unpack_info_ptr (thread_p)->index_stream)
    {
      return ptr;
    }
  /* CBRD-27583: 0 none, or 1 + the value's side and the other side's domain */
  ptr = or_unpack_int (ptr, &tmp);
  if (tmp == 0)
    {
      return ptr;
    }
  TP_DOMAIN *prune_domain = NULL;
  ptr = stx_unpack_domain (thread_p, ptr, &prune_domain);
  const REGU_VARIABLE *value = tmp == 1 ? comp_eval_term->lhs : comp_eval_term->rhs;
  comp_eval_term->prune_side = (signed char) (tmp - 1);
  comp_eval_term->prune_domain = prune_domain;
  return stx_unpack_prune_conversion (thread_p, ptr,
				      value->original_domain != NULL ? value->original_domain : value->domain,
				      &comp_eval_term->prune, prune_domain);
}

/*
 * stx_constant_elements_compare () - CBRD-27583: the comparison every non-NULL element of a constant collection reads,
 *   looked up once from the elements' values: the cell of item row `row` for their one key; NULL where the right side
 *   is no constant collection, its elements have several keys or none, or one is an OID (eval_some_eval reads it as
 *   set_get_element's copy, which can change its type)
 */
static const DOMAIN_COMPARE *
stx_constant_elements_compare (int row, REGU_VARIABLE * elemset)
{
  if (elemset == NULL || elemset->type != TYPE_DBVAL || DB_IS_NULL (&elemset->value.dbval)
      || !TP_IS_SET_TYPE (DB_VALUE_TYPE (&elemset->value.dbval)))
    {
      return NULL;
    }
  COL *col;
  if (set_get_setobj (db_get_set (&elemset->value.dbval), &col, 0) != NO_ERROR || col == NULL)
    {
      return NULL;
    }
  const DOMAIN_COMPARE *compare = NULL;
  for (int i = 0; i < col->size; i++)
    {
      DB_VALUE *element;
      if (setobj_get_element_ptr (col, i, &element) != NO_ERROR || DB_VALUE_TYPE (element) == DB_TYPE_OID)
	{
	  return NULL;
	}
      if (DB_IS_NULL (element))
	{
	  continue;
	}
      const DOMAIN_COMPARE *cell = domain_compare_row_entry (row, element);
      if (cell == NULL || (compare != NULL && cell != compare))
	{
	  return NULL;
	}
      compare = cell;
    }
  return compare;
}

/*
 * stx_build_element_compares () - CBRD-27583: what an ALL/SOME term compares its item with - the compiler's decision
 *   (xts_decide_element_compare), looked up: a list's column or a right side that is no collection by one
 *   comparison (ALSM_EVAL_TERM.compare), a collection's elements - its data, a constant's too (an element fails
 *   only where a row compares it) - by the item's row of the type pair comparison table (compare_row), a constant's
 *   of one key by that key's cell of the row (compare_each, stx_constant_elements_compare); a filter or function
 *   index stream's, which carries none (it is stored in the catalog), here: a literal item by its value's row, any
 *   other by the two
 *   values' keys
 *   return: the stream after it; NULL with the unpack error set
 */
static char *
stx_build_element_compares (THREAD_ENTRY * thread_p, char *ptr, ALSM_EVAL_TERM * term)
{
  if (get_xasl_unpack_info_ptr (thread_p)->index_stream)
    {
      if (term->elem == NULL || term->elemset == NULL)
	{
	  return ptr;
	}
      const TP_DOMAIN *literal;
      DOMAIN_COMPARE_KEY item;
      if (stx_literal_key (term->elem, &literal, &item))
	{
	  term->compare_row = domain_compare_key_row (&item);
	  return ptr;
	}
      DOMAIN_COMPARE decided;
      (void) stx_decide_stream_compare ("element", term->elem, term->elemset, &decided);
      DOMAIN_COMPARE *compare = stx_alloc_compares (thread_p, 1);
      if (compare == NULL)
	{
	  stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
	  return NULL;
	}
      *compare = decided;
      term->compare = compare;
      return ptr;
    }

  int kind;
  ptr = or_unpack_int (ptr, &kind);
  if (kind == 1)
    {
      DOMAIN_COMPARE *compare = stx_alloc_compares (thread_p, 1);
      if (compare == NULL)
	{
	  stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
	  return NULL;
	}
      ptr = stx_unpack_decided_compare (ptr, compare);
      domain_compare_set_operator_functions (compare);
      term->compare = compare;
    }
  else if (kind == 2)
    {
      DOMAIN_COMPARE_KEY item;
      int field;
      ptr = or_unpack_int (ptr, &field);
      item.type = (DB_TYPE) field;
      ptr = or_unpack_int (ptr, &item.codeset);
      ptr = or_unpack_int (ptr, &item.collation);
      term->compare_row = domain_compare_key_row (&item);
      if (term->compare_row >= 0)
	{
	  term->compare_each = stx_constant_elements_compare (term->compare_row, term->elemset);
	}
    }
  /* CBRD-27583: the compiler decides the comparison, but for a NULL item or a NULL column,
   * which compares nothing: the term is UNKNOWN, or an empty subquery decides it (CBRD-27574) */
#if !defined (NDEBUG)
  const TP_DOMAIN *column = term->elemset == NULL ? NULL : term->elemset->type == TYPE_LIST_ID
    ? domain_list_column_of (term->elemset->xasl, 0) : term->elemset->domain;
#endif
  assert (term->elem == NULL || term->elemset == NULL || kind != 0
	  || (term->elem->domain != NULL && TP_DOMAIN_TYPE (term->elem->domain) == DB_TYPE_NULL)
	  || (column != NULL && TP_DOMAIN_TYPE (column) == DB_TYPE_NULL));
  return ptr;
}

static char *
stx_build_alsm_eval_term (THREAD_ENTRY * thread_p, char *ptr, ALSM_EVAL_TERM * alsm_eval_term)
{
  int tmp, offset;
  XASL_UNPACK_INFO *xasl_unpack_info = get_xasl_unpack_info_ptr (thread_p);

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      alsm_eval_term->elem = NULL;
    }
  else
    {
      alsm_eval_term->elem = stx_restore_regu_variable (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (alsm_eval_term->elem == NULL)
	{
	  stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
	  return NULL;
	}
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      alsm_eval_term->elemset = NULL;
    }
  else
    {
      alsm_eval_term->elemset = stx_restore_regu_variable (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (alsm_eval_term->elemset == NULL)
	{
	  stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
	  return NULL;
	}
    }

  /* the subquery whose list the term reads was unpacked with the elemset; a PX scan reaches the term from it */
  if (alsm_eval_term->elemset != NULL && alsm_eval_term->elemset->type == TYPE_LIST_ID)
    {
      XASL_NODE *subquery = alsm_eval_term->elemset->xasl;
      HASH_LOOKUP_INFO *info = subquery->hash_lookup_info;

      if ((info == NULL || info->term == NULL) && !XASL_IS_FLAGED (subquery, XASL_NO_HASH_LOOKUP))
	{
	  if (stx_register_hash_lookup (thread_p, xasl_unpack_info, alsm_eval_term) != NO_ERROR)
	    {
	      return NULL;
	    }
	}
      else
	{
	  /* a second term reads the list (or XASL_NO_HASH_LOOKUP is set already): the subquery's one hash is built for
	   * one term's comparison (hash_lookup_prepare ()), which the other term may not share, so the terms read the list
	   * as they did before the hash */
	  if (info != NULL)
	    {
	      info->term = NULL;
	    }
	  XASL_SET_FLAG (subquery, XASL_NO_HASH_LOOKUP);
	}
    }

  ptr = or_unpack_int (ptr, &tmp);
  alsm_eval_term->eq_flag = (QL_FLAG) tmp;

  ptr = or_unpack_int (ptr, &tmp);
  alsm_eval_term->rel_op = (REL_OP) tmp;

  ptr = or_unpack_int (ptr, &tmp);
  alsm_eval_term->item_type = (DB_TYPE) tmp;
  alsm_eval_term->compare = NULL;
  alsm_eval_term->compare_row = -1;
  alsm_eval_term->compare_each = NULL;

  ptr = stx_build_element_compares (thread_p, ptr, alsm_eval_term);
  alsm_eval_term->prune_domain = NULL;
  alsm_eval_term->prune_element = NULL;
  alsm_eval_term->prune = NULL;
  if (ptr == NULL || get_xasl_unpack_info_ptr (thread_p)->index_stream)
    {
      return ptr;
    }
  /* CBRD-27583: 0 none, or 1 and the item's domain and the elements' */
  ptr = or_unpack_int (ptr, &tmp);
  if (tmp == 0)
    {
      return ptr;
    }
  TP_DOMAIN *prune_domain = NULL, *prune_element = NULL;
  ptr = stx_unpack_domain (thread_p, ptr, &prune_domain);
  ptr = stx_unpack_domain (thread_p, ptr, &prune_element);
#if !defined (NDEBUG)
  {
    /* generation decides one only for a list of one element domain, its NULLs aside */
    int element_domains = 0;
    for (const TP_DOMAIN * element = alsm_eval_term->elemset->domain->setdomain; element != NULL;
	 element = element->next)
      {
	element_domains += TP_DOMAIN_TYPE (element) != DB_TYPE_NULL;
      }
    assert (element_domains == 1);
  }
#endif
  alsm_eval_term->prune_domain = prune_domain;
  alsm_eval_term->prune_element = prune_element;
  return stx_unpack_prune_conversion (thread_p, ptr, prune_element, &alsm_eval_term->prune, prune_domain);
}

static char *
stx_build_like_eval_term (THREAD_ENTRY * thread_p, char *ptr, LIKE_EVAL_TERM * like_eval_term)
{
  int offset;
  XASL_UNPACK_INFO *xasl_unpack_info = get_xasl_unpack_info_ptr (thread_p);

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      like_eval_term->src = NULL;
    }
  else
    {
      like_eval_term->src = stx_restore_regu_variable (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (like_eval_term->src == NULL)
	{
	  goto error;
	}
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      like_eval_term->pattern = NULL;
    }
  else
    {
      like_eval_term->pattern = stx_restore_regu_variable (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (like_eval_term->pattern == NULL)
	{
	  goto error;
	}
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      like_eval_term->esc_char = NULL;
    }
  else
    {
      like_eval_term->esc_char = stx_restore_regu_variable (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (like_eval_term->esc_char == NULL)
	{
	  goto error;
	}
    }

  return ptr;

error:
  stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
  return NULL;
}

static char *
stx_build_rlike_eval_term (THREAD_ENTRY * thread_p, char *ptr, RLIKE_EVAL_TERM * rlike_eval_term)
{
  int offset;
  XASL_UNPACK_INFO *xasl_unpack_info = get_xasl_unpack_info_ptr (thread_p);

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      rlike_eval_term->src = NULL;
    }
  else
    {
      rlike_eval_term->src = stx_restore_regu_variable (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (rlike_eval_term->src == NULL)
	{
	  goto error;
	}
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      rlike_eval_term->pattern = NULL;
    }
  else
    {
      rlike_eval_term->pattern = stx_restore_regu_variable (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (rlike_eval_term->pattern == NULL)
	{
	  goto error;
	}
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      rlike_eval_term->case_sensitive = NULL;
    }
  else
    {
      rlike_eval_term->case_sensitive = stx_restore_regu_variable (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (rlike_eval_term->case_sensitive == NULL)
	{
	  goto error;
	}
    }

  /* initialize regex object pointer */
  rlike_eval_term->compiled_regex = NULL;

  return ptr;

error:
  stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
  return NULL;
}


static char *
stx_build_access_spec_type (THREAD_ENTRY * thread_p, char *ptr, ACCESS_SPEC_TYPE * access_spec, void *arg)
{
  int tmp, offset;
  int val;
  OUTPTR_LIST *outptr_list = NULL;

  XASL_UNPACK_INFO *xasl_unpack_info = get_xasl_unpack_info_ptr (thread_p);

  ptr = or_unpack_int (ptr, &tmp);
  access_spec->type = (TARGET_TYPE) tmp;

  ptr = or_unpack_int (ptr, &tmp);
  access_spec->access = (ACCESS_METHOD) tmp;

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      access_spec->indexptr = NULL;
    }
  else
    {
      access_spec->indexptr = stx_restore_indx_info (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (access_spec->indexptr == NULL)
	{
	  goto error;
	}
      /* backup index id */
      access_spec->btid = access_spec->indexptr->btid;
    }

  /* the scan filters: a hash lookup term in them registers as the scan's (stx_register_hash_lookup ()). A subquery
   * node unpacked inside starts over and gives this back on return (stx_build_xasl_node ()):
   *
   *   node A                    eval_xasl = A, in_scan = false
   *     spec filters            in_scan = true     -> A's placement.scanned
   *       subquery node B       eval_xasl = B, in_scan = false
   *         select list                            -> B's placement.unscanned
   *         spec filters        in_scan = true     -> B's placement.scanned
   *       B returns             eval_xasl = A, in_scan = true
   *     filters end             in_scan = false
   *     select list                                -> A's placement.unscanned
   */
  xasl_unpack_info->hash_lookup_eval_in_scan = true;

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      access_spec->where_key = NULL;
    }
  else
    {
      access_spec->where_key = stx_restore_pred_expr (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (access_spec->where_key == NULL)
	{
	  goto error;
	}
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      access_spec->where_pred = NULL;
    }
  else
    {
      access_spec->where_pred = stx_restore_pred_expr (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (access_spec->where_pred == NULL)
	{
	  goto error;
	}
    }

  xasl_unpack_info->hash_lookup_eval_in_scan = false;

  /* CBRD-27361: the data filter compiled at XASL generation (xts_save_scan_pred_image), bound on its first evaluation */
  ptr = or_unpack_int (ptr, &offset);
  if (offset != 0 && access_spec->where_pred != NULL)
    {
      int size;

      if (!stx_check_stream_range (thread_p, &xasl_unpack_info->packed_xasl[offset], OR_INT_SIZE))
	{
	  goto error;
	}
      (void) or_unpack_int (&xasl_unpack_info->packed_xasl[offset], &size);
      if (size > 0)
	{
	  char *image;

	  if (!stx_check_stream_range (thread_p, &xasl_unpack_info->packed_xasl[offset], OR_INT_SIZE + (INT64) size))
	    {
	      goto error;
	    }
	  image = stx_copy_prog_image (thread_p, &xasl_unpack_info->packed_xasl[offset + OR_INT_SIZE], size);
	  if (image == NULL)
	    {
	      goto error;
	    }
	  access_spec->where_pred->scan_prog_image = image;
	}
      else
	{
	  /* the client declined the filter: it stays interpreted */
	  access_spec->where_pred->scan_prog_image = "";
	}
      access_spec->where_pred->scan_prog_image_size = size;
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      access_spec->where_range = NULL;
    }
  else
    {
      access_spec->where_range = stx_restore_pred_expr (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (access_spec->where_range == NULL)
	{
	  goto error;
	}
    }

  switch (access_spec->type)
    {
    case TARGET_CLASS:
    case TARGET_CLASS_ATTR:
      ptr = stx_build_cls_spec_type (thread_p, ptr, &ACCESS_SPEC_CLS_SPEC (access_spec));
      break;

    case TARGET_LIST:
      ptr = stx_build_list_spec_type (thread_p, ptr, &ACCESS_SPEC_LIST_SPEC (access_spec));
      break;

    case TARGET_SHOWSTMT:
      ptr = stx_build_showstmt_spec_type (thread_p, ptr, &ACCESS_SPEC_SHOWSTMT_SPEC (access_spec));
      break;

    case TARGET_REGUVAL_LIST:
      /* only for the customized type, arg is valid for the transition of customized outptr info */
      outptr_list = (OUTPTR_LIST *) arg;
      ptr = stx_build_rlist_spec_type (thread_p, ptr, &ACCESS_SPEC_RLIST_SPEC (access_spec), outptr_list);
      break;

    case TARGET_SET:
      ptr = stx_build_set_spec_type (thread_p, ptr, &ACCESS_SPEC_SET_SPEC (access_spec));
      break;

    case TARGET_METHOD:
      ptr = stx_build_method_spec_type (thread_p, ptr, &ACCESS_SPEC_METHOD_SPEC (access_spec));
      break;

    case TARGET_JSON_TABLE:
      ptr = stx_build (thread_p, ptr, ACCESS_SPEC_JSON_TABLE_SPEC (access_spec));
      break;

    case TARGET_DBLINK:
      ptr = stx_build_dblink_spec_type (thread_p, ptr, &ACCESS_SPEC_DBLINK_SPEC (access_spec));
      break;

    case TARGET_HASH_PROBE:
      ptr = stx_build_hash_probe_spec_type (thread_p, ptr, &ACCESS_SPEC_HASH_PROBE_SPEC (access_spec));
      break;

    default:
      stx_set_xasl_errcode (thread_p, ER_QPROC_INVALID_XASLNODE);
      return NULL;
    }

  if (ptr == NULL)
    {
      return NULL;
    }

  /* access_spec_type->s_id not sent to server */
  memset (&access_spec->s_id, '\0', sizeof (SCAN_ID));
  if (access_spec->type == TARGET_METHOD)
    {
      access_spec->s_id.s.msid.constructor ();
    }

  access_spec->s_id.status = S_CLOSED;

  if (access_spec->type == TARGET_JSON_TABLE)
    {
      // also initialize scan part; it is enough to call it once here, not on each query execution
      // since we initialize the json table here, we also have to initialize s_id.type
      access_spec->s_id.type = S_JSON_TABLE_SCAN;
      access_spec->s_id.s.jtid.init (access_spec->s.json_table_node);
    }
  else if (access_spec->type == TARGET_HASH_PROBE)
    {
      access_spec->s_id.type = S_HASH_PROBE_SCAN;
    }

  access_spec->grouped_scan = false;
  access_spec->fixed_scan = false;
  access_spec->cached_scan = false;	/* runtime-only; recomputed at every open */

  ptr = or_unpack_int (ptr, &tmp);
  access_spec->single_fetch = (QPROC_SINGLE_FETCH) tmp;

  ptr = or_unpack_int (ptr, &access_spec->pruning_type);
  access_spec->batch_keep = NULL;	/* the struct is not allocated zeroed (stx_alloc_struct ()) */
  access_spec->page_list_keep.npages = 0;
  access_spec->page_list_keep.nsects = 0;
  access_spec->page_list_keep.partsect_ftab = NULL;
  /* scan_heap_scan_page_list () compares the heap the bitmap lists before it reads the bitmap (CBRD-28748) */
  HFID_SET_NULL (&access_spec->page_list_keep_hfid);
  access_spec->page_list_keep_snapshot = 0;
  access_spec->page_list_keep_npages = 0;
  access_spec->px_expr_compile_dump = NULL;
  access_spec->parts = NULL;
  access_spec->curent = NULL;
  access_spec->row_pruning = NULL;
  access_spec->row_rewind_pending = false;
  access_spec->pruned = false;

  access_spec->clear_value_at_clone_decache = xasl_unpack_info->use_xasl_clone;
  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      access_spec->s_dbval = NULL;
    }
  else
    {
      access_spec->s_dbval = stx_restore_db_value (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (access_spec->s_dbval == NULL)
	{
	  goto error;
	}
    }

  ptr = or_unpack_int (ptr, &val);
  access_spec->flags = val;

  ptr = or_unpack_int (ptr, &val);
  access_spec->num_parallel_threads = val;

  return ptr;

error:
  stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
  return NULL;
}

/*
 * stx_build_key_compares () - CBRD-27583: an index scan's search key bound comparisons, as XASL generation
 *   decided them (xts_pack_key_compares); each bound's with an index key first is its comparisons' mirror
 *   (domain_compare_mirror)
 *   return: the stream after them; NULL with the unpack error set
 */
static char *
stx_build_key_compares (THREAD_ENTRY * thread_p, char *ptr, INDX_INFO * indx_info)
{
  int n_bounds, n_columns, value;

  indx_info->key_bounds = NULL;
  indx_info->key_ranges_compares = NULL;
  indx_info->iss_range.key1_bound = NULL;
  indx_info->iss_range.key2_bound = NULL;
  for (int i = 0; i < indx_info->key_info.key_cnt; i++)
    {
      indx_info->key_info.key_ranges[i].key1_bound = NULL;
      indx_info->key_info.key_ranges[i].key2_bound = NULL;
    }
  ptr = or_unpack_int (ptr, &n_bounds);
  indx_info->n_key_bounds = n_bounds;
  if (n_bounds == 0)
    {
      return ptr;
    }

  ptr = or_unpack_int (ptr, &n_columns);
  DOMAIN_KEY_RANGES *ranges = (DOMAIN_KEY_RANGES *) stx_alloc_struct (thread_p, (int) sizeof (DOMAIN_KEY_RANGES));
  const DOMAIN_COMPARE **tables =
    (const DOMAIN_COMPARE **) stx_alloc_struct (thread_p, n_columns * (int) sizeof (DOMAIN_COMPARE *));
  unsigned char *n_classes = (unsigned char *) stx_alloc_struct (thread_p, n_columns);
  DOMAIN_KEY_BOUND *bounds =
    (DOMAIN_KEY_BOUND *) stx_alloc_struct (thread_p, n_bounds * (int) sizeof (DOMAIN_KEY_BOUND));
  if (ranges == NULL || tables == NULL || n_classes == NULL || bounds == NULL)
    {
      stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
      return NULL;
    }
  for (int c = 0; c < n_columns; c++)
    {
      ptr = or_unpack_int (ptr, &value);
      DOMAIN_COMPARE *table = stx_alloc_compares (thread_p, value * value);
      if (table == NULL)
	{
	  return NULL;
	}
      for (int i = 0; i < value * value; i++)
	{
	  ptr = stx_unpack_decided_compare (ptr, &table[i]);
	}
      tables[c] = table;
      n_classes[c] = (unsigned char) value;
    }
  ranges->tables = tables;
  ranges->n_classes = n_classes;
  ranges->n_columns = n_columns;

  for (int b = 0; b < n_bounds; b++)
    {
      DOMAIN_KEY_BOUND *bound = &bounds[b];
      DOMAIN_COMPARE *compares = stx_alloc_compares (thread_p, 2 * n_columns);
      unsigned char *classes = (unsigned char *) stx_alloc_struct (thread_p, n_columns);
      if (compares == NULL || classes == NULL)
	{
	  stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
	  return NULL;
	}
      ptr = or_unpack_int (ptr, &value);
      bound->merges = (value & 1) != 0;
      for (int c = 0; c < n_columns; c++)
	{
	  int column_class;
	  ptr = stx_unpack_decided_compare (ptr, &compares[c]);
	  domain_compare_mirror (&compares[c], &compares[n_columns + c]);
	  ptr = or_unpack_int (ptr, &column_class);
	  classes[c] = (unsigned char) column_class;
	}
      bound->compares = compares;
      bound->reversed = compares + n_columns;
      bound->nonleaf_compares = compares;
      bound->classes = classes;
      bound->n_columns = n_columns;
      if (value & 2)
	{
	  DOMAIN_COMPARE *nonleaf = stx_alloc_compares (thread_p, 1);
	  if (nonleaf == NULL)
	    {
	      return NULL;
	    }
	  ptr = stx_unpack_decided_compare (ptr, nonleaf);
	  bound->nonleaf_compares = nonleaf;
	}
    }

  /* *INDENT-OFF* */
  auto set_bounds = [bounds] (KEY_RANGE * range, int pair)
  {
    range->key1_bound = (pair & 0xFFFF) != 0xFFFF ? &bounds[pair & 0xFFFF] : NULL;
    range->key2_bound = ((pair >> 16) & 0xFFFF) != 0xFFFF ? &bounds[(pair >> 16) & 0xFFFF] : NULL;
  };
  /* *INDENT-ON* */
  for (int i = 0; i < indx_info->key_info.key_cnt; i++)
    {
      ptr = or_unpack_int (ptr, &value);
      set_bounds (&indx_info->key_info.key_ranges[i], value);
    }
  if (indx_info->use_iss)
    {
      ptr = or_unpack_int (ptr, &value);
      set_bounds (&indx_info->iss_range, value);
    }
  indx_info->key_bounds = bounds;
  indx_info->key_ranges_compares = ranges;
  return ptr;
}

static char *
stx_build_indx_info (THREAD_ENTRY * thread_p, char *ptr, INDX_INFO * indx_info)
{
  int flag_value;
  int tmp, offset;
  XASL_UNPACK_INFO *xasl_unpack_info = get_xasl_unpack_info_ptr (thread_p);

  ptr = or_unpack_btid (ptr, &indx_info->btid);

  ptr = or_unpack_int (ptr, &indx_info->coverage);

  ptr = or_unpack_int (ptr, &tmp);
  indx_info->range_type = (RANGE_TYPE) tmp;

  ptr = stx_build_key_info (thread_p, ptr, &indx_info->key_info);
  if (ptr == NULL)
    {
      return NULL;
    }

  ptr = or_unpack_int (ptr, &flag_value);
  indx_info->orderby_desc = (flag_value != 0);

  ptr = or_unpack_int (ptr, &flag_value);
  indx_info->groupby_desc = (flag_value != 0);

  ptr = or_unpack_int (ptr, &flag_value);
  indx_info->use_desc_index = (flag_value != 0);

  ptr = or_unpack_int (ptr, &flag_value);
  indx_info->orderby_skip = (flag_value != 0);

  ptr = or_unpack_int (ptr, &flag_value);
  indx_info->groupby_skip = (flag_value != 0);

  ptr = or_unpack_int (ptr, &indx_info->analytic_sort_cols);

  ptr = or_unpack_int (ptr, &indx_info->analytic_desc_cols);

  ptr = or_unpack_int (ptr, &flag_value);
  indx_info->use_iss = (flag_value != 0);

  ptr = or_unpack_int (ptr, &indx_info->ils_prefix_len);

  ptr = or_unpack_int (ptr, &indx_info->func_idx_col_id);

  ptr = or_unpack_int (ptr, &indx_info->num_key_attrs);

  ptr = or_unpack_int (ptr, &offset);
  indx_info->key_attr_ids =
    stx_restore_int_array (thread_p, &xasl_unpack_info->packed_xasl[offset], indx_info->num_key_attrs);
  if (indx_info->key_attr_ids == NULL)
    {
      return NULL;
    }

  ptr = or_unpack_int (ptr, &indx_info->key_prefix_length);

  BTID_SET_NULL (&indx_info->root_info.btid);

  /* the B-tree's key domain */
  ptr = stx_unpack_domain (thread_p, ptr, &indx_info->key_type);

  /* CBRD-27583: each key range's written key domains */
  for (int i = 0; i < indx_info->key_info.key_cnt; i++)
    {
      KEY_RANGE *range = &indx_info->key_info.key_ranges[i];
      int mask;
      ptr = or_unpack_int (ptr, &mask);
      range->key1_domain = NULL;
      range->key2_domain = NULL;
      if (mask & 1)
	{
	  ptr = stx_unpack_domain (thread_p, ptr, &range->key1_domain);
	}
      if (mask & 2)
	{
	  ptr = stx_unpack_domain (thread_p, ptr, &range->key2_domain);
	}
    }
  indx_info->iss_range.key1_domain = NULL;
  indx_info->iss_range.key2_domain = NULL;

  ptr = stx_build_key_compares (thread_p, ptr, indx_info);
  if (ptr == NULL)
    {
      return NULL;
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      indx_info->cov_list_id = NULL;
    }
  else
    {
      indx_info->cov_list_id = stx_restore_list_id (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (indx_info->cov_list_id == NULL)
	{
	  return NULL;
	}
    }

  if (indx_info->use_iss)
    {
      ptr = or_unpack_int (ptr, &tmp);
      indx_info->iss_range.range = (RANGE) tmp;

      ptr = or_unpack_int (ptr, &offset);
      if (offset == 0)
	{
	  /* can't go on without correct range */
	  return NULL;
	}
      else
	{
	  indx_info->iss_range.key1 = stx_restore_regu_variable (thread_p, &xasl_unpack_info->packed_xasl[offset]);
	  if (indx_info->iss_range.key1 == NULL)
	    {
	      stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
	      return NULL;
	    }
	}

      indx_info->iss_range.key2 = NULL;
    }

  return ptr;
}

static char *
stx_build_key_info (THREAD_ENTRY * thread_p, char *ptr, KEY_INFO * key_info)
{
  int offset;
  int i;
  XASL_UNPACK_INFO *xasl_unpack_info = get_xasl_unpack_info_ptr (thread_p);

  ptr = or_unpack_int (ptr, &key_info->key_cnt);

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0 || key_info->key_cnt == 0)
    {
      key_info->key_ranges = NULL;
    }
  else
    {
      key_info->key_ranges =
	stx_restore_key_range_array (thread_p, &xasl_unpack_info->packed_xasl[offset], key_info->key_cnt);
      if (key_info->key_ranges == NULL)
	{
	  stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
	  return NULL;
	}
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0 || key_info->key_cnt == 0)
    {
      key_info->key_vals = NULL;
    }
  else
    {
      key_info->key_vals =
	stx_restore_key_val_array (thread_p, &xasl_unpack_info->packed_xasl[offset], key_info->key_cnt);
      if (key_info->key_vals == NULL)
	{
	  stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
	  return NULL;
	}
    }

  ptr = or_unpack_int (ptr, &i);
  key_info->is_constant = (bool) i;

  ptr = or_unpack_int (ptr, &i);
  key_info->key_limit_reset = (bool) i;

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      key_info->key_limit_l = NULL;
    }
  else
    {
      key_info->key_limit_l = stx_restore_regu_variable (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (key_info->key_limit_l == NULL)
	{
	  stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
	  return NULL;
	}
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      key_info->key_limit_u = NULL;
    }
  else
    {
      key_info->key_limit_u = stx_restore_regu_variable (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (key_info->key_limit_u == NULL)
	{
	  stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
	  return NULL;
	}
    }
  key_info->key_limit_l_conv = key_info->key_limit_l == NULL ? NULL
    : stx_plan_limit_converter (stx_value_type_of (key_info->key_limit_l->domain), &tp_Bigint_domain);
  key_info->key_limit_u_conv = key_info->key_limit_u == NULL ? NULL
    : stx_plan_limit_converter (stx_value_type_of (key_info->key_limit_u->domain), &tp_Bigint_domain);

  return ptr;
}

static char *
stx_build_cls_spec_type (THREAD_ENTRY * thread_p, char *ptr, CLS_SPEC_TYPE * cls_spec)
{
  int tmp, offset;
  XASL_UNPACK_INFO *xasl_unpack_info = get_xasl_unpack_info_ptr (thread_p);

  ptr = or_unpack_hfid (ptr, &cls_spec->hfid);
  ptr = or_unpack_oid (ptr, &cls_spec->cls_oid);

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      cls_spec->cls_regu_list_key = NULL;
    }
  else
    {
      cls_spec->cls_regu_list_key = stx_restore_regu_variable_list (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (cls_spec->cls_regu_list_key == NULL)
	{
	  goto error;
	}
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      cls_spec->cls_regu_list_pred = NULL;
    }
  else
    {
      cls_spec->cls_regu_list_pred = stx_restore_regu_variable_list (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (cls_spec->cls_regu_list_pred == NULL)
	{
	  goto error;
	}
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      cls_spec->cls_regu_list_rest = NULL;
    }
  else
    {
      cls_spec->cls_regu_list_rest = stx_restore_regu_variable_list (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (cls_spec->cls_regu_list_rest == NULL)
	{
	  goto error;
	}
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      cls_spec->cls_regu_list_range = NULL;
    }
  else
    {
      cls_spec->cls_regu_list_range = stx_restore_regu_variable_list (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (cls_spec->cls_regu_list_range == NULL)
	{
	  goto error;
	}
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      cls_spec->cls_output_val_list = NULL;
    }
  else
    {
      cls_spec->cls_output_val_list = stx_restore_outptr_list (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (cls_spec->cls_output_val_list == NULL)
	{
	  goto error;
	}
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      cls_spec->cls_regu_val_list = NULL;
    }
  else
    {
      cls_spec->cls_regu_val_list = stx_restore_regu_variable_list (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (cls_spec->cls_regu_val_list == NULL)
	{
	  goto error;
	}
    }

  ptr = or_unpack_int (ptr, &cls_spec->num_attrs_key);
  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0 || cls_spec->num_attrs_key == 0)
    {
      cls_spec->attrids_key = NULL;
    }
  else
    {
      cls_spec->attrids_key =
	stx_restore_int_array (thread_p, &xasl_unpack_info->packed_xasl[offset], cls_spec->num_attrs_key);
      if (cls_spec->attrids_key == NULL)
	{
	  goto error;
	}
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      cls_spec->cache_key = NULL;
    }
  else
    {
      cls_spec->cache_key = stx_restore_cache_attrinfo (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (cls_spec->cache_key == NULL)
	{
	  goto error;
	}
    }

  ptr = or_unpack_int (ptr, &cls_spec->num_attrs_pred);
  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0 || cls_spec->num_attrs_pred == 0)
    {
      cls_spec->attrids_pred = NULL;
    }
  else
    {
      cls_spec->attrids_pred =
	stx_restore_int_array (thread_p, &xasl_unpack_info->packed_xasl[offset], cls_spec->num_attrs_pred);
      if (cls_spec->attrids_pred == NULL)
	{
	  goto error;
	}
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      cls_spec->cache_pred = NULL;
    }
  else
    {
      cls_spec->cache_pred = stx_restore_cache_attrinfo (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (cls_spec->cache_pred == NULL)
	{
	  goto error;
	}
    }

  ptr = or_unpack_int (ptr, &cls_spec->num_attrs_rest);
  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0 || cls_spec->num_attrs_rest == 0)
    {
      cls_spec->attrids_rest = NULL;
    }
  else
    {
      cls_spec->attrids_rest =
	stx_restore_int_array (thread_p, &xasl_unpack_info->packed_xasl[offset], cls_spec->num_attrs_rest);
      if (cls_spec->attrids_rest == NULL)
	{
	  goto error;
	}
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      cls_spec->cache_rest = NULL;
    }
  else
    {
      cls_spec->cache_rest = stx_restore_cache_attrinfo (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (cls_spec->cache_rest == NULL)
	{
	  goto error;
	}
    }

  ptr = or_unpack_int (ptr, &tmp);
  cls_spec->schema_type = (ACCESS_SCHEMA_TYPE) tmp;

  ptr = or_unpack_int (ptr, &cls_spec->num_attrs_reserved);

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      cls_spec->cache_reserved = NULL;
    }
  else
    {
      cls_spec->cache_reserved =
	stx_restore_db_value_array_extra (thread_p, &xasl_unpack_info->packed_xasl[offset],
					  cls_spec->num_attrs_reserved, cls_spec->num_attrs_reserved);
      if (cls_spec->cache_reserved == NULL)
	{
	  goto error;
	}
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      cls_spec->cls_regu_list_reserved = NULL;
    }
  else
    {
      cls_spec->cls_regu_list_reserved =
	stx_restore_regu_variable_list (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (cls_spec->cls_regu_list_reserved == NULL)
	{
	  goto error;
	}
    }

  ptr = or_unpack_int (ptr, &cls_spec->num_attrs_range);
  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0 || cls_spec->num_attrs_range == 0)
    {
      cls_spec->attrids_range = NULL;
    }
  else
    {
      cls_spec->attrids_range =
	stx_restore_int_array (thread_p, &xasl_unpack_info->packed_xasl[offset], cls_spec->num_attrs_range);
      if (cls_spec->attrids_range == NULL)
	{
	  goto error;
	}
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      cls_spec->cache_range = NULL;
    }
  else
    {
      cls_spec->cache_range = stx_restore_cache_attrinfo (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (cls_spec->cache_range == NULL)
	{
	  goto error;
	}
    }

  return ptr;

error:
  stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
  return NULL;
}

static char *
stx_build_list_spec_type (THREAD_ENTRY * thread_p, char *ptr, LIST_SPEC_TYPE * list_spec_type)
{
  int offset;
  XASL_UNPACK_INFO *xasl_unpack_info = get_xasl_unpack_info_ptr (thread_p);

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      list_spec_type->xasl_node = NULL;
    }
  else
    {
      list_spec_type->xasl_node = stx_restore_xasl_node (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (list_spec_type->xasl_node == NULL)
	{
	  goto error;
	}
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      list_spec_type->list_regu_list_pred = NULL;
    }
  else
    {
      list_spec_type->list_regu_list_pred =
	stx_restore_regu_variable_list (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (list_spec_type->list_regu_list_pred == NULL)
	{
	  goto error;
	}
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      list_spec_type->list_regu_list_rest = NULL;
    }
  else
    {
      list_spec_type->list_regu_list_rest =
	stx_restore_regu_variable_list (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (list_spec_type->list_regu_list_rest == NULL)
	{
	  goto error;
	}
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      list_spec_type->list_regu_list_build = NULL;
    }
  else
    {
      list_spec_type->list_regu_list_build =
	stx_restore_regu_variable_list (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (list_spec_type->list_regu_list_build == NULL)
	{
	  goto error;
	}
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      list_spec_type->list_regu_list_probe = NULL;
    }
  else
    {
      list_spec_type->list_regu_list_probe =
	stx_restore_regu_variable_list (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (list_spec_type->list_regu_list_probe == NULL)
	{
	  goto error;
	}
    }

  ptr = or_unpack_int (ptr, (int *) &list_spec_type->hash_list_scan_yn);

  return ptr;

error:
  stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
  return NULL;
}

static char *
stx_build_showstmt_spec_type (THREAD_ENTRY * thread_p, char *ptr, SHOWSTMT_SPEC_TYPE * showstmt_spec_type)
{
  int offset;
  int val;
  XASL_UNPACK_INFO *xasl_unpack_info = get_xasl_unpack_info_ptr (thread_p);

  ptr = or_unpack_int (ptr, &val);
  showstmt_spec_type->show_type = (SHOWSTMT_TYPE) val;

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      showstmt_spec_type->arg_list = NULL;
    }
  else
    {
      showstmt_spec_type->arg_list = stx_restore_regu_variable_list (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (showstmt_spec_type->arg_list == NULL)
	{
	  goto error;
	}
    }

  return ptr;

error:
  stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
  return NULL;
}

static char *
stx_build_rlist_spec_type (THREAD_ENTRY * thread_p, char *ptr, REGUVAL_LIST_SPEC_TYPE * spec, OUTPTR_LIST * outptr_list)
{
  assert (ptr != NULL && spec != NULL);

  if (outptr_list == NULL)
    {
      stx_set_xasl_errcode (thread_p, ER_QPROC_INVALID_XASLNODE);
      return NULL;
    }
  spec->valptr_list = outptr_list;

  return ptr;
}

static char *
stx_build_set_spec_type (THREAD_ENTRY * thread_p, char *ptr, SET_SPEC_TYPE * set_spec)
{
  int offset;
  XASL_UNPACK_INFO *xasl_unpack_info = get_xasl_unpack_info_ptr (thread_p);

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      set_spec->set_ptr = NULL;
    }
  else
    {
      set_spec->set_ptr = stx_restore_regu_variable (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (set_spec->set_ptr == NULL)
	{
	  stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
	  return NULL;
	}
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      set_spec->set_regu_list = NULL;
    }
  else
    {
      set_spec->set_regu_list = stx_restore_regu_variable_list (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (set_spec->set_regu_list == NULL)
	{
	  stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
	  return NULL;
	}
    }

  return ptr;
}

static char *
stx_build_method_spec_type (THREAD_ENTRY * thread_p, char *ptr, METHOD_SPEC_TYPE * method_spec)
{
  int offset;
  XASL_UNPACK_INFO *xasl_unpack_info = get_xasl_unpack_info_ptr (thread_p);

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      method_spec->xasl_node = NULL;
    }
  else
    {
      method_spec->xasl_node = stx_restore_xasl_node (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (method_spec->xasl_node == NULL)
	{
	  stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
	  return NULL;
	}
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      method_spec->method_regu_list = NULL;
    }
  else
    {
      method_spec->method_regu_list = stx_restore_regu_variable_list (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (method_spec->method_regu_list == NULL)
	{
	  stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
	  return NULL;
	}
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      method_spec->sig_array = NULL;
    }
  else
    {
      method_spec->sig_array = stx_restore_pl_sig_array (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (method_spec->sig_array == NULL)
	{
	  stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
	  return NULL;
	}
    }

  return ptr;
}

static char *
stx_build_dblink_spec_type (THREAD_ENTRY * thread_p, char *ptr, DBLINK_SPEC_TYPE * dblink_spec)
{
  int offset;
  XASL_UNPACK_INFO *xasl_unpack_info = get_xasl_unpack_info_ptr (thread_p);

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      dblink_spec->dblink_regu_list_pred = NULL;
    }
  else
    {
      dblink_spec->dblink_regu_list_pred =
	stx_restore_regu_variable_list (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (dblink_spec->dblink_regu_list_pred == NULL)
	{
	  goto error;
	}
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      dblink_spec->dblink_regu_list_rest = NULL;
    }
  else
    {
      dblink_spec->dblink_regu_list_rest =
	stx_restore_regu_variable_list (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (dblink_spec->dblink_regu_list_rest == NULL)
	{
	  goto error;
	}
    }

  ptr = or_unpack_int (ptr, &dblink_spec->corr_key_count);

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      dblink_spec->corr_key_regu_list = NULL;
    }
  else
    {
      dblink_spec->corr_key_regu_list =
	stx_restore_regu_variable_list (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (dblink_spec->corr_key_regu_list == NULL)
	{
	  goto error;
	}
    }

  /* host variable count */
  ptr = or_unpack_int (ptr, &dblink_spec->host_var_count);
  if (dblink_spec->host_var_count > 0)
    {
      ptr = or_unpack_int (ptr, &offset);
      dblink_spec->host_var_index =
	stx_restore_int_array (thread_p, &xasl_unpack_info->packed_xasl[offset], dblink_spec->host_var_count);
      if (dblink_spec->host_var_index == NULL)
	{
	  goto error;
	}
    }

  dblink_spec->conn_url = stx_restore_string (thread_p, ptr);
  dblink_spec->conn_user = stx_restore_string (thread_p, ptr);
  dblink_spec->conn_password = stx_restore_string (thread_p, ptr);
  dblink_spec->conn_sql = stx_restore_string (thread_p, ptr);

  return ptr;

error:
  stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
  return NULL;
}

static char *
stx_build_val_list (THREAD_ENTRY * thread_p, char *ptr, VAL_LIST * val_list)
{
  int offset, i;
  QPROC_DB_VALUE_LIST value_list = NULL;
  XASL_UNPACK_INFO *xasl_unpack_info = get_xasl_unpack_info_ptr (thread_p);

  ptr = or_unpack_int (ptr, &val_list->val_cnt);

  value_list =
    (QPROC_DB_VALUE_LIST) stx_alloc_struct (thread_p, sizeof (struct qproc_db_value_list) * val_list->val_cnt);
  if (val_list->val_cnt)
    {
      if (value_list == NULL)
	{
	  stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
	  return NULL;
	}
    }

  for (i = 0; i < val_list->val_cnt; i++)
    {
      ptr = or_unpack_int (ptr, &offset);
      if (offset == 0)
	{
	  value_list[i].val = NULL;
	}
      else
	{
	  value_list[i].val = stx_restore_db_value (thread_p, &xasl_unpack_info->packed_xasl[offset]);
	  if (value_list[i].val == NULL)
	    {
	      stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
	      return NULL;
	    }
	  assert (value_list[i].val->need_clear == false);
	}

      ptr = stx_unpack_domain (thread_p, ptr, &value_list[i].dom);
      if (value_list[i].dom == NULL)
	{
	  stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
	  return NULL;
	}
      value_list[i].dom = tp_domain_cache (value_list[i].dom);

      if (i < val_list->val_cnt - 1)
	{
	  value_list[i].next = (QPROC_DB_VALUE_LIST) (&value_list[i + 1]);
	}
      else
	{
	  value_list[i].next = NULL;
	}
    }

  val_list->valp = value_list;

  return ptr;
}

#if defined(ENABLE_UNUSED_FUNCTION)
static char *
stx_build_db_value_list (THREAD_ENTRY * thread_p, char *ptr, QPROC_DB_VALUE_LIST value_list)
{
  int offset;
  XASL_UNPACK_INFO *xasl_unpack_info = stx_get_xasl_unpack_info_ptr (thread_p);

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      value_list->next = NULL;
    }
  else
    {
      value_list->next = stx_restore_db_value_list (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (value_list->next == NULL)
	{
	  stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
	  return NULL;
	}
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      value_list->val = NULL;
    }
  else
    {
      value_list->val = stx_restore_db_value (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (value_list->val == NULL)
	{
	  stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
	  return NULL;
	}
    }

  return ptr;
}
#endif

static char *
stx_build_regu_variable (THREAD_ENTRY * thread_p, char *ptr, REGU_VARIABLE * regu_var)
{
  int tmp, offset;

  XASL_UNPACK_INFO *xasl_unpack_info = get_xasl_unpack_info_ptr (thread_p);

  ptr = or_unpack_int (ptr, &tmp);
  regu_var->type = (REGU_DATATYPE) tmp;
  /* a regu value list is a container of values, not a value: it carries no domain */
  regu_var->domain = NULL;
  if (regu_var->type != TYPE_REGU_VAR_LIST)
    {
      ptr = stx_unpack_domain (thread_p, ptr, &regu_var->domain);
    }

  /* CBRD-27583: the domain the value is read in, and the converter into the domain its consumer wants */
  ptr = or_unpack_int (ptr, &tmp);
  regu_var->original_domain = regu_var->domain;
  regu_var->conv = NULL;
  regu_var->conv_mode = 0;
  if (tmp)
    {
      ptr = stx_unpack_domain (thread_p, ptr, &regu_var->original_domain);
      ptr = or_unpack_int (ptr, &tmp);
      regu_var->conv_mode = (unsigned char) tmp;
      regu_var->conv = (tmp & REGU_CONV_SELECTION) == REGU_CONV_ENUM_NAME ? domain_enumeration_name_converter ()
	: (tmp & REGU_CONV_SELECTION) == REGU_CONV_CHAR_PREFIX ? domain_char_prefix_converter ()
	: tp_value_find_converter (TP_DOMAIN_TYPE (regu_var->original_domain), regu_var->domain,
				   (DOMAIN_CONVERT_MODE) (tmp & REGU_CONV_SELECTION));
      assert (regu_var->conv != NULL);
    }

  ptr = or_unpack_int (ptr, &regu_var->flags);
  assert (!REGU_VARIABLE_IS_FLAGED (regu_var, REGU_VARIABLE_FETCH_ALL_CONST));
  assert (!REGU_VARIABLE_IS_FLAGED (regu_var, REGU_VARIABLE_FETCH_NOT_CONST));
  assert (!REGU_VARIABLE_IS_FLAGED (regu_var, REGU_VARIABLE_INFER_COLLATION));

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      regu_var->vfetch_to = NULL;
    }
  else
    {
      regu_var->vfetch_to = stx_restore_db_value (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (regu_var->vfetch_to == NULL)
	{
	  goto error;
	}
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      regu_var->xasl = NULL;
    }
  else
    {
      regu_var->xasl = stx_restore_xasl_node (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (regu_var->xasl == NULL)
	{
	  goto error;
	}
    }

  /* the converted value's holder: the compiler gave a converting regu its own */
  assert (regu_var->conv == NULL || regu_var->vfetch_to != NULL);

  ptr = stx_unpack_regu_variable_value (thread_p, ptr, regu_var);

  return ptr;

error:
  stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
  return NULL;
}

static char *
stx_unpack_regu_variable_value (THREAD_ENTRY * thread_p, char *ptr, REGU_VARIABLE * regu_var)
{
  REGU_VALUE_LIST *regu_list;
  REGU_VARIABLE_LIST regu_var_list = NULL;
  int offset;
  XASL_UNPACK_INFO *xasl_unpack_info_p = get_xasl_unpack_info_ptr (thread_p);

  assert (ptr != NULL && regu_var != NULL);

  switch (regu_var->type)
    {
    case TYPE_REGU_VAR_LIST:
      ptr = stx_build_regu_variable_list (thread_p, ptr, &regu_var_list);
      if (ptr == NULL)
	{
	  goto error;
	}
      regu_var->value.regu_var_list = regu_var_list;
      break;

    case TYPE_REGUVAL_LIST:
      regu_list = stx_regu_value_list_alloc_and_init (thread_p);

      if (regu_list == NULL)
	{
	  goto error;
	}

      ptr = stx_build_regu_value_list (thread_p, ptr, regu_list, regu_var->domain);
      if (ptr == NULL)
	{
	  goto error;
	}

      regu_var->value.reguval_list = regu_list;
      break;

    case TYPE_DBVAL:
      ptr = stx_build_db_value (thread_p, ptr, &regu_var->value.dbval);
      if (xasl_unpack_info_p->use_xasl_clone && !db_value_is_null (&regu_var->value.dbval))
	{
	  REGU_VARIABLE_SET_FLAG (regu_var, REGU_VARIABLE_CLEAR_AT_CLONE_DECACHE);
	}
      break;

    case TYPE_CONSTANT:
    case TYPE_ORDERBY_NUM:
      ptr = or_unpack_int (ptr, &offset);
      if (offset == 0)
	{
	  regu_var->value.dbvalptr = NULL;
	}
      else
	{
	  regu_var->value.dbvalptr = stx_restore_db_value (thread_p, &xasl_unpack_info_p->packed_xasl[offset]);
	  if (regu_var->value.dbvalptr == NULL)
	    {
	      goto error;
	    }
	  if (xasl_unpack_info_p->use_xasl_clone && regu_var->value.dbvalptr->need_clear)
	    {
	      REGU_VARIABLE_SET_FLAG (regu_var, REGU_VARIABLE_CLEAR_AT_CLONE_DECACHE);
	    }
	}
      break;

    case TYPE_INARITH:
    case TYPE_OUTARITH:
      ptr = or_unpack_int (ptr, &offset);
      if (offset == 0)
	{
	  regu_var->value.arithptr = NULL;
	}
      else
	{
	  regu_var->value.arithptr = stx_restore_arith_type (thread_p, &xasl_unpack_info_p->packed_xasl[offset]);
	  if (regu_var->value.arithptr == NULL)
	    {
	      goto error;
	    }
	}
      break;

    case TYPE_FUNC:
      ptr = or_unpack_int (ptr, &offset);
      if (offset == 0)
	{
	  regu_var->value.funcp = NULL;
	}
      else
	{
	  regu_var->value.funcp = stx_restore_function_type (thread_p, &xasl_unpack_info_p->packed_xasl[offset]);
	  if (regu_var->value.funcp == NULL)
	    {
	      goto error;
	    }
	}
      break;

    case TYPE_SP:
      ptr = or_unpack_int (ptr, &offset);
      if (offset == 0)
	{
	  regu_var->value.sp_ptr = NULL;
	}
      else
	{
	  regu_var->value.sp_ptr = stx_restore_sp_type (thread_p, &xasl_unpack_info_p->packed_xasl[offset]);
	  if (regu_var->value.sp_ptr == NULL)
	    {
	      goto error;
	    }
	}
      break;

    case TYPE_ATTR_ID:
    case TYPE_SHARED_ATTR_ID:
    case TYPE_CLASS_ATTR_ID:
      ptr = stx_build_attr_descr (thread_p, ptr, &regu_var->value.attr_descr);
      break;

    case TYPE_LIST_ID:
      ptr = or_unpack_int (ptr, &offset);
      if (offset == 0)
	{
	  regu_var->value.srlist_id = NULL;
	}
      else
	{
	  regu_var->value.srlist_id = stx_restore_srlist_id (thread_p, &xasl_unpack_info_p->packed_xasl[offset]);
	  if (regu_var->value.srlist_id == NULL)
	    {
	      goto error;
	    }
	}
      break;

    case TYPE_POSITION:
      ptr = stx_build_pos_descr (ptr, &regu_var->value.pos_descr);
      break;

    case TYPE_POS_VALUE:
      ptr = or_unpack_int (ptr, &regu_var->value.val_pos);
      break;

    case TYPE_OID:
    case TYPE_CLASSOID:
      break;

    default:
      stx_set_xasl_errcode (thread_p, ER_QPROC_INVALID_XASLNODE);
      return NULL;
    }

  return ptr;

error:
  stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
  return NULL;
}

static char *
stx_build_attr_descr (THREAD_ENTRY * thread_p, char *ptr, ATTR_DESCR * attr_descr)
{
  int tmp, offset;
  XASL_UNPACK_INFO *xasl_unpack_info = get_xasl_unpack_info_ptr (thread_p);

  ptr = or_unpack_int (ptr, &tmp);
  attr_descr->id = (CL_ATTR_ID) tmp;

  ptr = or_unpack_int (ptr, &tmp);
  attr_descr->type = (DB_TYPE) tmp;

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      attr_descr->cache_attrinfo = NULL;
    }
  else
    {
      attr_descr->cache_attrinfo = stx_restore_cache_attrinfo (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (attr_descr->cache_attrinfo == NULL)
	{
	  stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
	  return NULL;
	}
    }

  attr_descr->cache_dbvalp = NULL;
  attr_descr->cache_slot = NULL;

  return ptr;
}

/*
 * stx_unpack_domain () - CBRD-27817: or_unpack_domain, counting a domain the compilation left to the values (a
 *   variable type, or a collation left to them: LEAVE, ENFORCE), in itself or in an element's, for the plan's load
 *   check (stx_map_stream_to_xasl)
 *   thread_p(in): the unpacking thread, NULL for the current one
 */
static bool
stx_domain_is_decided (const TP_DOMAIN * domain)
{
  for (; domain != NULL; domain = domain->next)
    {
      if (TP_DOMAIN_TYPE (domain) == DB_TYPE_VARIABLE || TP_DOMAIN_COLLATION_FLAG (domain) != TP_DOMAIN_COLL_NORMAL
	  || !stx_domain_is_decided (domain->setdomain))
	{
	  return false;
	}
    }
  return true;
}

static char *
stx_unpack_domain (THREAD_ENTRY * thread_p, char *ptr, TP_DOMAIN ** domain)
{
  ptr = or_unpack_domain (ptr, domain, NULL);
  stx_check_domain (thread_p != NULL ? thread_p : thread_get_thread_entry_info (), *domain);
  if (ptr == NULL || stx_domain_is_decided (*domain))
    {
      return ptr;
    }
  XASL_UNPACK_INFO *info = get_xasl_unpack_info_ptr (thread_p != NULL ? thread_p : thread_get_thread_entry_info ());
  if (info->n_undecided++ == 0)
    {
      info->undecided_type = (int) TP_DOMAIN_TYPE (*domain);
    }
  return ptr;
}

static char *
stx_build_pos_descr (char *ptr, QFILE_TUPLE_VALUE_POSITION * position_descr)
{
  ptr = or_unpack_int (ptr, &position_descr->pos_no);
  ptr = stx_unpack_domain (NULL, ptr, &position_descr->dom);

  return ptr;
}

/*
 * stx_arith_cast_target () - CBRD-27583: the domain an operator's kernel casts a value of operand i into
 *   (fetch_arith_ops.c, expr_compile.c)
 *   return: the domain; NULL where the kernel casts no value of operand i
 *   src_type(in): the value's type: the operand's, or the value the kernel makes (a PREDICATE's truth value, a
 *		   SYS_CONNECT_BY_PATH's path) or reads (a SYS_CONNECT_BY_PATH's argument, [1])
 */
static const TP_DOMAIN *
stx_arith_cast_target (const ARITH_TYPE * arith, int i, DB_TYPE src_type)
{
  switch (arith->opcode)
    {
    case T_CAST:
    case T_CAST_WRAP:
    case T_CAST_NOFAIL:
      return i == 1 ? arith->domain : NULL;
    case T_NVL:
    case T_IFNULL:
    case T_COALESCE:
    case T_CASE:
    case T_DECODE:
    case T_IF:
    case T_CONCAT_WS:
    case T_LEAST:
    case T_GREATEST:
      return i < 2 ? arith->domain : NULL;
    case T_NVL2:
      return i > 0 ? arith->domain : NULL;
    case T_NULLIF:
    case T_PREDICATE:
      return i == 0 ? arith->domain : NULL;
    case T_SYS_CONNECT_BY_PATH:
      /* its path into its domain; a value of its argument into a string */
      return i == 0 ? arith->domain : i == 1 ? &tp_String_domain : NULL;
    case T_CONCAT:
      /* one operand casts; two concatenate as strings (qdata_strcat_dbval) */
      return arith->rightptr == NULL ? (i == 0 ? arith->domain : NULL)
	: i < 2 && src_type != DB_TYPE_VARIABLE ? arith->domain : NULL;
    case T_STRCAT:
    case T_ADD:
      /* a concatenation's operand that is its value, the other being a NULL string (oracle_style_empty_string,
       * qdata_strcat_dbval) */
      return i < 2 && src_type != DB_TYPE_VARIABLE && arith->domain != NULL
	&& TP_IS_CHAR_BIT_TYPE (TP_DOMAIN_TYPE (arith->domain)) ? arith->domain : NULL;
    case T_OCTET_LENGTH:
      return i != 1 || TP_IS_STRING_TYPE (src_type) ? NULL
	: src_type == DB_TYPE_BFILE || src_type == DB_TYPE_BLOB ? &tp_VarBit_domain : &tp_Char_domain;
    case T_BIT_LENGTH:
      return i != 1 || TP_IS_CHAR_TYPE (src_type) || src_type == DB_TYPE_BIT || src_type == DB_TYPE_VARBIT ? NULL
	: src_type == DB_TYPE_BFILE || src_type == DB_TYPE_BLOB ? &tp_VarBit_domain : &tp_Char_domain;
    case T_TO_DATE:
    case T_TO_TIME:
    case T_TO_TIMESTAMP:
    case T_TO_TIMESTAMP_TZ:
    case T_TO_DATETIME:
    case T_TO_DATETIME_TZ:
      return i == 0 && !TP_IS_CHAR_TYPE (src_type) ? &tp_Char_domain : NULL;
    case T_LEFT:
    case T_RIGHT:
      return i == 1 ? &tp_Integer_domain : NULL;
    case T_HEX:
      /* a number's digits are its BIGINT's, a value neither a number nor a string its CHAR's (db_hex) */
      return i != 1 || TP_IS_CHAR_TYPE (src_type) || TP_IS_BIT_TYPE (src_type) ? NULL
	: TP_IS_NUMERIC_TYPE (src_type) ? &tp_Bigint_domain : &tp_Char_domain;
    case T_ASCII:
      /* a number's or a date's first character is its CHAR's (db_ascii) */
      return i == 1 && (TP_IS_NUMERIC_TYPE (src_type) || TP_IS_DATE_OR_TIME_TYPE (src_type)) ? &tp_Char_domain : NULL;
    case T_TO_CHAR:
      /* a string is coerced into the result's domain (db_to_char_with_converter) */
      return i == 0 && TP_IS_CHAR_TYPE (src_type) ? arith->domain : NULL;
    case T_TO_ENUMERATION_VALUE:
      /* the value assigned to an ENUM is cast into its domain (db_value_to_enumeration_value) */
      return i == 1 ? arith->domain : NULL;
    default:
      return NULL;
    }
}

/* the bytes a string operand's value takes at most, as the plan tells: a node's own bound, else the declared length;
 * -1 where it tells none */
static int
stx_string_operand_size (const REGU_VARIABLE * operand)
{
  if (operand == NULL)
    {
      return -1;
    }
  if ((operand->type == TYPE_INARITH || operand->type == TYPE_OUTARITH) && operand->value.arithptr->kept.max_size > 0)
    {
      return operand->value.arithptr->kept.max_size - 1;
    }
  const TP_DOMAIN *domain = operand->domain;
  if (domain == NULL || !TP_IS_CHAR_TYPE (TP_DOMAIN_TYPE (domain)) || domain->precision <= 0
      || domain->precision > QSTR_KEPT_BUFFER_LIMIT)
    {
      return -1;
    }
  return domain->precision * INTL_CODESET_MULT (TP_DOMAIN_CODESET (domain));
}

/*
 * stx_arith_kept_size () - the size of the buffer a node keeps for its results (ARITH_TYPE.kept), its operands restored
 *   return: bytes, or 0: the node takes and frees memory at each row, as its results have no bound the plan tells or
 *	     one over QSTR_KEPT_BUFFER_LIMIT.  A result over its bound (a longer bind, another codeset) is not wrong:
 *	     the operator takes memory for that row (qstr_alloc_result)
 */
static int
stx_arith_kept_size (const ARITH_TYPE * arith)
{
  int size;

  if (arith->domain == NULL || TP_DOMAIN_TYPE (arith->domain) != DB_TYPE_VARCHAR)
    {
      return 0;
    }
  switch (arith->opcode)
    {
    case T_CONCAT:
    case T_STRCAT:
      {
	const int left = stx_string_operand_size (arith->leftptr);
	const int right = stx_string_operand_size (arith->rightptr);
	size = left < 0 || right < 0 ? -1 : left + right;
	break;
      }
    case T_SUBSTRING:
      size = stx_string_operand_size (arith->leftptr);
      break;
    default:
      return 0;
    }
  return size >= 0 && size < QSTR_KEPT_BUFFER_LIMIT ? size + 1 : 0;
}

static char *
stx_build_arith_type (THREAD_ENTRY * thread_p, char *ptr, ARITH_TYPE * arith_type)
{
  int tmp, offset;
  XASL_UNPACK_INFO *xasl_unpack_info = get_xasl_unpack_info_ptr (thread_p);

  ptr = stx_unpack_domain (thread_p, ptr, &arith_type->domain);

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      arith_type->value = NULL;
    }
  else
    {
      arith_type->value = stx_restore_db_value (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (arith_type->value == NULL)
	{
	  goto error;
	}
      assert (arith_type->value->need_clear == false);
    }

  ptr = or_unpack_int (ptr, &tmp);
  arith_type->opcode = (OPERATOR_TYPE) tmp;

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      arith_type->leftptr = NULL;
    }
  else
    {
      arith_type->leftptr = stx_restore_regu_variable (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (arith_type->leftptr == NULL)
	{
	  goto error;
	}
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      arith_type->rightptr = NULL;
    }
  else
    {
      arith_type->rightptr = stx_restore_regu_variable (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (arith_type->rightptr == NULL)
	{
	  goto error;
	}
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      arith_type->thirdptr = NULL;
    }
  else
    {
      arith_type->thirdptr = stx_restore_regu_variable (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (arith_type->thirdptr == NULL)
	{
	  goto error;
	}
    }

  ptr = or_unpack_int (ptr, &tmp);
  arith_type->misc_operand = (MISC_OPERAND) tmp;
  ptr = or_unpack_int (ptr, &arith_type->fails);

  if (arith_type->opcode == T_CASE || arith_type->opcode == T_DECODE || arith_type->opcode == T_PREDICATE
      || arith_type->opcode == T_IF)
    {
      ptr = or_unpack_int (ptr, &offset);
      if (offset == 0)
	{
	  arith_type->pred = NULL;
	}
      else
	{
	  arith_type->pred = stx_restore_pred_expr (thread_p, &xasl_unpack_info->packed_xasl[offset]);
	  if (arith_type->pred == NULL)
	    {
	      goto error;
	    }
	}
    }
  else
    {
      arith_type->pred = NULL;
    }

  /* These members are only used on server internally. */
  arith_type->rand_seed = NULL;
  arith_type->kept.buf = NULL;
  /* an index's expression is evaluated outside a query, which has no one end that frees the buffer */
  arith_type->kept.max_size = xasl_unpack_info->index_stream ? 0 : stx_arith_kept_size (arith_type);

  /* CBRD-27583: NVL, IFNULL, COALESCE, NVL2, NULLIF, LEAST and GREATEST cast the operand a row picks into
   * the node's domain, which XASL generation fixed; a node of no fixed domain is the generation's defect, refused here
   * rather than given the common domain of each row's values */
  switch (arith_type->opcode)
    {
    case T_NVL:
    case T_IFNULL:
    case T_COALESCE:
    case T_NVL2:
    case T_NULLIF:
    case T_LEAST:
    case T_GREATEST:
      if (arith_type->domain == NULL || TP_DOMAIN_TYPE (arith_type->domain) == DB_TYPE_VARIABLE)
	{
	  assert (false);
	  stx_set_xasl_errcode (thread_p, domain_unresolved_error (-1, DB_TYPE_VARIABLE));
	  return NULL;
	}
      break;
    default:
      break;
    }

  /* CBRD-27583: the converters of the casts the operator's kernel makes, from its operands' domains, as an
   * assignment; a value of another type or a domain not fixed looks its converter up at the row (arith_cast_value) */
  for (int i = 0; i < 3; i++)
    {
      const REGU_VARIABLE *operand =
	i == 0 ? arith_type->leftptr : i == 1 ? arith_type->rightptr : arith_type->thirdptr;
      const TP_DOMAIN *source = operand != NULL ? operand->domain : NULL;
      if (arith_type->opcode == T_PREDICATE)
	{
	  source = &tp_Integer_domain;	/* its truth value */
	}
      else if (arith_type->opcode == T_SYS_CONNECT_BY_PATH)
	{
	  /* [0] its path; [1] its argument's value, which the kernel reads past the cast to a string generation put
	   * over a column and casts itself (qdata_evaluate_sys_connect_by_path): an argument of no fixed domain looks
	   * its converter up there */
	  const REGU_VARIABLE *argument = arith_type->leftptr;
	  if (argument != NULL && argument->type == TYPE_INARITH && argument->value.arithptr != NULL
	      && argument->value.arithptr->opcode == T_CAST)
	    {
	      argument = argument->value.arithptr->rightptr;
	    }
	  source = i == 0 ? &tp_String_domain
	    : i == 1 && argument != NULL && stx_domain_is_fixed (argument->domain) ? argument->domain : NULL;
	}
      const DB_TYPE src_type = source != NULL ? TP_DOMAIN_TYPE (source) : DB_TYPE_NULL;
      const TP_DOMAIN *target = stx_arith_cast_target (arith_type, i, src_type);

      arith_type->conv[i] = NULL;
      arith_type->conv_type[i] = DB_TYPE_NULL;
      if (target == NULL || src_type == DB_TYPE_NULL)
	{
	  continue;
	}
      /* XASL generation fixed the type of every operand a kernel casts */
      assert (src_type != DB_TYPE_VARIABLE);
      if (stx_domain_is_fixed (source) && stx_domain_is_fixed (target))
	{
	  arith_type->conv[i] = tp_value_find_converter (src_type, target, DOMAIN_CONVERT_ASSIGN);
	  arith_type->conv_type[i] = src_type;
	}
    }

  /* CBRD-27583: an addition, subtraction, multiplication or division computes over its operands' domains, which
   * XASL generation fixed (an operand of another type converts at its regu); an operand of no fixed domain is the
   * generation's defect, refused here rather than decided at each row.
   * The reset zeroes the whole union: FIELD, NULLIF, LEAST and GREATEST set compares below, any other node keeps NULL */
  memset (&arith_type->decided, 0, sizeof (arith_type->decided));
  if (arith_decides_arith (arith_type))
    {
      if (arith_type->leftptr == NULL || arith_type->rightptr == NULL || arith_type->leftptr->domain == NULL
	  || TP_DOMAIN_TYPE (arith_type->leftptr->domain) == DB_TYPE_VARIABLE || arith_type->rightptr->domain == NULL
	  || TP_DOMAIN_TYPE (arith_type->rightptr->domain) == DB_TYPE_VARIABLE)
	{
	  stx_set_xasl_errcode (thread_p, domain_unresolved_error (-1, DB_TYPE_VARIABLE));
	  return NULL;
	}
      const DOMAIN_OPERAND operands[2] = {
	{arith_type->leftptr->domain, TP_DOMAIN_TYPE (arith_type->leftptr->domain), -1, false},
	{arith_type->rightptr->domain, TP_DOMAIN_TYPE (arith_type->rightptr->domain), -1, false}
      };
      if (xasl_unpack_info->index_stream)
	{
	  /* a filter or function index stream carries no decision */
	  DOMAIN_OPERAND_COERCION coercion = DOMAIN_OPERAND_COERCION ();
	  domain_resolve_operand_coercion (arith_type->opcode, operands, &coercion);
	  arith_type->decided.arith = coercion.arith;
	}
      else
	{
	  /* the compiler's decision (xts_arith_decided) */
	  int decided;
	  ptr = or_unpack_int (ptr, &decided);
	  arith_type->decided.arith.kind = (DOMAIN_ARITH_KIND) (decided & 0xFF);
	  arith_type->decided.arith.type = (DB_TYPE) ((decided >> 8) & 0xFF);
	}
    }

  /* CBRD-27583: the comparisons FIELD, NULLIF, LEAST and GREATEST make - the compiler's (xts_process_arith_type),
   * a filter or function index stream's by stx_decide_stream_compare */
  if (arith_type->opcode == T_FIELD || arith_type->opcode == T_NULLIF || arith_type->opcode == T_LEAST
      || arith_type->opcode == T_GREATEST)
    {
      /* FIELD compares its third operand with the left (the innermost node of a FIELD, REGU_VARIABLE_FIELD_COMPARE)
       * and the right, the others their two operands */
      const bool field = arith_type->opcode == T_FIELD;
      REGU_VARIABLE *const sides[2][2] = {
	{field ? arith_type->thirdptr : arith_type->leftptr, field ? arith_type->leftptr : arith_type->rightptr},
	{arith_type->thirdptr, arith_type->rightptr}
      };
      DOMAIN_COMPARE *compares = stx_alloc_compares (thread_p, field ? 2 : 1);
      if (compares == NULL)
	{
	  return NULL;
	}
      for (int k = 0; k < (field ? 2 : 1); k++)
	{
	  bool by_type = true;
	  if (xasl_unpack_info->index_stream)
	    {
	      /* a filter or function index stream carries no decision */
	      const int error = stx_decide_stream_compare ("arith", sides[k][0], sides[k][1], &compares[k]);
	      if (error != NO_ERROR)
		{
		  stx_set_xasl_errcode (thread_p, error);
		  return NULL;
		}
	    }
	  else
	    {
	      /* the compiler's decision, looked up */
	      ptr = stx_unpack_compare (ptr, &compares[k], &by_type);
	    }
	  /* CBRD-27583: the compiler decides the comparison from the domains */
	  assert (by_type);
	}
      arith_type->decided.compares = compares;
    }

  /* CBRD-27583: the converter of the operator's value into the node's domain (qdata_coerce_result_to_domain),
   * looked up for the type the value has (arith_result_type) */
  {
    const DB_TYPE planned = arith_result_type (arith_type);
    arith_type->result_conv = planned == DB_TYPE_NULL || arith_type->domain == NULL
      || domain_is_variable (arith_type->domain) ? NULL
      : tp_value_find_converter (planned, arith_type->domain, DOMAIN_CONVERT_IMPLICIT);
  }

  return ptr;

error:
  stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
  return NULL;
}

static char *
stx_build_aggregate_type (THREAD_ENTRY * thread_p, char *ptr, AGGREGATE_TYPE * aggregate)
{
  int offset, flagint = 0;
  int tmp;
  XASL_UNPACK_INFO *xasl_unpack_info_p = get_xasl_unpack_info_ptr (thread_p);

  assert (ptr != NULL && aggregate != NULL);

  /* server-side runtime state, never part of the stream */
  aggregate->is_answered = false;
  aggregate->distinct_mem = false;
  aggregate->distinct_listed = false;
  aggregate->distinct_cnt = 0;
  aggregate->distinct_vals = NULL;
  aggregate->operand_prog = NULL;
  aggregate->operand_prog_idx = NULL;
  aggregate->operand_prog_state = 0;
  aggregate->operand_prog_base = -1;
  aggregate->operand_prog_share_spec = NULL;
  aggregate->operand_prog_link_stamp = 0;
  aggregate->operand_prog_image = NULL;	/* the list head's: set by the proc that owns the list */
  aggregate->operand_prog_image_size = 0;

  /* domain */
  ptr = stx_unpack_domain (thread_p, ptr, &aggregate->domain);

  /* accumulator */
  aggregate->accumulator.clear_value_at_clone_decache = false;
  /* execution-only fields are not part of the stream, so initialize them here */
  aggregate->accumulator.shared_from = 0;
  aggregate->accumulator.sum_acc.is_active = false;
  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      aggregate->accumulator.value = NULL;
    }
  else
    {
      aggregate->accumulator.value = stx_restore_db_value (thread_p, &xasl_unpack_info_p->packed_xasl[offset]);
      if (aggregate->accumulator.value == NULL)
	{
	  goto error;
	}
      if (xasl_unpack_info_p->use_xasl_clone && !db_value_is_null (aggregate->accumulator.value))
	{
	  aggregate->accumulator.clear_value_at_clone_decache = true;
	}
    }

  aggregate->accumulator.clear_value2_at_clone_decache = false;
  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      aggregate->accumulator.value2 = NULL;
    }
  else
    {
      aggregate->accumulator.value2 = stx_restore_db_value (thread_p, &xasl_unpack_info_p->packed_xasl[offset]);
      if (aggregate->accumulator.value2 == NULL)
	{
	  goto error;
	}
      if (xasl_unpack_info_p->use_xasl_clone && !db_value_is_null (aggregate->accumulator.value2))
	{
	  aggregate->accumulator.clear_value2_at_clone_decache = true;
	}
    }

  ptr = or_unpack_int64 (ptr, &aggregate->accumulator.curr_cnt);

  /* next */
  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      aggregate->next = NULL;
    }
  else
    {
      aggregate->next = stx_restore_aggregate_type (thread_p, &xasl_unpack_info_p->packed_xasl[offset]);
      if (aggregate->next == NULL)
	{
	  goto error;
	}
    }

  /* function */
  ptr = or_unpack_int (ptr, &tmp);
  aggregate->function = (FUNC_CODE) tmp;

  /* option */
  ptr = or_unpack_int (ptr, &tmp);
  aggregate->option = (QUERY_OPTIONS) tmp;

  /* opr_dbtype */
  ptr = or_unpack_int (ptr, &tmp);
  aggregate->opr_dbtype = (DB_TYPE) tmp;

  ptr = stx_build_regu_variable_list (thread_p, ptr, &aggregate->operands);
  if (ptr == NULL)
    {
      return NULL;
    }

  /* list_id */
  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      aggregate->list_id = NULL;
    }
  else
    {
      aggregate->list_id = stx_restore_list_id (thread_p, &xasl_unpack_info_p->packed_xasl[offset]);
      if (aggregate->list_id == NULL)
	{
	  goto error;
	}
    }

  /* btid */
  ptr = or_unpack_btid (ptr, &aggregate->btid);

  /* sort_list */
  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      aggregate->sort_list = NULL;
    }
  else
    {
      aggregate->sort_list = stx_restore_sort_list (thread_p, &xasl_unpack_info_p->packed_xasl[offset]);
      if (aggregate->sort_list == NULL)
	{
	  goto error;
	}
    }

  /* info */
  if (aggregate->function == PT_PERCENTILE_CONT || aggregate->function == PT_PERCENTILE_DISC)
    {
      ptr = or_unpack_int (ptr, &offset);
      if (offset > 0)
	{
	  aggregate->info.percentile.percentile_reguvar =
	    stx_restore_regu_variable (thread_p, &xasl_unpack_info_p->packed_xasl[offset]);
	  if (aggregate->info.percentile.percentile_reguvar == NULL)
	    {
	      goto error;
	    }
	}
      else
	{
	  goto error;
	}
    }
  else if (aggregate->function == PT_CUME_DIST || aggregate->function == PT_PERCENT_RANK)
    {
      /* init info.dist_percent */
      aggregate->info.dist_percent.const_array = NULL;
      aggregate->info.dist_percent.list_len = 0;
      aggregate->info.dist_percent.nlargers = 0;
    }
  else if (aggregate->function == PT_GROUP_CONCAT)
    {
      aggregate->info.group_concat.buf = NULL;
      aggregate->info.group_concat.capacity = 0;
    }
  else
    {
      /* Other functions need specific variables if any in the future */
      ;
    }

  /* is_min_max_optimized */
  ptr = or_unpack_int (ptr, &flagint);
  aggregate->flag.agg_optimized = (flagint & (1 << 0)) != 0;
  aggregate->flag.min_max_optimized = (flagint & (1 << 1)) != 0;
  aggregate->flag.part_key_descending = (flagint & (1 << 2)) != 0;
  aggregate->flag.dummy = (flagint & (1 << 3)) != 0;
  /* is_ended */
  ptr = or_unpack_int (ptr, &offset);
  aggregate->is_ended = false;

  /* CBRD-27583: the accumulator's plan, which the compiler decided */
  ptr = stx_unpack_accumulator_domain (ptr, &aggregate->accumulator_domain);
  /* the accumulator starts in its domain's type (qdata_initialize_aggregate_list keeps the value's) */
  if (aggregate->accumulator.value != NULL && aggregate->accumulator_domain.value_dom != NULL
      && DB_VALUE_TYPE (aggregate->accumulator.value) == DB_TYPE_NULL)
    {
      (void) db_value_domain_init (aggregate->accumulator.value,
				   TP_DOMAIN_TYPE (aggregate->accumulator_domain.value_dom), DB_DEFAULT_PRECISION,
				   DB_DEFAULT_SCALE);
    }
  if (aggregate->accumulator.value2 != NULL && aggregate->accumulator_domain.value2_dom != NULL
      && DB_VALUE_TYPE (aggregate->accumulator.value2) == DB_TYPE_NULL)
    {
      (void) db_value_domain_init (aggregate->accumulator.value2,
				   TP_DOMAIN_TYPE (aggregate->accumulator_domain.value2_dom), DB_DEFAULT_PRECISION,
				   DB_DEFAULT_SCALE);
    }
  /* CBRD-27583: the comparison a MIN / MAX merges a partitioned class's extremes by */
  aggregate->merge_compare = NULL;
  if ((aggregate->function == PT_MIN || aggregate->function == PT_MAX)
      && aggregate->accumulator_domain.value_dom != NULL
      && !domain_is_variable (aggregate->accumulator_domain.value_dom))
    {
      const TP_DOMAIN *const domain[2] = { aggregate->accumulator_domain.value_dom,
	aggregate->accumulator_domain.value_dom
      };
      DOMAIN_COMPARE *compare = stx_alloc_compares (thread_p, 1);
      bool by_type;
      if (compare == NULL)
	{
	  goto error;
	}
      if (domain_decide_comparison (domain, compare, &by_type) == NO_ERROR && by_type)
	{
	  aggregate->merge_compare = compare;
	}
    }

  return ptr;

error:
  stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
  return NULL;
}


static char *
stx_build_sp_type (THREAD_ENTRY * thread_p, char *ptr, SP_TYPE * sp)
{
  int tmp, offset;
  XASL_UNPACK_INFO *xasl_unpack_info = get_xasl_unpack_info_ptr (thread_p);

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      sp->value = NULL;
    }
  else
    {
      sp->value = stx_restore_db_value (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (sp->value == NULL)
	{
	  stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
	  return NULL;
	}
      assert (sp->value->need_clear == false);
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      sp->args = NULL;
    }
  else
    {
      sp->args = stx_restore_regu_variable_list (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (sp->args == NULL)
	{
	  stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
	  return NULL;
	}
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      sp->sig = NULL;
    }
  else
    {
      sp->sig = stx_restore_pl_sig (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (sp->sig == NULL)
	{
	  stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
	  return NULL;
	}
    }

  ptr = or_unpack_int (ptr, &sp->num_default_args);

  return ptr;
}

static char *
stx_build_function_type (THREAD_ENTRY * thread_p, char *ptr, FUNCTION_TYPE * function)
{
  int tmp, offset;
  XASL_UNPACK_INFO *xasl_unpack_info = get_xasl_unpack_info_ptr (thread_p);

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      function->value = NULL;
    }
  else
    {
      function->value = stx_restore_db_value (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (function->value == NULL)
	{
	  stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
	  return NULL;
	}
      assert (function->value->need_clear == false);
    }

  ptr = or_unpack_int (ptr, &tmp);
  function->ftype = (FUNC_CODE) tmp;

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      function->operand = NULL;
    }
  else
    {
      function->operand = stx_restore_regu_variable_list (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (function->operand == NULL)
	{
	  stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
	  return NULL;
	}
    }

  function->tmp_obj = NULL;

  return ptr;
}

static char *
stx_build_analytic_type (THREAD_ENTRY * thread_p, char *ptr, ANALYTIC_TYPE * analytic)
{
  int offset;
  int tmp_i;
  XASL_UNPACK_INFO *xasl_unpack_info = get_xasl_unpack_info_ptr (thread_p);

  assert (ptr != NULL && analytic != NULL);

  /* domain */
  ptr = stx_unpack_domain (thread_p, ptr, &analytic->domain);

  /* value */
  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      analytic->value = NULL;
    }
  else
    {
      analytic->value = stx_restore_db_value (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (analytic->value == NULL)
	{
	  goto error;
	}
      assert (analytic->value->need_clear == false);
    }

  /* value2 */
  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      analytic->value2 = NULL;
    }
  else
    {
      analytic->value2 = stx_restore_db_value (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (analytic->value2 == NULL)
	{
	  goto error;
	}
      assert (analytic->value2->need_clear == false);
    }

  /* out_value */
  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      analytic->out_value = NULL;
    }
  else
    {
      analytic->out_value = stx_restore_db_value (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (analytic->out_value == NULL)
	{
	  goto error;
	}
      assert (analytic->out_value->need_clear == false);
    }

  /* offset_idx */
  ptr = or_unpack_int (ptr, &analytic->offset_idx);

  /* default_idx */
  ptr = or_unpack_int (ptr, &analytic->default_idx);

  /* next */
  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      analytic->next = NULL;
    }
  else
    {
      analytic->next = stx_restore_analytic_type (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (analytic->next == NULL)
	{
	  goto error;
	}
    }

  /* function */
  ptr = or_unpack_int (ptr, &tmp_i);
  analytic->function = (FUNC_CODE) tmp_i;

  /* option */
  ptr = or_unpack_int (ptr, &tmp_i);
  analytic->option = (QUERY_OPTIONS) tmp_i;

  /* opr_dbtype */
  ptr = or_unpack_int (ptr, &tmp_i);
  analytic->opr_dbtype = (DB_TYPE) tmp_i;

  /* operand */
  ptr = stx_build_regu_variable (thread_p, ptr, &analytic->operand);
  if (ptr == NULL)
    {
      return NULL;
    }

  /* list_id */
  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      analytic->list_id = NULL;
    }
  else
    {
      analytic->list_id = stx_restore_list_id (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (analytic->list_id == NULL)
	{
	  goto error;
	}
    }

  /* sort_prefix_size */
  ptr = or_unpack_int (ptr, &analytic->sort_prefix_size);

  /* sort_list_size */
  ptr = or_unpack_int (ptr, &analytic->sort_list_size);

  /* flag */
  ptr = or_unpack_int (ptr, &analytic->flag);

  /* from_last */
  ptr = or_unpack_int (ptr, &tmp_i);
  analytic->from_last = (bool) tmp_i;

  /* ignore_nulls */
  ptr = or_unpack_int (ptr, &tmp_i);
  analytic->ignore_nulls = (bool) tmp_i;

  /* is_const_operand */
  ptr = or_unpack_int (ptr, &tmp_i);
  analytic->is_const_operand = (bool) tmp_i;

  if (analytic->function == PT_PERCENTILE_CONT || analytic->function == PT_PERCENTILE_DISC)
    {
      ptr = or_unpack_int (ptr, &offset);

      if (offset > 0)
	{
	  analytic->info.percentile.percentile_reguvar =
	    stx_restore_regu_variable (thread_p, &xasl_unpack_info->packed_xasl[offset]);
	  if (analytic->info.percentile.percentile_reguvar == NULL)
	    {
	      goto error;
	    }
	}
      else
	{
	  goto error;
	}
    }
  else
    {
      /* Other functions need specific variables if any in the future */
      ;
    }

  /* CBRD-27583: the accumulator's plan, which the compiler decided */
  ptr = stx_unpack_accumulator_domain (ptr, &analytic->accumulator_domain);

  return ptr;

error:
  stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
  return NULL;
}

static char *
stx_build_analytic_eval_type (THREAD_ENTRY * thread_p, char *ptr, ANALYTIC_EVAL_TYPE * analytic_eval)
{
  int offset, tmp_i;
  XASL_UNPACK_INFO *xasl_unpack_info = get_xasl_unpack_info_ptr (thread_p);

  ptr = or_unpack_int (ptr, &offset);

  assert (offset != 0);		/* head should exist */

  analytic_eval->head = stx_restore_analytic_type (thread_p, &xasl_unpack_info->packed_xasl[offset]);
  if (analytic_eval->head == NULL)
    {
      goto error;
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      analytic_eval->sort_list = NULL;
    }
  else
    {
      analytic_eval->sort_list = stx_restore_sort_list (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (analytic_eval->sort_list == NULL)
	{
	  goto error;
	}
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      analytic_eval->next = NULL;
    }
  else
    {
      analytic_eval->next = stx_restore_analytic_eval_type (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (analytic_eval->next == NULL)
	{
	  goto error;
	}
    }

  ptr = or_unpack_int (ptr, &tmp_i);
  analytic_eval->sort_list_size = tmp_i;

  analytic_eval->covered_size = 0;	/* not serialized; only used at XASL build time */

  return ptr;

error:
  stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
  return NULL;
}

static char *
stx_build_srlist_id (THREAD_ENTRY * thread_p, char *ptr, QFILE_SORTED_LIST_ID * sort_list_id)
{
  int offset;
  XASL_UNPACK_INFO *xasl_unpack_info = get_xasl_unpack_info_ptr (thread_p);

  ptr = or_unpack_int (ptr, &sort_list_id->sorted);

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      sort_list_id->list_id = NULL;
    }
  else
    {
      sort_list_id->list_id = stx_restore_list_id (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (sort_list_id->list_id == NULL)
	{
	  stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
	  return NULL;
	}
    }

  return ptr;
}

static char *
stx_build_sort_list (THREAD_ENTRY * thread_p, char *ptr, SORT_LIST * sort_list)
{
  int tmp, offset;
  XASL_UNPACK_INFO *xasl_unpack_info = get_xasl_unpack_info_ptr (thread_p);

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      sort_list->next = NULL;
    }
  else
    {
      sort_list->next = stx_restore_sort_list (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (sort_list->next == NULL)
	{
	  stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
	  return NULL;
	}
    }

  ptr = stx_build_pos_descr (ptr, &sort_list->pos_descr);
  if (ptr == NULL)
    {
      return NULL;
    }

  ptr = or_unpack_int (ptr, &tmp);
  sort_list->s_order = (SORT_ORDER) tmp;

  ptr = or_unpack_int (ptr, &tmp);
  sort_list->s_nulls = (SORT_NULLS) tmp;

  return ptr;
}

static char *
stx_build_connectby_proc (THREAD_ENTRY * thread_p, char *ptr, CONNECTBY_PROC_NODE * stx_connectby_proc)
{
  int offset;
  int tmp;

  XASL_UNPACK_INFO *xasl_unpack_info = get_xasl_unpack_info_ptr (thread_p);

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      stx_connectby_proc->start_with_pred = NULL;
    }
  else
    {
      stx_connectby_proc->start_with_pred = stx_restore_pred_expr (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (stx_connectby_proc->start_with_pred == NULL)
	{
	  goto error;
	}
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      stx_connectby_proc->after_connect_by_pred = NULL;
    }
  else
    {
      stx_connectby_proc->after_connect_by_pred =
	stx_restore_pred_expr (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (stx_connectby_proc->after_connect_by_pred == NULL)
	{
	  goto error;
	}
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      stx_connectby_proc->input_list_id = NULL;
    }
  else
    {
      stx_connectby_proc->input_list_id = stx_restore_list_id (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (stx_connectby_proc->input_list_id == NULL)
	{
	  goto error;
	}
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      stx_connectby_proc->start_with_list_id = NULL;
    }
  else
    {
      stx_connectby_proc->start_with_list_id = stx_restore_list_id (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (stx_connectby_proc->start_with_list_id == NULL)
	{
	  goto error;
	}
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      stx_connectby_proc->regu_list_pred = NULL;
    }
  else
    {
      stx_connectby_proc->regu_list_pred =
	stx_restore_regu_variable_list (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (stx_connectby_proc->regu_list_pred == NULL)
	{
	  goto error;
	}
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      stx_connectby_proc->regu_list_rest = NULL;
    }
  else
    {
      stx_connectby_proc->regu_list_rest =
	stx_restore_regu_variable_list (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (stx_connectby_proc->regu_list_rest == NULL)
	{
	  goto error;
	}
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      stx_connectby_proc->prior_val_list = NULL;
    }
  else
    {
      stx_connectby_proc->prior_val_list = stx_restore_val_list (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (stx_connectby_proc->prior_val_list == NULL)
	{
	  goto error;
	}
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      stx_connectby_proc->prior_outptr_list = NULL;
    }
  else
    {
      stx_connectby_proc->prior_outptr_list =
	stx_restore_outptr_list (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (stx_connectby_proc->prior_outptr_list == NULL)
	{
	  goto error;
	}
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      stx_connectby_proc->prior_regu_list_pred = NULL;
    }
  else
    {
      stx_connectby_proc->prior_regu_list_pred =
	stx_restore_regu_variable_list (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (stx_connectby_proc->prior_regu_list_pred == NULL)
	{
	  goto error;
	}
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      stx_connectby_proc->prior_regu_list_rest = NULL;
    }
  else
    {
      stx_connectby_proc->prior_regu_list_rest =
	stx_restore_regu_variable_list (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (stx_connectby_proc->prior_regu_list_rest == NULL)
	{
	  goto error;
	}
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      stx_connectby_proc->after_cb_regu_list_pred = NULL;
    }
  else
    {
      stx_connectby_proc->after_cb_regu_list_pred =
	stx_restore_regu_variable_list (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (stx_connectby_proc->after_cb_regu_list_pred == NULL)
	{
	  goto error;
	}
    }

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      stx_connectby_proc->after_cb_regu_list_rest = NULL;
    }
  else
    {
      stx_connectby_proc->after_cb_regu_list_rest =
	stx_restore_regu_variable_list (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (stx_connectby_proc->after_cb_regu_list_rest == NULL)
	{
	  goto error;
	}
    }

  ptr = or_unpack_int (ptr, &tmp);
  stx_connectby_proc->single_table_opt = (bool) tmp;
  stx_connectby_proc->curr_tuple = NULL;

  return ptr;

error:
  stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
  return NULL;
}

/* stx_regu_value_list_alloc_and_init () -
 *   return:
 *   thread_p(in)
 */
static REGU_VALUE_LIST *
stx_regu_value_list_alloc_and_init (THREAD_ENTRY * thread_p)
{
  REGU_VALUE_LIST *regu_value_list = NULL;

  regu_value_list = (REGU_VALUE_LIST *) stx_alloc_struct (thread_p, sizeof (REGU_VALUE_LIST));

  if (regu_value_list == NULL)
    {
      stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
    }
  else
    {
      regu_value_list->count = 0;
      regu_value_list->current_value = NULL;
      regu_value_list->regu_list = NULL;
    }

  return regu_value_list;
}

/* stx_regu_value_item_alloc_and_init () -
 *   return:
 *   thread_p(in)
 */
static REGU_VALUE_ITEM *
stx_regu_value_item_alloc_and_init (THREAD_ENTRY * thread_p)
{
  REGU_VALUE_ITEM *regu_value_item = NULL;

  regu_value_item = (REGU_VALUE_ITEM *) stx_alloc_struct (thread_p, sizeof (REGU_VALUE_ITEM));

  if (regu_value_item == NULL)
    {
      stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
    }
  else
    {
      regu_value_item->next = NULL;
      regu_value_item->value = NULL;
    }

  return regu_value_item;
}

/* stx_build_regu_value_list () -
 *   return:
 *   thread_p(in)
 *   tmp(in)    :
 *   ptr(in)    : pointer to REGU_VALUE_LIST
 */
static char *
stx_build_regu_value_list (THREAD_ENTRY * thread_p, char *ptr, REGU_VALUE_LIST * regu_value_list, TP_DOMAIN * domain)
{
  int i, count, tmp;
  REGU_VALUE_ITEM *list_node;
  REGU_VARIABLE *regu;

  assert (ptr != NULL && regu_value_list != NULL);

  ptr = or_unpack_int (ptr, &count);
  if (count <= 0)
    {
      stx_set_xasl_errcode (thread_p, ER_QPROC_INVALID_XASLNODE);
      goto error;
    }

  for (i = 0; i < count; ++i)
    {
      list_node = stx_regu_value_item_alloc_and_init (thread_p);
      if (list_node == NULL)
	{
	  goto error;
	}

      regu = (REGU_VARIABLE *) stx_get_struct_visited_ptr (thread_p, ptr);
      if (regu == NULL)
	{
	  regu = (REGU_VARIABLE *) stx_alloc_struct (thread_p, sizeof (REGU_VARIABLE));
	  if (regu == NULL)
	    {
	      stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
	      goto error;
	    }

	  if (stx_mark_struct_visited (thread_p, ptr, regu) == ER_FAILED)
	    {
	      goto error;
	    }
	}

      /* Now, we got a REGU_VARIABLE successfully */
      stx_init_regu_variable (regu);
      list_node->value = regu;

      if (regu_value_list->current_value == NULL)
	{
	  regu_value_list->regu_list = list_node;
	}
      else
	{
	  regu_value_list->current_value->next = list_node;
	}

      regu_value_list->current_value = list_node;

      ptr = or_unpack_int (ptr, &tmp);
      regu->type = (REGU_DATATYPE) tmp;
      regu->domain = domain;

      if (regu->type != TYPE_DBVAL && regu->type != TYPE_INARITH && regu->type != TYPE_POS_VALUE)
	{
	  stx_set_xasl_errcode (thread_p, ER_QPROC_INVALID_XASLNODE);
	  goto error;
	}
      ptr = stx_unpack_regu_variable_value (thread_p, ptr, regu);
      if (ptr == NULL)
	{
	  goto error;
	}
      regu_value_list->count += 1;
    }
  regu_value_list->current_value = regu_value_list->regu_list;

  return ptr;

error:
  return NULL;
}

/* stx_build_regu_variable_list () -
 *   return:
 *   thread_p(in)
 *   ptr(out):
 *   regu_var_list(in): pointer to REGU_VARIABLE_LIST
 */
static char *
stx_build_regu_variable_list (THREAD_ENTRY * thread_p, char *ptr, REGU_VARIABLE_LIST * regu_var_list)
{
  int offset;
  XASL_UNPACK_INFO *xasl_unpack_info = get_xasl_unpack_info_ptr (thread_p);

  assert (ptr != NULL && regu_var_list != NULL);

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      *regu_var_list = NULL;
    }
  else
    {
      *regu_var_list = stx_restore_regu_variable_list (thread_p, &xasl_unpack_info->packed_xasl[offset]);
      if (*regu_var_list == NULL)
	{
	  return NULL;
	}
    }

  return ptr;
}

/*
 * init_regu_variable () -
 *   return:
 *   regu(in):    :
 */
static void
stx_init_regu_variable (REGU_VARIABLE * regu)
{
  assert (regu);

  regu->type = TYPE_POS_VALUE;
  regu->flags = 0;
  regu->value.val_pos = 0;
  regu->vfetch_to = NULL;
  regu->domain = NULL;
  regu->original_domain = NULL;
  regu->conv = NULL;
  regu->conv_mode = 0;
  regu->xasl = NULL;
}

#if defined(ENABLE_UNUSED_FUNCTION)
/*
 * stx_unpack_char () -
 *   return:
 *   tmp(in)    :
 *   ptr(in)    :
 */
static char *
stx_unpack_char (char *tmp, char *ptr)
{
  int i;

  tmp = or_unpack_int (tmp, &i);
  *ptr = i;

  return tmp;
}

/*
 * stx_unpack_long () -
 *   return:
 *   tmp(in)    :
 *   ptr(in)    :
 */
static char *
stx_unpack_long (char *tmp, long *ptr)
{
  int i;

  tmp = or_unpack_int (tmp, &i);
  *ptr = i;

  return tmp;
}
#endif

char *
stx_build (THREAD_ENTRY * thread_p, char *ptr, regu_variable_node & reguvar)
{
  return stx_build_regu_variable (thread_p, ptr, &reguvar);
}

/*
 * stx_alloc_hash_lookup_info () - allocate a node's part in the hash lookups for the first hash lookup term that
 *				    concerns the node, and give the node's for a later one
 *   return: the node's hash lookup info, or NULL with an error set
 *   thread_p(in): thread entry
 *   xasl(in/out): a hash lookup term's subquery or the node that evaluates the term
 */
static HASH_LOOKUP_INFO *
stx_alloc_hash_lookup_info (THREAD_ENTRY * thread_p, XASL_NODE * xasl)
{
  if (xasl->hash_lookup_info == NULL)
    {
      xasl->hash_lookup_info = (HASH_LOOKUP_INFO *) stx_alloc_struct (thread_p, sizeof (HASH_LOOKUP_INFO));
      if (xasl->hash_lookup_info == NULL)
	{
	  stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
	  return NULL;
	}

      /* no hash and no term, zero stats and empty lists */
      memset (xasl->hash_lookup_info, 0, sizeof (HASH_LOOKUP_INFO));
    }

  return xasl->hash_lookup_info;
}

/*
 * stx_register_hash_lookup () - register a hash lookup term: its subquery gets the term, and the node that
 *				  evaluates the term lists the subquery
 *   return: error code
 *   thread_p(in): thread entry
 *   xasl_unpack_info(in/out): the unpack, at the node being unpacked
 *   alsm_eval_term(in): the term, whose elemset is the subquery's list
 *
 * Note:
 *   The trace prints the subquery's hash under the node's scans when their filters hold the term, else with the node
 *   (qdump_print_stats_text ()): the scan's time, or the node's, holds the lookups.
 */
static int
stx_register_hash_lookup (THREAD_ENTRY * thread_p, XASL_UNPACK_INFO * xasl_unpack_info, ALSM_EVAL_TERM * alsm_eval_term)
{
  XASL_NODE *subquery;
  HASH_LOOKUP_INFO *subquery_info, *eval_info;
  XASL_NODE **tail;

  assert (alsm_eval_term->elemset != NULL && alsm_eval_term->elemset->type == TYPE_LIST_ID);

  subquery = alsm_eval_term->elemset->xasl;

  /* the subquery's: the term that reads its list */
  subquery_info = stx_alloc_hash_lookup_info (thread_p, subquery);
  if (subquery_info == NULL)
    {
      return ER_FAILED;
    }
  subquery_info->term = alsm_eval_term;

  if (xasl_unpack_info->hash_lookup_eval_xasl == NULL)
    {
      /* a filter or function index stream: no node, though neither takes a subquery today
       * (pt_check_filter_index_expr_pre (), pt_is_function_index_expr ()) */
      return NO_ERROR;
    }

  /* the node's: the subquery in the list its scans or the node itself evaluate the term in */
  eval_info = stx_alloc_hash_lookup_info (thread_p, xasl_unpack_info->hash_lookup_eval_xasl);
  if (eval_info == NULL)
    {
      return ER_FAILED;
    }

  tail = xasl_unpack_info->hash_lookup_eval_in_scan ? &eval_info->placement.scanned : &eval_info->placement.unscanned;
  while (*tail != NULL)
    {
      tail = &(*tail)->hash_lookup_info->placement.next;
    }
  *tail = subquery;

  return NO_ERROR;
}
