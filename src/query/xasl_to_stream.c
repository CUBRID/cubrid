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
 * xasl_to_stream.c - XASL tree storer
 */

#ident "$Id$"

#include "config.h"

#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>

#include "xasl_to_stream.h"

#include "domain_rules.h"
#include "error_manager.h"
#include "expr_compile.h"
#include "server_interface.h"
#include "class_object.h"
#include "object_primitive.h"
#include "work_space.h"
#include "memory_alloc.h"
#include "xasl.h"
#include "xasl_aggregate.hpp"
#include "xasl_analytic.hpp"
#include "xasl_predicate.hpp"
#include "xasl_stream.hpp"
#include "xasl_unpack_info.hpp"

#define    BYTE_SIZE        OR_INT_SIZE
#define    LONG_SIZE        OR_INT_SIZE
#define    PTR_SIZE         OR_INT_SIZE
#define    pack_char        or_pack_int
#define    pack_long        or_pack_int

/* structure of a visited pointer constant */
typedef struct xts_visited_ptr XTS_VISITED_PTR;
struct xts_visited_ptr
{
  const void *ptr;		/* a pointer constant */
  int offset;			/* offset where the node pointed by 'ptr' is stored */
};

/* linear byte stream to store the given XASL tree */
#if !defined(NDEBUG)
/* CBRD-29142: the byte that fills a debug stream buffer where nothing was written */
#define XTS_STREAM_POISON 0xDB
#endif /* !NDEBUG */

static char *xts_Stream_buffer = NULL;	/* pointer to the stream */
static int xts_Stream_size = 0;	/* # of bytes allocated */
static int xts_Free_offset_in_stream = 0;
static int xts_id_serial = 0;

/* blocks of visited pointer constants */
static XTS_VISITED_PTR *xts_Ptr_blocks[MAX_PTR_BLOCKS] = { 0 };

/* low-water-mark of visited pointers */
static int xts_Ptr_lwm[MAX_PTR_BLOCKS] = { 0 };
static int xts_Ptr_max[MAX_PTR_BLOCKS] = { 0 };

/* error code specific to this file */
static int xts_Xasl_errcode = NO_ERROR;
static bool xts_Has_sp_call = false;

/* CBRD-27583: a filter index predicate, a function index or a partition expression stream is being packed - it
 * carries no comparison decision (its unpack decides, stx_decide_stream_compare) */
static bool xts_Index_stream = false;

/* CBRD-27361: while a node's outptr list is packed, the node's single heap scan whose data filter the list's program
 * may read (qexec_set_expr_share_spec ()) */
static const ACCESS_SPEC_TYPE *xts_Outptr_share_spec = NULL;
/* CBRD-27361: likewise while a BUILDVALUE node's proc is packed, for its aggregate list's operand program */
static const ACCESS_SPEC_TYPE *xts_Agg_share_spec = NULL;

static int xts_save_aggregate_type (const AGGREGATE_TYPE * aggregate);
static int xts_save_function_type (const FUNCTION_TYPE * function);
static int xts_save_analytic_type (const ANALYTIC_TYPE * analytic);
static int xts_save_analytic_eval_type (const ANALYTIC_EVAL_TYPE * analytic);
static int xts_save_sp_type (const SP_TYPE * sp);
static int xts_save_srlist_id (const QFILE_SORTED_LIST_ID * sort_list_id);
static int xts_save_list_id (const QFILE_LIST_ID * list_id);
static int xts_save_arith_type (const ARITH_TYPE * arithmetic);
static int xts_save_scan_pred_image (const PRED_EXPR * pred);
static int xts_save_valptr_prog_image (const OUTPTR_LIST * outptr_list, const ACCESS_SPEC_TYPE * share_spec);
static int xts_save_agg_prog_image (const AGGREGATE_TYPE * agg_list, bool buildvalue,
				    const ACCESS_SPEC_TYPE * share_spec);
static int xts_save_indx_info (const INDX_INFO * indx_info);
static int xts_save_outptr_list (const OUTPTR_LIST * outptr_list);
static int xts_save_selupd_list (const SELUPD_LIST * selupd_list);
static int xts_save_pred_expr (const PRED_EXPR * ptr);
static int xts_save_regu_variable (const REGU_VARIABLE * ptr);
static int xts_save_regu_variable_list (const REGU_VARIABLE_LIST ptr);
static int xts_save_regu_varlist_list (const REGU_VARLIST_LIST ptr);
static int xts_save_sort_list (const SORT_LIST * ptr);
static int xts_save_string (const char *str);
static int xts_save_val_list (const VAL_LIST * ptr);
static int xts_save_db_value (const DB_VALUE * ptr);
static int xts_save_xasl_node (const XASL_NODE * ptr);
static int xts_save_filter_pred_node (const PRED_EXPR_WITH_CONTEXT * pred);
static int xts_save_func_pred (const FUNC_PRED * ptr);
static int xts_save_cache_attrinfo (const HEAP_CACHE_ATTRINFO * ptr);
#if 0
/* there are currently no pointers to these type of structures in xasl
 * so there is no need to have a separate restore function.
 */
static int xts_save_merge_list_info (const MERGELIST_PROC_NODE * ptr);
static int xts_save_ls_merge_info (const QFILE_LIST_MERGE_INFO * ptr);
static int xts_save_update_info (const UPDATE_PROC_NODE * ptr);
static int xts_save_delete_info (const DELETE_PROC_NODE * ptr);
static int xts_save_insert_info (const INSERT_PROC_NODE * ptr);
#endif

// *INDENT-OFF*
template <typename T>
static int xts_save (const T &t);

template <typename T>
static void xts_debug_check (const T &t, char *pack_start, const char *pack_end);
template <typename T>
static void xts_debug_clear (T &t);
// *INDENT-ON*

static int xts_save_db_value_array (DB_VALUE ** ptr, int size);
static int xts_save_int_array (int *ptr, int size);
static int xts_save_hfid_array (HFID * ptr, int size);
static int xts_save_oid_array (OID * ptr, int size);
static int xts_save_key_range_array (const KEY_RANGE * ptr, int size);
static int xts_save_upddel_class_info_array (const UPDDEL_CLASS_INFO * classes, int nelements);
static int xts_save_update_assignment_array (const UPDATE_ASSIGNMENT * assigns, int nelements);
static int xts_save_odku_info (const ODKU_INFO * odku_info);
static int xts_save_packable_object (const cubpacking::packable_object & po);

static char *xts_process (char *ptr, const json_table_column & json_table_col);
static char *xts_process (char *ptr, const json_table_node & json_table_node);
static char *xts_process (char *ptr, const json_table_spec_node & set_spec);
static char *xts_process_xasl_node (char *ptr, const XASL_NODE * xasl);
static char *xts_process_xasl_header (char *ptr, const XASL_NODE_HEADER header);
static char *xts_process_filter_pred_node (char *ptr, const PRED_EXPR_WITH_CONTEXT * pred);
static char *xts_process_func_pred (char *ptr, const FUNC_PRED * xasl);
static char *xts_process_cache_attrinfo (char *ptr);
static char *xts_process_union_proc (char *ptr, const UNION_PROC_NODE * union_proc);
static char *xts_process_fetch_proc (char *ptr, const FETCH_PROC_NODE * obj_set_fetch_proc);
static char *xts_process_buildlist_proc (char *ptr, const BUILDLIST_PROC_NODE * build_list_proc);
static char *xts_process_buildvalue_proc (char *ptr, const BUILDVALUE_PROC_NODE * build_value_proc);
static char *xts_process_mergelist_proc (char *ptr, const MERGELIST_PROC_NODE * merge_list_info);
static char *xts_process_hashbuild_proc (char *ptr, const HASHBUILD_PROC_NODE * node_p);
static char *xts_process_ls_merge_info (char *ptr, const QFILE_LIST_MERGE_INFO * qfile_list_merge_info);
static char *xts_save_upddel_class_info (char *ptr, const UPDDEL_CLASS_INFO * upd_cls);
static char *xts_save_update_assignment (char *ptr, const UPDATE_ASSIGNMENT * assign);
static char *xts_process_update_proc (char *ptr, const UPDATE_PROC_NODE * update_info);
static char *xts_process_remote_dml_sink (char *ptr, const REMOTE_DML_SINK * sink);
static char *xts_process_delete_proc (char *ptr, const DELETE_PROC_NODE * delete_proc);
static char *xts_process_insert_proc (char *ptr, const INSERT_PROC_NODE * insert_proc);
static char *xts_process_merge_proc (char *ptr, const MERGE_PROC_NODE * merge_info);
static char *xts_process_cte_proc (char *ptr, const CTE_PROC_NODE * cte_proc);

static char *xts_process_outptr_list (char *ptr, const OUTPTR_LIST * outptr_list);
static char *xts_process_selupd_list (char *ptr, const SELUPD_LIST * selupd_list);
static char *xts_process_pred_expr (char *ptr, const PRED_EXPR * pred_expr);
static char *xts_process_pred (char *ptr, const PRED * pred);
static char *xts_process_eval_term (char *ptr, const EVAL_TERM * eval_term);
static char *xts_process_comp_eval_term (char *ptr, const COMP_EVAL_TERM * comp_eval_term);
static char *xts_process_alsm_eval_term (char *ptr, const ALSM_EVAL_TERM * alsm_eval_term);
static char *xts_process_like_eval_term (char *ptr, const LIKE_EVAL_TERM * like_eval_term);
static char *xts_process_rlike_eval_term (char *ptr, const RLIKE_EVAL_TERM * rlike_eval_term);
static char *xts_process_access_spec_type (char *ptr, const ACCESS_SPEC_TYPE * access_spec);
static char *xts_process_indx_info (char *ptr, const INDX_INFO * indx_info);
static char *xts_pack_decided_compare (char *ptr, const DOMAIN_COMPARE * compare);
static char *xts_pack_compare (char *ptr, const TP_DOMAIN * lhs, const TP_DOMAIN * rhs);
static bool xts_term_compares_values (const COMP_EVAL_TERM * term);
static int xts_decide_element_compare (const ALSM_EVAL_TERM * term, DOMAIN_COMPARE * decided,
				       DOMAIN_COMPARE_KEY * item);
static TP_DOMAIN *xts_join_key_domain (const XASL_NODE * xasl, int pos, const XASL_NODE * other_xasl, int other_pos);
static char *xts_pack_hash_probe_keys (char *ptr, const HASH_PROBE_SPEC_TYPE * spec);
static char *xts_pack_coercion_plan (char *ptr, const DOMAIN_COERCION_PLAN * plan);
static char *xts_pack_accumulator_plan (char *ptr, const DOMAIN_ACCUMULATOR_PLAN * plan);
static void xts_plan_aggregate (const AGGREGATE_TYPE * aggregate, DOMAIN_ACCUMULATOR_PLAN * plan);
static void xts_plan_analytic (const ANALYTIC_TYPE * analytic, DOMAIN_ACCUMULATOR_PLAN * plan);
static int xts_arith_decided (const ARITH_TYPE * arith);
static char *xts_pack_analytic_offsets (char *ptr, const BUILDLIST_PROC_NODE * node);
static char *xts_pack_orderbynum_bounds (char *ptr, const PRED_EXPR * pred);
static char *xts_pack_key_compares (char *ptr, const INDX_INFO * indx_info);
static char *xts_pack_iss_bound (char *ptr, const KEY_RANGE * bound);
static char *xts_process_key_info (char *ptr, const KEY_INFO * key_info);
static char *xts_process_cls_spec_type (char *ptr, const CLS_SPEC_TYPE * cls_spec);
static char *xts_process_list_spec_type (char *ptr, const LIST_SPEC_TYPE * list_spec);
static char *xts_process_showstmt_spec_type (char *ptr, const SHOWSTMT_SPEC_TYPE * list_spec);
static char *xts_process_set_spec_type (char *ptr, const SET_SPEC_TYPE * set_spec);
static char *xts_process_json_table_column_behavior (char *ptr, const json_table_column_behavior * behavior);
static char *xts_process_method_spec_type (char *ptr, const METHOD_SPEC_TYPE * method_spec);
static char *xts_process_dblink_spec_type (char *ptr, const DBLINK_SPEC_TYPE * dblink_spec);
static char *xts_process_hash_probe_spec_type (char *ptr, const HASH_PROBE_SPEC_TYPE * hash_probe_spec);
static char *xts_process_rlist_spec_type (char *ptr, const LIST_SPEC_TYPE * list_spec);
static char *xts_process_list_id (char *ptr, const QFILE_LIST_ID * list_id);
static char *xts_process_val_list (char *ptr, const VAL_LIST * val_list);
static char *xts_process_regu_variable (char *ptr, const REGU_VARIABLE * regu_var);
static char *xts_pack_regu_variable_value (char *ptr, const REGU_VARIABLE * regu_var);
static char *xts_process_attr_descr (char *ptr, const ATTR_DESCR * attr_descr);
static char *xts_process_pos_descr (char *ptr, const QFILE_TUPLE_VALUE_POSITION * position_descr);
static char *xts_process_db_value (char *ptr, const DB_VALUE * value);
static char *xts_process_arith_type (char *ptr, const ARITH_TYPE * arith);
static char *xts_process_aggregate_type (char *ptr, const AGGREGATE_TYPE * aggregate);
static char *xts_process_analytic_type (char *ptr, const ANALYTIC_TYPE * analytic);
static char *xts_process_analytic_eval_type (char *ptr, const ANALYTIC_EVAL_TYPE * analytic);
static char *xts_process_function_type (char *ptr, const FUNCTION_TYPE * function);
static char *xts_process_sp_type (char *ptr, const SP_TYPE * sp);
static char *xts_process_srlist_id (char *ptr, const QFILE_SORTED_LIST_ID * sort_list_id);
static char *xts_process_sort_list (char *ptr, const SORT_LIST * sort_list);
static char *xts_process_connectby_proc (char *ptr, const CONNECTBY_PROC_NODE * connectby_proc);
static char *xts_process_regu_value_list (char *ptr, const REGU_VALUE_LIST * regu_value_list);
static char *xts_process_sq_cache (char *ptr, const SQ_CACHE * sq_cache);
static char *xts_process_memoize_key (char *ptr, const SQ_KEY * key);

static int xts_sizeof (const json_table_column & ptr);
static int xts_sizeof (const json_table_node & ptr);
static int xts_sizeof (const json_table_spec_node & ptr);
static int xts_sizeof_xasl_node (const XASL_NODE * ptr);
static int xts_sizeof_filter_pred_node (const PRED_EXPR_WITH_CONTEXT * ptr);
static int xts_sizeof_func_pred (const FUNC_PRED * ptr);
static int xts_sizeof_cache_attrinfo (const HEAP_CACHE_ATTRINFO * ptr);
static int xts_sizeof_union_proc (const UNION_PROC_NODE * ptr);
static int xts_sizeof_fetch_proc (const FETCH_PROC_NODE * ptr);
static int xts_sizeof_buildlist_proc (const BUILDLIST_PROC_NODE * ptr);
static int xts_sizeof_buildvalue_proc (const BUILDVALUE_PROC_NODE * ptr);
static int xts_sizeof_mergelist_proc (const MERGELIST_PROC_NODE * ptr);
static int xts_sizeof_hashbuild_proc (const HASHBUILD_PROC_NODE * ptr);
static int xts_sizeof_ls_merge_info (const QFILE_LIST_MERGE_INFO * ptr);
static int xts_sizeof_upddel_class_info (const UPDDEL_CLASS_INFO * upd_cls);
static int xts_sizeof_update_assignment (const UPDATE_ASSIGNMENT * assign);
static int xts_sizeof_odku_info (const ODKU_INFO * odku_info);
static int xts_sizeof_update_proc (const UPDATE_PROC_NODE * ptr);
static int xts_sizeof_remote_dml_sink (void);
static int xts_sizeof_delete_proc (const DELETE_PROC_NODE * ptr);
static int xts_sizeof_insert_proc (const INSERT_PROC_NODE * ptr);
static int xts_sizeof_merge_proc (const MERGE_PROC_NODE * ptr);
static int xts_sizeof_outptr_list (const OUTPTR_LIST * ptr);
static int xts_sizeof_selupd_list (const SELUPD_LIST * ptr);
static int xts_sizeof_pred_expr (const PRED_EXPR * ptr);
static int xts_sizeof_pred (const PRED * ptr);
static int xts_sizeof_eval_term (const EVAL_TERM * ptr);
static int xts_sizeof_comp_eval_term (const COMP_EVAL_TERM * ptr);
static int xts_sizeof_alsm_eval_term (const ALSM_EVAL_TERM * ptr);
static int xts_sizeof_like_eval_term (const LIKE_EVAL_TERM * ptr);
static int xts_sizeof_rlike_eval_term (const RLIKE_EVAL_TERM * ptr);
static int xts_sizeof_access_spec_type (const ACCESS_SPEC_TYPE * ptr);
static int xts_sizeof_indx_info (const INDX_INFO * ptr);
static int xts_sizeof_decided_compare (const DOMAIN_COMPARE * compare);
static int xts_sizeof_compare (const TP_DOMAIN * lhs, const TP_DOMAIN * rhs);
static int xts_sizeof_hash_probe_keys (const HASH_PROBE_SPEC_TYPE * spec);
static int xts_sizeof_coercion_plan (const DOMAIN_COERCION_PLAN * plan);
static int xts_sizeof_accumulator_plan (const DOMAIN_ACCUMULATOR_PLAN * plan);
static int xts_sizeof_analytic_offsets (const BUILDLIST_PROC_NODE * node);
static int xts_sizeof_orderbynum_bounds (const PRED_EXPR * pred);
static int xts_sizeof_key_compares (const INDX_INFO * indx_info);
static int xts_sizeof_key_info (const KEY_INFO * ptr);
static int xts_sizeof_cls_spec_type (const CLS_SPEC_TYPE * ptr);
static int xts_sizeof_list_spec_type (const LIST_SPEC_TYPE * ptr);
static int xts_sizeof_showstmt_spec_type (const SHOWSTMT_SPEC_TYPE * ptr);
static int xts_sizeof_set_spec_type (const SET_SPEC_TYPE * ptr);
static int xts_sizeof_method_spec_type (const METHOD_SPEC_TYPE * ptr);
static int xts_sizeof_dblink_spec_type (const DBLINK_SPEC_TYPE * ptr);
static int xts_sizeof_hash_probe_spec_type (const HASH_PROBE_SPEC_TYPE * ptr);
static int xts_sizeof_json_table_column_behavior (const json_table_column_behavior * behavior);
static int xts_sizeof_list_id (const QFILE_LIST_ID * ptr);
static int xts_sizeof_val_list (const VAL_LIST * ptr);
static int xts_sizeof_regu_variable (const REGU_VARIABLE * ptr);
static int xts_get_regu_variable_value_size (const REGU_VARIABLE * ptr);
static int xts_sizeof_attr_descr (const ATTR_DESCR * ptr);
static int xts_sizeof_pos_descr (const QFILE_TUPLE_VALUE_POSITION * ptr);
static int xts_sizeof_db_value (const DB_VALUE * ptr);
static int xts_sizeof_arith_type (const ARITH_TYPE * ptr);
static int xts_sizeof_aggregate_type (const AGGREGATE_TYPE * ptr);
static int xts_sizeof_function_type (const FUNCTION_TYPE * ptr);
static int xts_sizeof_analytic_type (const ANALYTIC_TYPE * ptr);
static int xts_sizeof_analytic_eval_type (const ANALYTIC_EVAL_TYPE * ptr);
static int xts_sizeof_srlist_id (const QFILE_SORTED_LIST_ID * ptr);
static int xts_sizeof_sort_list (const SORT_LIST * ptr);
static int xts_sizeof_connectby_proc (const CONNECTBY_PROC_NODE * ptr);
static int xts_sizeof_regu_value_list (const REGU_VALUE_LIST * regu_value_list);
static int xts_sizeof_cte_proc (const CTE_PROC_NODE * ptr);
static int xts_sizeof_sp_type (const SP_TYPE * sp);

static int xts_mark_ptr_visited (const void *ptr, int offset);
static int xts_get_offset_visited_ptr (const void *ptr);
static void xts_free_visited_ptrs (void);
static int xts_reserve_location_in_stream (int size);
static int xts_sizeof_regu_variable_list (const REGU_VARIABLE_LIST regu_var_list);
static char *xts_process_regu_variable_list (char *ptr, const REGU_VARIABLE_LIST regu_var_list);

/*
 * xts_map_xasl_to_stream () -
 *   return: if successful, return 0, otherwise non-zero error code
 *   xasl_tree(in)      : pointer to root of XASL tree
 *   stream (out)       : xasl stream & size
 *
 * Note: map the XASL tree into linear byte stream of disk
 * representation. On successful return, `*xasl_stream'
 * will have the address of memory containing the linearly
 * mapped xasl stream, `*buffer_size' will have the
 * # of bytes allocated for the stream
 *
 * Note: the caller should be responsible for free the memory of
 * xasl_stream. the free function should be free_and_init().
 */
int
xts_map_xasl_to_stream (const XASL_NODE * xasl_tree, XASL_STREAM * stream)
{
  int offset;
  int header_size, body_size;
  char *p;
  int i;

  if (!xasl_tree || !stream)
    {
      return ER_QPROC_INVALID_XASLNODE;
    }

  xts_Xasl_errcode = NO_ERROR;

  /* reserve space for new XASL format */
  header_size = sizeof (int)	/* xasl->dbval_cnt */
    + sizeof (OID)		/* xasl->creator_oid */
    + sizeof (int)		/* xasl->n_oid_list */
    + sizeof (OID) * xasl_tree->n_oid_list	/* xasl->class_oid_list */
    + sizeof (int) * xasl_tree->n_oid_list	/* xasl->class_locks */
    + sizeof (int) * xasl_tree->n_oid_list	/* xasl->tcard_list */
    + sizeof (int)		/* xasl->stmt_flags */
    + sizeof (int)		/* xasl->n_write_oid_list */
    + sizeof (OID) * xasl_tree->n_write_oid_list	/* xasl->write_class_oid_list */
    + sizeof (int)		/* xasl->n_read_oid_list */
    + sizeof (OID) * xasl_tree->n_read_oid_list;	/* xasl->read_class_oid_list */

  offset = sizeof (int)		/* [size of header data] */
    + header_size		/* [header data] */
    + sizeof (int);		/* [size of body data] */

  offset = xasl_stream_make_align (offset);

  xts_reserve_location_in_stream (offset);

  xts_id_serial = 0;
  xts_Has_sp_call = false;

  /* save XASL tree into body data of the stream buffer */
  if (xts_save_xasl_node (xasl_tree) == ER_FAILED)
    {
      if (xts_Stream_buffer)
	{
	  free_and_init (xts_Stream_buffer);
	}
      goto end;
    }

  /* make header size and data of new XASL format */
  p = or_pack_int (xts_Stream_buffer, header_size);
  p = or_pack_int (p, xasl_tree->dbval_cnt);
  p = or_pack_oid (p, (OID *) (&xasl_tree->creator_oid));
  p = or_pack_int (p, xasl_tree->n_oid_list);
  for (i = 0; i < xasl_tree->n_oid_list; i++)
    {
      p = or_pack_oid (p, &xasl_tree->class_oid_list[i]);
    }
  for (i = 0; i < xasl_tree->n_oid_list; i++)
    {
      p = or_pack_int (p, xasl_tree->class_locks[i]);
    }
  for (i = 0; i < xasl_tree->n_oid_list; i++)
    {
      p = or_pack_int (p, xasl_tree->tcard_list[i]);
    }
  p = or_pack_int (p, xasl_tree->stmt_flags | (xts_Has_sp_call ? XASL_STMT_HAS_SP_CALL : 0));
  p = or_pack_int (p, xasl_tree->n_write_oid_list);
  for (i = 0; i < xasl_tree->n_write_oid_list; i++)
    {
      p = or_pack_oid (p, &xasl_tree->write_class_oid_list[i]);
    }
  p = or_pack_int (p, xasl_tree->n_read_oid_list);
  for (i = 0; i < xasl_tree->n_read_oid_list; i++)
    {
      p = or_pack_oid (p, &xasl_tree->read_class_oid_list[i]);
    }

  /* set body size of new XASL format */
  body_size = xts_Free_offset_in_stream - offset;
  p = or_pack_int (p, body_size);

  /* set result */
  stream->buffer = xts_Stream_buffer;
  stream->buffer_size = xts_Free_offset_in_stream;

  if (stream->buffer_size <= 0)
    {
      assert (false);
      xts_Xasl_errcode = ER_QPROC_INVALID_XASLNODE;
    }

end:
  /* free all memories */
  xts_free_visited_ptrs ();

  xts_Stream_buffer = NULL;
  xts_Stream_size = 0;
  xts_Free_offset_in_stream = 0;

  return xts_Xasl_errcode;
}

/*
 * xts_map_filter_pred_to_stream () -
 *   return: if successful, return 0, otherwise non-zero error code
 *   pred(in)      : pointer to root of predicate tree
 *   pred_stream(out)   : pointer to predicate stream
 *   pred_stream_size(out): # of bytes in predicate stream
 */
int
xts_map_filter_pred_to_stream (const PRED_EXPR_WITH_CONTEXT * pred, char **pred_stream, int *pred_stream_size)
{
  int offset;
  int header_size, body_size;
  char *p = NULL;

  if (!pred || !pred_stream || !pred_stream_size)
    {
      return ER_QPROC_INVALID_XASLNODE;
    }

  xts_Xasl_errcode = NO_ERROR;
  xts_Index_stream = true;
  header_size = 0;		/* could be changed */

  offset = sizeof (int)		/* [size of header data] */
    + header_size		/* [header data] */
    + sizeof (int);		/* [size of body data] */
  offset = xasl_stream_make_align (offset);

  xts_reserve_location_in_stream (offset);

  if (xts_save_filter_pred_node (pred) == ER_FAILED)
    {
      if (xts_Stream_buffer)
	{
	  free_and_init (xts_Stream_buffer);
	}
      goto end;
    }

  /* make header size and data */
  p = or_pack_int (xts_Stream_buffer, header_size);

  /* set body size of new XASL format */
  body_size = xts_Free_offset_in_stream - offset;
  p = or_pack_int (p, body_size);

  /* set result */
  *pred_stream = xts_Stream_buffer;
  *pred_stream_size = xts_Free_offset_in_stream;

end:
  xts_Index_stream = false;
  /* free all memories */
  xts_free_visited_ptrs ();

  xts_Stream_buffer = NULL;
  xts_Stream_size = 0;
  xts_Free_offset_in_stream = 0;

  return xts_Xasl_errcode;
}

/*
 * xts_map_func_pred_to_stream () -
 *   return: if successful, return 0, otherwise non-zero error code
 *   xasl_tree(in)      : pointer to root of XASL tree
 *   xasl_stream(out)   : pointer to xasl stream
 *   xasl_stream_size(out): # of bytes in xasl_stream
 *
 *   Note: the caller should be responsible for free the memory of
 *   xasl_stream. the free function should be free_and_init().
 */
int
xts_map_func_pred_to_stream (const FUNC_PRED * xasl_tree, char **xasl_stream, int *xasl_stream_size)
{
  int offset;
  int header_size, body_size;
  char *p;
  int test;

  if (!xasl_tree || !xasl_stream || !xasl_stream_size)
    {
      return ER_QPROC_INVALID_XASLNODE;
    }

  xts_Xasl_errcode = NO_ERROR;
  xts_Index_stream = true;

  /* reserve space for new XASL format */
  header_size = 0;

  offset = sizeof (int)		/* [size of header data] */
    + header_size		/* [header data] */
    + sizeof (int);		/* [size of body data] */
  offset = xasl_stream_make_align (offset);

  xts_reserve_location_in_stream (offset);

  /* save XASL tree into body data of the stream buffer */
  if (xts_save_func_pred (xasl_tree) == ER_FAILED)
    {
      if (xts_Stream_buffer)
	{
	  free_and_init (xts_Stream_buffer);
	}
      goto end;
    }

  /* make header size and data of new XASL format */
  p = or_pack_int (xts_Stream_buffer, header_size);

  /* set body size of new XASL format */
  body_size = xts_Free_offset_in_stream - offset;
  p = or_pack_int (p, body_size);

  /* set result */
  *xasl_stream = xts_Stream_buffer;
  *xasl_stream_size = xts_Free_offset_in_stream;

end:
  xts_Index_stream = false;
  /* free all memories */
  xts_free_visited_ptrs ();

  xts_Stream_buffer = NULL;
  xts_Stream_size = 0;
  xts_Free_offset_in_stream = 0;
  or_unpack_int (*xasl_stream, &test);
  return xts_Xasl_errcode;
}

static int
xts_save_aggregate_type (const AGGREGATE_TYPE * aggregate)
{
  int offset;
  int size;
  OR_ALIGNED_BUF (sizeof (*aggregate) * 2) a_buf;
  char *buf = OR_ALIGNED_BUF_START (a_buf);
  char *buf_p = NULL;
  bool is_buf_alloced = false;

  if (aggregate == NULL)
    {
      return NO_ERROR;
    }

  offset = xts_get_offset_visited_ptr (aggregate);
  if (offset != ER_FAILED)
    {
      return offset;
    }

  size = xts_sizeof_aggregate_type (aggregate);
  if (size == ER_FAILED)
    {
      return ER_FAILED;
    }

  offset = xts_reserve_location_in_stream (size);
  if (offset == ER_FAILED || xts_mark_ptr_visited (aggregate, offset) == ER_FAILED)
    {
      return ER_FAILED;
    }

  if (size <= (int) OR_ALIGNED_BUF_SIZE (a_buf))
    {
      buf_p = buf;
    }
  else
    {
      buf_p = (char *) malloc (size);
      if (buf_p == NULL)
	{
	  xts_Xasl_errcode = ER_OUT_OF_VIRTUAL_MEMORY;
	  return ER_FAILED;
	}

      is_buf_alloced = true;
    }

  /* the whole size is copied to the stream, and packing can leave bytes of it unwritten: clear them */
  memset (buf_p, 0, size);

  buf = xts_process_aggregate_type (buf_p, aggregate);
  if (buf == NULL)
    {
      offset = ER_FAILED;
      goto end;
    }
  assert (buf <= buf_p + size);

  memcpy (&xts_Stream_buffer[offset], buf_p, size);

end:
  if (is_buf_alloced)
    {
      free_and_init (buf_p);
    }

  return offset;
}

static int
xts_save_sp_type (const SP_TYPE * sp)
{
  int offset;
  int size;
  OR_ALIGNED_BUF (sizeof (*sp) * 2) a_buf;
  char *buf = OR_ALIGNED_BUF_START (a_buf);
  char *buf_p = NULL;
  bool is_buf_alloced = false;

  if (sp == NULL)
    {
      return NO_ERROR;
    }

  offset = xts_get_offset_visited_ptr (sp);
  if (offset != ER_FAILED)
    {
      return offset;
    }

  size = xts_sizeof_sp_type (sp);
  if (size == ER_FAILED)
    {
      return ER_FAILED;
    }

  offset = xts_reserve_location_in_stream (size);
  if (offset == ER_FAILED || xts_mark_ptr_visited (sp, offset) == ER_FAILED)
    {
      return ER_FAILED;
    }

  if (size <= (int) OR_ALIGNED_BUF_SIZE (a_buf))
    {
      buf_p = buf;
    }
  else
    {
      buf_p = (char *) malloc (size);
      if (buf_p == NULL)
	{
	  xts_Xasl_errcode = ER_OUT_OF_VIRTUAL_MEMORY;
	  return ER_FAILED;
	}

      is_buf_alloced = true;
    }

  /* the whole size is copied to the stream, and packing can leave bytes of it unwritten: clear them */
  memset (buf_p, 0, size);

  buf = xts_process_sp_type (buf_p, sp);
  if (buf == NULL)
    {
      offset = ER_FAILED;
      goto end;
    }
  assert (buf <= buf_p + size);

  memcpy (&xts_Stream_buffer[offset], buf_p, size);

end:
  if (is_buf_alloced)
    {
      free_and_init (buf_p);
    }

  return offset;
}

static int
xts_save_function_type (const FUNCTION_TYPE * function)
{
  int offset;
  int size;
  OR_ALIGNED_BUF (sizeof (*function) * 2) a_buf;
  char *buf = OR_ALIGNED_BUF_START (a_buf);
  char *buf_p = NULL;
  bool is_buf_alloced = false;

  if (function == NULL)
    {
      return NO_ERROR;
    }

  offset = xts_get_offset_visited_ptr (function);
  if (offset != ER_FAILED)
    {
      return offset;
    }

  size = xts_sizeof_function_type (function);
  if (size == ER_FAILED)
    {
      return ER_FAILED;
    }

  offset = xts_reserve_location_in_stream (size);
  if (offset == ER_FAILED || xts_mark_ptr_visited (function, offset) == ER_FAILED)
    {
      return ER_FAILED;
    }

  if (size <= (int) OR_ALIGNED_BUF_SIZE (a_buf))
    {
      buf_p = buf;
    }
  else
    {
      buf_p = (char *) malloc (size);
      if (buf_p == NULL)
	{
	  xts_Xasl_errcode = ER_OUT_OF_VIRTUAL_MEMORY;
	  return ER_FAILED;
	}

      is_buf_alloced = true;
    }

  /* the whole size is copied to the stream, and packing can leave bytes of it unwritten: clear them */
  memset (buf_p, 0, size);

  buf = xts_process_function_type (buf_p, function);
  if (buf == NULL)
    {
      offset = ER_FAILED;
      goto end;
    }
  assert (buf <= buf_p + size);

  memcpy (&xts_Stream_buffer[offset], buf_p, size);

end:
  if (is_buf_alloced)
    {
      free_and_init (buf_p);
    }

  return offset;
}

static int
xts_save_analytic_type (const ANALYTIC_TYPE * analytic)
{
  int offset;
  int size;
  OR_ALIGNED_BUF (sizeof (*analytic) * 2) a_buf;
  char *buf = OR_ALIGNED_BUF_START (a_buf);
  char *buf_p = NULL;
  bool is_buf_alloced = false;

  if (analytic == NULL)
    {
      return NO_ERROR;
    }

  offset = xts_get_offset_visited_ptr (analytic);
  if (offset != ER_FAILED)
    {
      return offset;
    }

  size = xts_sizeof_analytic_type (analytic);
  if (size == ER_FAILED)
    {
      return ER_FAILED;
    }

  offset = xts_reserve_location_in_stream (size);
  if (offset == ER_FAILED || xts_mark_ptr_visited (analytic, offset) == ER_FAILED)
    {
      return ER_FAILED;
    }

  if (size <= (int) OR_ALIGNED_BUF_SIZE (a_buf))
    {
      buf_p = buf;
    }
  else
    {
      buf_p = (char *) malloc (size);
      if (buf_p == NULL)
	{
	  xts_Xasl_errcode = ER_OUT_OF_VIRTUAL_MEMORY;
	  return ER_FAILED;
	}

      is_buf_alloced = true;
    }

  /* the whole size is copied to the stream, and packing can leave bytes of it unwritten: clear them */
  memset (buf_p, 0, size);

  if (xts_process_analytic_type (buf_p, analytic) == NULL)
    {
      offset = ER_FAILED;
      goto end;
    }

  memcpy (&xts_Stream_buffer[offset], buf_p, size);

end:
  if (is_buf_alloced)
    {
      free_and_init (buf_p);
    }

  return offset;
}

static int
xts_save_analytic_eval_type (const ANALYTIC_EVAL_TYPE * analytic_eval)
{
  int offset;
  int size;
  OR_ALIGNED_BUF (sizeof (*analytic_eval) * 2) a_buf;
  char *buf = OR_ALIGNED_BUF_START (a_buf);
  char *buf_p = NULL;
  bool is_buf_alloced = false;

  if (analytic_eval == NULL)
    {
      return NO_ERROR;
    }

  offset = xts_get_offset_visited_ptr (analytic_eval);
  if (offset != ER_FAILED)
    {
      return offset;
    }

  size = xts_sizeof_analytic_eval_type (analytic_eval);
  if (size == ER_FAILED)
    {
      return ER_FAILED;
    }

  offset = xts_reserve_location_in_stream (size);
  if (offset == ER_FAILED || xts_mark_ptr_visited (analytic_eval, offset) == ER_FAILED)
    {
      return ER_FAILED;
    }

  if (size <= (int) OR_ALIGNED_BUF_SIZE (a_buf))
    {
      buf_p = buf;
    }
  else
    {
      buf_p = (char *) malloc (size);
      if (buf_p == NULL)
	{
	  xts_Xasl_errcode = ER_OUT_OF_VIRTUAL_MEMORY;
	  return ER_FAILED;
	}

      is_buf_alloced = true;
    }

  /* the whole size is copied to the stream, and packing can leave bytes of it unwritten: clear them */
  memset (buf_p, 0, size);

  if (xts_process_analytic_eval_type (buf_p, analytic_eval) == NULL)
    {
      offset = ER_FAILED;
      goto end;
    }

  memcpy (&xts_Stream_buffer[offset], buf_p, size);

end:
  if (is_buf_alloced)
    {
      free_and_init (buf_p);
    }

  return offset;
}

static int
xts_save_srlist_id (const QFILE_SORTED_LIST_ID * sort_list_id)
{
  int offset;
  int size;
  OR_ALIGNED_BUF (sizeof (*sort_list_id) * 2) a_buf;
  char *buf = OR_ALIGNED_BUF_START (a_buf);
  char *buf_p = NULL;
  bool is_buf_alloced = false;

  if (sort_list_id == NULL)
    {
      return NO_ERROR;
    }

  offset = xts_get_offset_visited_ptr (sort_list_id);
  if (offset != ER_FAILED)
    {
      return offset;
    }

  size = xts_sizeof_srlist_id (sort_list_id);
  if (size == ER_FAILED)
    {
      return ER_FAILED;
    }

  offset = xts_reserve_location_in_stream (size);
  if (offset == ER_FAILED || xts_mark_ptr_visited (sort_list_id, offset) == ER_FAILED)
    {
      return ER_FAILED;
    }

  if (size <= (int) OR_ALIGNED_BUF_SIZE (a_buf))
    {
      buf_p = buf;
    }
  else
    {
      buf_p = (char *) malloc (size);
      if (buf_p == NULL)
	{
	  xts_Xasl_errcode = ER_OUT_OF_VIRTUAL_MEMORY;
	  return ER_FAILED;
	}

      is_buf_alloced = true;
    }

  /* the whole size is copied to the stream, and packing can leave bytes of it unwritten: clear them */
  memset (buf_p, 0, size);

  buf = xts_process_srlist_id (buf_p, sort_list_id);
  if (buf == NULL)
    {
      offset = ER_FAILED;
      goto end;
    }
  assert (buf <= buf_p + size);

  memcpy (&xts_Stream_buffer[offset], buf_p, size);

end:
  if (is_buf_alloced)
    {
      free_and_init (buf_p);
    }

  return offset;
}

static int
xts_save_list_id (const QFILE_LIST_ID * list_id)
{
  int offset;
  int size;
  OR_ALIGNED_BUF (sizeof (*list_id) * 2) a_buf;
  char *buf = OR_ALIGNED_BUF_START (a_buf);
  char *buf_p = NULL;
  bool is_buf_alloced = false;

  if (list_id == NULL)
    {
      return NO_ERROR;
    }

  offset = xts_get_offset_visited_ptr (list_id);
  if (offset != ER_FAILED)
    {
      return offset;
    }

  size = xts_sizeof_list_id (list_id);
  if (size == ER_FAILED)
    {
      return ER_FAILED;
    }

  offset = xts_reserve_location_in_stream (size);
  if (offset == ER_FAILED || xts_mark_ptr_visited (list_id, offset) == ER_FAILED)
    {
      return ER_FAILED;
    }

  if (size <= (int) OR_ALIGNED_BUF_SIZE (a_buf))
    {
      buf_p = buf;
    }
  else
    {
      buf_p = (char *) malloc (size);
      if (buf_p == NULL)
	{
	  xts_Xasl_errcode = ER_OUT_OF_VIRTUAL_MEMORY;
	  return ER_FAILED;
	}

      is_buf_alloced = true;
    }

  /* the whole size is copied to the stream, and packing can leave bytes of it unwritten: clear them */
  memset (buf_p, 0, size);

  buf = xts_process_list_id (buf_p, list_id);
  if (buf == NULL)
    {
      offset = ER_FAILED;
      goto end;
    }
  assert (buf <= buf_p + size);

  memcpy (&xts_Stream_buffer[offset], buf_p, size);

end:
  if (is_buf_alloced)
    {
      free_and_init (buf_p);
    }

  return offset;
}

static int
xts_save_arith_type (const ARITH_TYPE * arithmetic)
{
  int offset;
  int size;
  OR_ALIGNED_BUF (sizeof (*arithmetic) * 2) a_buf;
  char *buf = OR_ALIGNED_BUF_START (a_buf);
  char *buf_p = NULL;
  bool is_buf_alloced = false;

  if (arithmetic == NULL)
    {
      return NO_ERROR;
    }

  offset = xts_get_offset_visited_ptr (arithmetic);
  if (offset != ER_FAILED)
    {
      return offset;
    }

  size = xts_sizeof_arith_type (arithmetic);
  if (size == ER_FAILED)
    {
      return ER_FAILED;
    }

  offset = xts_reserve_location_in_stream (size);
  if (offset == ER_FAILED || xts_mark_ptr_visited (arithmetic, offset) == ER_FAILED)
    {
      return ER_FAILED;
    }

  if (size <= (int) OR_ALIGNED_BUF_SIZE (a_buf))
    {
      buf_p = buf;
    }
  else
    {
      buf_p = (char *) malloc (size);
      if (buf_p == NULL)
	{
	  xts_Xasl_errcode = ER_OUT_OF_VIRTUAL_MEMORY;
	  return ER_FAILED;
	}

      is_buf_alloced = true;
    }

  /* the whole size is copied to the stream, and packing can leave bytes of it unwritten: clear them */
  memset (buf_p, 0, size);

  buf = xts_process_arith_type (buf_p, arithmetic);
  if (buf == NULL)
    {
      offset = ER_FAILED;
      goto end;
    }
  assert (buf <= buf_p + size);

  memcpy (&xts_Stream_buffer[offset], buf_p, size);

end:
  if (is_buf_alloced)
    {
      free_and_init (buf_p);
    }

  return offset;
}

static int
xts_save_indx_info (const INDX_INFO * indx_info)
{
  int offset;
  int size;
  OR_ALIGNED_BUF (sizeof (*indx_info) * 2) a_buf;
  char *buf = OR_ALIGNED_BUF_START (a_buf);
  char *buf_p = NULL;
  bool is_buf_alloced = false;

  if (indx_info == NULL)
    {
      return NO_ERROR;
    }

  offset = xts_get_offset_visited_ptr (indx_info);
  if (offset != ER_FAILED)
    {
      return offset;
    }

  size = xts_sizeof_indx_info (indx_info);
  if (size == ER_FAILED)
    {
      return ER_FAILED;
    }

  offset = xts_reserve_location_in_stream (size);
  if (offset == ER_FAILED || xts_mark_ptr_visited (indx_info, offset) == ER_FAILED)
    {
      return ER_FAILED;
    }

  if (size <= (int) OR_ALIGNED_BUF_SIZE (a_buf))
    {
      buf_p = buf;
    }
  else
    {
      buf_p = (char *) malloc (size);
      if (buf_p == NULL)
	{
	  xts_Xasl_errcode = ER_OUT_OF_VIRTUAL_MEMORY;
	  return ER_FAILED;
	}

      is_buf_alloced = true;
    }

  /* the whole size is copied to the stream, and packing can leave bytes of it unwritten: clear them */
  memset (buf_p, 0, size);

  buf = xts_process_indx_info (buf_p, indx_info);
  if (buf == NULL)
    {
      offset = ER_FAILED;
      goto end;
    }
  assert (buf <= buf_p + size);

  memcpy (&xts_Stream_buffer[offset], buf_p, size);

end:
  if (is_buf_alloced)
    {
      free_and_init (buf_p);
    }

  return offset;
}

static int
xts_save_outptr_list (const OUTPTR_LIST * outptr_list)
{
  int offset;
  int size;
  OR_ALIGNED_BUF (sizeof (*outptr_list) * 2) a_buf;
  char *buf = OR_ALIGNED_BUF_START (a_buf);
  char *buf_p = NULL;
  bool is_buf_alloced = false;

  if (outptr_list == NULL)
    {
      return NO_ERROR;
    }

  offset = xts_get_offset_visited_ptr (outptr_list);
  if (offset != ER_FAILED)
    {
      return offset;
    }

  size = xts_sizeof_outptr_list (outptr_list);
  if (size == ER_FAILED)
    {
      return ER_FAILED;
    }

  offset = xts_reserve_location_in_stream (size);
  if (offset == ER_FAILED || xts_mark_ptr_visited (outptr_list, offset) == ER_FAILED)
    {
      return ER_FAILED;
    }

  if (size <= (int) OR_ALIGNED_BUF_SIZE (a_buf))
    {
      buf_p = buf;
    }
  else
    {
      buf_p = (char *) malloc (size);
      if (buf_p == NULL)
	{
	  xts_Xasl_errcode = ER_OUT_OF_VIRTUAL_MEMORY;
	  return ER_FAILED;
	}

      is_buf_alloced = true;
    }

  /* the whole size is copied to the stream, and packing can leave bytes of it unwritten: clear them */
  memset (buf_p, 0, size);

  buf = xts_process_outptr_list (buf_p, outptr_list);
  if (buf == NULL)
    {
      offset = ER_FAILED;
      goto end;
    }
  assert (buf <= buf_p + size);

  memcpy (&xts_Stream_buffer[offset], buf_p, size);

end:
  if (is_buf_alloced)
    {
      free_and_init (buf_p);
    }

  return offset;
}

static int
xts_save_selupd_list (const SELUPD_LIST * selupd_list)
{
  int offset;
  int size;
  OR_ALIGNED_BUF (sizeof (*selupd_list) * 2) a_buf;
  char *buf = OR_ALIGNED_BUF_START (a_buf);
  char *buf_p = NULL;
  bool is_buf_alloced = false;

  if (selupd_list == NULL)
    {
      return NO_ERROR;
    }

  offset = xts_get_offset_visited_ptr (selupd_list);
  if (offset != ER_FAILED)
    {
      return offset;
    }

  size = xts_sizeof_selupd_list (selupd_list);
  if (size == ER_FAILED)
    {
      return ER_FAILED;
    }

  offset = xts_reserve_location_in_stream (size);
  if (offset == ER_FAILED || xts_mark_ptr_visited (selupd_list, offset) == ER_FAILED)
    {
      return ER_FAILED;
    }

  if (size <= (int) OR_ALIGNED_BUF_SIZE (a_buf))
    {
      buf_p = buf;
    }
  else
    {
      buf_p = (char *) malloc (size);
      if (buf_p == NULL)
	{
	  xts_Xasl_errcode = ER_OUT_OF_VIRTUAL_MEMORY;
	  return ER_FAILED;
	}

      is_buf_alloced = true;
    }

  /* the whole size is copied to the stream, and packing can leave bytes of it unwritten: clear them */
  memset (buf_p, 0, size);

  buf = xts_process_selupd_list (buf_p, selupd_list);
  if (buf == NULL)
    {
      offset = ER_FAILED;
      goto end;
    }
  assert (buf <= buf_p + size);

  memcpy (&xts_Stream_buffer[offset], buf_p, size);

end:
  if (is_buf_alloced)
    {
      free_and_init (buf_p);
    }

  return offset;
}

static int
xts_save_pred_expr (const PRED_EXPR * pred_expr)
{
  int offset;
  int size;
  OR_ALIGNED_BUF (sizeof (*pred_expr) * 2) a_buf;
  char *buf = OR_ALIGNED_BUF_START (a_buf);
  char *buf_p = NULL;
  bool is_buf_alloced = false;

  if (pred_expr == NULL)
    {
      return NO_ERROR;
    }

  offset = xts_get_offset_visited_ptr (pred_expr);
  if (offset != ER_FAILED)
    {
      return offset;
    }

  size = xts_sizeof_pred_expr (pred_expr);
  if (size == ER_FAILED)
    {
      return ER_FAILED;
    }

  offset = xts_reserve_location_in_stream (size);
  if (offset == ER_FAILED || xts_mark_ptr_visited (pred_expr, offset) == ER_FAILED)
    {
      return ER_FAILED;
    }

  if (size <= (int) OR_ALIGNED_BUF_SIZE (a_buf))
    {
      buf_p = buf;
    }
  else
    {
      buf_p = (char *) malloc (size);
      if (buf_p == NULL)
	{
	  xts_Xasl_errcode = ER_OUT_OF_VIRTUAL_MEMORY;
	  return ER_FAILED;
	}

      is_buf_alloced = true;
    }

  /* the whole size is copied to the stream, and packing can leave bytes of it unwritten: clear them */
  memset (buf_p, 0, size);

  buf = xts_process_pred_expr (buf_p, pred_expr);
  if (buf == NULL)
    {
      offset = ER_FAILED;
      goto end;
    }
  assert (buf <= buf_p + size);

  memcpy (&xts_Stream_buffer[offset], buf_p, size);

end:
  if (is_buf_alloced)
    {
      free_and_init (buf_p);
    }

  return offset;
}

static int
xts_save_regu_variable (const REGU_VARIABLE * regu_var)
{
  int offset;
  int size;
  OR_ALIGNED_BUF (sizeof (*regu_var) * 2) a_buf;
  char *buf = OR_ALIGNED_BUF_START (a_buf);
  char *buf_p = NULL;
  bool is_buf_alloced = false;

  if (regu_var == NULL)
    {
      return NO_ERROR;
    }

  offset = xts_get_offset_visited_ptr (regu_var);
  if (offset != ER_FAILED)
    {
      return offset;
    }

  size = xts_sizeof_regu_variable (regu_var);
  if (size == ER_FAILED)
    {
      return ER_FAILED;
    }

  offset = xts_reserve_location_in_stream (size);
  if (offset == ER_FAILED || xts_mark_ptr_visited (regu_var, offset) == ER_FAILED)
    {
      return ER_FAILED;
    }

  if (size <= (int) OR_ALIGNED_BUF_SIZE (a_buf))
    {
      buf_p = buf;
    }
  else
    {
      buf_p = (char *) malloc (size);
      if (buf_p == NULL)
	{
	  xts_Xasl_errcode = ER_OUT_OF_VIRTUAL_MEMORY;
	  return ER_FAILED;
	}

      is_buf_alloced = true;
    }

  /* the whole size is copied to the stream, and packing can leave bytes of it unwritten: clear them */
  memset (buf_p, 0, size);

  buf = xts_process_regu_variable (buf_p, regu_var);
  if (buf == NULL)
    {
      offset = ER_FAILED;
      goto end;
    }
  assert (buf <= buf_p + size);

  memcpy (&xts_Stream_buffer[offset], buf_p, size);

end:
  if (is_buf_alloced)
    {
      free_and_init (buf_p);
    }

  return offset;
}

static int
xts_save_sort_list (const SORT_LIST * sort_list)
{
  int offset;
  int size;
  OR_ALIGNED_BUF (sizeof (*sort_list) * 2) a_buf;
  char *buf = OR_ALIGNED_BUF_START (a_buf);
  char *buf_p = NULL;
  bool is_buf_alloced = false;

  if (sort_list == NULL)
    {
      return NO_ERROR;
    }

  offset = xts_get_offset_visited_ptr (sort_list);
  if (offset != ER_FAILED)
    {
      return offset;
    }

  size = xts_sizeof_sort_list (sort_list);
  if (size == ER_FAILED)
    {
      return ER_FAILED;
    }

  offset = xts_reserve_location_in_stream (size);
  if (offset == ER_FAILED || xts_mark_ptr_visited (sort_list, offset) == ER_FAILED)
    {
      return ER_FAILED;
    }

  if (size <= (int) OR_ALIGNED_BUF_SIZE (a_buf))
    {
      buf_p = buf;
    }
  else
    {
      buf_p = (char *) malloc (size);
      if (buf_p == NULL)
	{
	  xts_Xasl_errcode = ER_OUT_OF_VIRTUAL_MEMORY;
	  return ER_FAILED;
	}

      is_buf_alloced = true;
    }

  /* the whole size is copied to the stream, and packing can leave bytes of it unwritten: clear them */
  memset (buf_p, 0, size);

  buf = xts_process_sort_list (buf_p, sort_list);
  if (buf == NULL)
    {
      offset = ER_FAILED;
      goto end;
    }
  assert (buf <= buf_p + size);

  memcpy (&xts_Stream_buffer[offset], buf_p, size);

end:
  if (is_buf_alloced)
    {
      free_and_init (buf_p);
    }

  return offset;
}

static int
xts_save_val_list (const VAL_LIST * val_list)
{
  int offset;
  int size;
  OR_ALIGNED_BUF (sizeof (*val_list) * 2) a_buf;
  char *buf = OR_ALIGNED_BUF_START (a_buf);
  char *buf_p = NULL;
  bool is_buf_alloced = false;

  if (val_list == NULL)
    {
      return NO_ERROR;
    }

  offset = xts_get_offset_visited_ptr (val_list);
  if (offset != ER_FAILED)
    {
      return offset;
    }

  size = xts_sizeof_val_list (val_list);
  if (size == ER_FAILED)
    {
      return ER_FAILED;
    }

  offset = xts_reserve_location_in_stream (size);
  if (offset == ER_FAILED || xts_mark_ptr_visited (val_list, offset) == ER_FAILED)
    {
      return ER_FAILED;
    }

  if (size <= (int) OR_ALIGNED_BUF_SIZE (a_buf))
    {
      buf_p = buf;
    }
  else
    {
      buf_p = (char *) malloc (size);
      if (buf_p == NULL)
	{
	  xts_Xasl_errcode = ER_OUT_OF_VIRTUAL_MEMORY;
	  return ER_FAILED;
	}

      is_buf_alloced = true;
    }

  /* the whole size is copied to the stream, and packing can leave bytes of it unwritten: clear them */
  memset (buf_p, 0, size);

  buf = xts_process_val_list (buf_p, val_list);
  if (buf == NULL)
    {
      offset = ER_FAILED;
      goto end;
    }
  assert (buf <= buf_p + size);

  memcpy (&xts_Stream_buffer[offset], buf_p, size);

end:
  if (is_buf_alloced)
    {
      free_and_init (buf_p);
    }

  return offset;
}

static char *
xts_process_sub_xasl_id (char *ptr, const XASL_ID * sub_xasl_id)
{
  int i;

  ptr = or_pack_sha1 (ptr, &sub_xasl_id->sha1);

  OR_PUT_INT (ptr, sub_xasl_id->cache_flag);
  ptr += OR_INT_SIZE;
  OR_PUT_INT (ptr, sub_xasl_id->time_stored.sec);
  ptr += OR_INT_SIZE;
  OR_PUT_INT (ptr, sub_xasl_id->time_stored.usec);
  ptr += OR_INT_SIZE;

  return ptr;
}

static int
xts_save_sub_xasl_id (const XASL_ID * sub_xasl_id)
{
  int offset, i;
  int size;
  char *ptr;

  OR_ALIGNED_BUF (sizeof (*sub_xasl_id)) a_buf;
  char *buf = OR_ALIGNED_BUF_START (a_buf);

  char *buf_p = NULL;
  bool is_buf_alloced = false;

  if (sub_xasl_id == NULL)
    {
      return NO_ERROR;
    }

  offset = xts_get_offset_visited_ptr (sub_xasl_id);
  if (offset != ER_FAILED)
    {
      return offset;
    }

  size = sizeof (XASL_ID);

  offset = xts_reserve_location_in_stream (size);
  if (offset == ER_FAILED || xts_mark_ptr_visited (sub_xasl_id, offset) == ER_FAILED)
    {
      return ER_FAILED;
    }

  if (size <= (int) OR_ALIGNED_BUF_SIZE (a_buf))
    {
      buf_p = buf;
    }
  else
    {
      buf_p = (char *) malloc (size);
      if (buf_p == NULL)
	{
	  xts_Xasl_errcode = ER_OUT_OF_VIRTUAL_MEMORY;
	  return ER_FAILED;
	}

      is_buf_alloced = true;
    }

  /* the whole size is copied to the stream, and packing can leave bytes of it unwritten: clear them */
  memset (buf_p, 0, size);

  buf = xts_process_sub_xasl_id (buf_p, sub_xasl_id);
  if (buf == NULL)
    {
      offset = ER_FAILED;
      goto end;
    }
  assert (buf <= buf_p + size);

  memcpy (&xts_Stream_buffer[offset], buf_p, size);

end:
  if (is_buf_alloced)
    {
      free_and_init (buf_p);
    }

  return offset;
}

static int
xts_save_db_value (const DB_VALUE * value)
{
  int offset;
  int size;
  OR_ALIGNED_BUF (sizeof (*value) * 2) a_buf;
  char *buf = OR_ALIGNED_BUF_START (a_buf);
  char *buf_p = NULL;
  bool is_buf_alloced = false;

  if (value == NULL)
    {
      return NO_ERROR;
    }

  offset = xts_get_offset_visited_ptr (value);
  if (offset != ER_FAILED)
    {
      return offset;
    }

  size = xts_sizeof_db_value (value);
  if (size == ER_FAILED)
    {
      offset = ER_FAILED;
      goto end;
    }

  offset = xts_reserve_location_in_stream (size);
  if (offset == ER_FAILED || xts_mark_ptr_visited (value, offset) == ER_FAILED)
    {
      offset = ER_FAILED;
      goto end;
    }

  if (size <= (int) OR_ALIGNED_BUF_SIZE (a_buf))
    {
      buf_p = buf;
    }
  else
    {
      buf_p = (char *) malloc (size);
      if (buf_p == NULL)
	{
	  xts_Xasl_errcode = ER_OUT_OF_VIRTUAL_MEMORY;
	  offset = ER_FAILED;
	  goto end;
	}

      is_buf_alloced = true;
    }

  /* the whole size is copied to the stream, and packing can leave bytes of it unwritten: clear them */
  memset (buf_p, 0, size);

  buf = xts_process_db_value (buf_p, value);
  if (buf == NULL)
    {
      offset = ER_FAILED;
      goto end;
    }
  assert (buf <= buf_p + size);

  memcpy (&xts_Stream_buffer[offset], buf_p, size);

end:
  if (is_buf_alloced)
    {
      free_and_init (buf_p);
    }
  pr_clear_compressed_string ((DB_VALUE *) value);

  return offset;
}

static int
xts_save_xasl_node (const XASL_NODE * xasl)
{
  int offset;
  int size;
  OR_ALIGNED_BUF (sizeof (*xasl) * 2) a_buf;
  char *buf = OR_ALIGNED_BUF_START (a_buf);
  char *buf_p = NULL;
  bool is_buf_alloced = false;

  if (xasl == NULL)
    {
      return NO_ERROR;
    }

  offset = xts_get_offset_visited_ptr (xasl);
  if (offset != ER_FAILED)
    {
      return offset;
    }

  size = xts_sizeof_xasl_node (xasl);
  if (size == ER_FAILED)
    {
      return ER_FAILED;
    }

  offset = xts_reserve_location_in_stream (size);
  if (offset == ER_FAILED || xts_mark_ptr_visited (xasl, offset) == ER_FAILED)
    {
      return ER_FAILED;
    }

  if (size <= (int) OR_ALIGNED_BUF_SIZE (a_buf))
    {
      buf_p = buf;
    }
  else
    {
      buf_p = (char *) malloc (size);
      if (buf_p == NULL)
	{
	  xts_Xasl_errcode = ER_OUT_OF_VIRTUAL_MEMORY;
	  return ER_FAILED;
	}

      is_buf_alloced = true;
    }

  /* the whole size is copied to the stream, and packing can leave bytes of it unwritten: clear them */
  memset (buf_p, 0, size);

  buf = xts_process_xasl_node (buf_p, xasl);
  if (buf == NULL)
    {
      offset = ER_FAILED;
      goto end;
    }

  assert (buf <= buf_p + size);

  memcpy (&xts_Stream_buffer[offset], buf_p, size);

end:
  if (is_buf_alloced)
    {
      free_and_init (buf_p);
    }

  return offset;
}

static int
xts_save_filter_pred_node (const PRED_EXPR_WITH_CONTEXT * pred)
{
  int offset;
  int size;
  OR_ALIGNED_BUF (sizeof (*pred) * 2) a_buf;
  char *buf = OR_ALIGNED_BUF_START (a_buf);
  char *buf_p = NULL;
  bool is_buf_alloced = false;

  if (pred == NULL)
    {
      return NO_ERROR;
    }

  offset = xts_get_offset_visited_ptr (pred);
  if (offset != ER_FAILED)
    {
      return offset;
    }

  size = xts_sizeof_filter_pred_node (pred);
  if (size == ER_FAILED)
    {
      return ER_FAILED;
    }

  offset = xts_reserve_location_in_stream (size);
  if (offset == ER_FAILED || xts_mark_ptr_visited (pred, offset) == ER_FAILED)
    {
      return ER_FAILED;
    }

  if (size <= (int) OR_ALIGNED_BUF_SIZE (a_buf))
    {
      buf_p = buf;
    }
  else
    {
      buf_p = (char *) malloc (size);
      if (buf_p == NULL)
	{
	  xts_Xasl_errcode = ER_OUT_OF_VIRTUAL_MEMORY;
	  return ER_FAILED;
	}

      is_buf_alloced = true;
    }

  /* the whole size is copied to the stream, and packing can leave bytes of it unwritten: clear them */
  memset (buf_p, 0, size);

  buf = xts_process_filter_pred_node (buf_p, pred);
  if (buf == NULL)
    {
      offset = ER_FAILED;
      goto end;
    }
  assert (buf <= buf_p + size);

  memcpy (&xts_Stream_buffer[offset], buf_p, size);

end:
  if (is_buf_alloced)
    {
      free_and_init (buf_p);
    }

  return offset;
}

static int
xts_save_func_pred (const FUNC_PRED * func_pred)
{
  int offset;
  int size;
  OR_ALIGNED_BUF (sizeof (*func_pred) * 2) a_buf;
  char *buf = OR_ALIGNED_BUF_START (a_buf);
  char *buf_p = NULL;
  bool is_buf_alloced = false;

  if (func_pred == NULL)
    {
      return NO_ERROR;
    }

  offset = xts_get_offset_visited_ptr (func_pred);
  if (offset != ER_FAILED)
    {
      return offset;
    }

  size = xts_sizeof_func_pred (func_pred);
  if (size == ER_FAILED)
    {
      return ER_FAILED;
    }

  offset = xts_reserve_location_in_stream (size);
  if (offset == ER_FAILED || xts_mark_ptr_visited (func_pred, offset) == ER_FAILED)
    {
      return ER_FAILED;
    }

  if (size <= (int) OR_ALIGNED_BUF_SIZE (a_buf))
    {
      buf_p = buf;
    }
  else
    {
      buf_p = (char *) malloc (size);
      if (buf_p == NULL)
	{
	  xts_Xasl_errcode = ER_OUT_OF_VIRTUAL_MEMORY;
	  return ER_FAILED;
	}

      is_buf_alloced = true;
    }

  /* the whole size is copied to the stream, and packing can leave bytes of it unwritten: clear them */
  memset (buf_p, 0, size);

  buf = xts_process_func_pred (buf_p, func_pred);
  if (buf == NULL)
    {
      offset = ER_FAILED;
      goto end;
    }
  assert (buf <= buf_p + size);

  memcpy (&xts_Stream_buffer[offset], buf_p, size);

end:
  if (is_buf_alloced)
    {
      free_and_init (buf_p);
    }

  return offset;
}

static int
xts_save_cache_attrinfo (const HEAP_CACHE_ATTRINFO * attrinfo)
{
  int offset;
  int size;
  OR_ALIGNED_BUF (sizeof (*attrinfo) * 2) a_buf;
  char *buf = OR_ALIGNED_BUF_START (a_buf);
  char *buf_p = NULL;
  bool is_buf_alloced = false;

  if (attrinfo == NULL)
    {
      return NO_ERROR;
    }

  offset = xts_get_offset_visited_ptr (attrinfo);
  if (offset != ER_FAILED)
    {
      return offset;
    }

  size = xts_sizeof_cache_attrinfo (attrinfo);
  if (size == ER_FAILED)
    {
      return ER_FAILED;
    }

  offset = xts_reserve_location_in_stream (size);
  if (offset == ER_FAILED || xts_mark_ptr_visited (attrinfo, offset) == ER_FAILED)
    {
      return ER_FAILED;
    }

  if (size <= (int) OR_ALIGNED_BUF_SIZE (a_buf))
    {
      buf_p = buf;
    }
  else
    {
      buf_p = (char *) malloc (size);
      if (buf_p == NULL)
	{
	  xts_Xasl_errcode = ER_OUT_OF_VIRTUAL_MEMORY;
	  return ER_FAILED;
	}

      is_buf_alloced = true;
    }

  /* the whole size is copied to the stream, and packing can leave bytes of it unwritten: clear them */
  memset (buf_p, 0, size);

  buf = xts_process_cache_attrinfo (buf_p);
  if (buf == NULL)
    {
      offset = ER_FAILED;
      goto end;
    }
  assert (buf <= buf_p + size);

  memcpy (&xts_Stream_buffer[offset], buf_p, size);

end:
  if (is_buf_alloced)
    {
      free_and_init (buf_p);
    }

  return offset;
}

#if 0
/*
 * there are currently no pointers to these type of structures in xasl
 * so there is no need to have a separate restore function.
 */

static int
xts_save_merge_list_info (const MERGELIST_PROC_NODE * mergelist_proc)
{
  int offset;
  int size;
  OR_ALIGNED_BUF (sizeof (*mergelist_proc) * 2) a_buf;
  char *buf = OR_ALIGNED_BUF_START (a_buf);
  char *buf_p = NULL;
  bool is_buf_alloced = false;

  if (mergelist_proc == NULL)
    {
      return NO_ERROR;
    }

  offset = xts_get_offset_visited_ptr (mergelist_proc);
  if (offset != ER_FAILED)
    {
      return offset;
    }

  size = xts_sizeof_merge_list_info (mergelist_proc);
  if (size == ER_FAILED)
    {
      return ER_FAILED;
    }

  offset = xts_reserve_location_in_stream (size);
  if (offset == ER_FAILED || xts_mark_ptr_visited (mergelist_proc, offset) == ER_FAILED)
    {
      return ER_FAILED;
    }

  if (size <= (int) OR_ALIGNED_BUF_SIZE (a_buf))
    {
      buf_p = buf;
    }
  else
    {
      buf_p = (char *) malloc (size);
      if (buf_p == NULL)
	{
	  xts_Xasl_errcode = ER_OUT_OF_VIRTUAL_MEMORY;
	  return ER_FAILED;
	}

      is_buf_alloced = true;
    }

  /* the whole size is copied to the stream, and packing can leave bytes of it unwritten: clear them */
  memset (buf_p, 0, size);

  if (xts_process_merge_list_info (buf_p, mergelist_proc) == NULL)
    {
      offset = ER_FAILED;
      goto end;
    }

  memcpy (&xts_Stream_buffer[offset], buf_p, size);

end:
  if (is_buf_alloced)
    {
      free_and_init (buf_p);
    }

  return offset;
}

static int
xts_save_ls_merge_info (const QFILE_LIST_MERGE_INFO * list_merge_info)
{
  int offset;
  int size;
  OR_ALIGNED_BUF (sizeof (*list_merge_info) * 2) a_buf;
  char *buf = OR_ALIGNED_BUF_START (a_buf);
  char *buf_p = NULL;
  bool is_buf_alloced = false;

  if (list_merge_info == NULL)
    {
      return NO_ERROR;
    }

  offset = xts_get_offset_visited_ptr (list_merge_info);
  if (offset != ER_FAILED)
    {
      return offset;
    }

  size = xts_sizeof_ls_merge_info (list_merge_info);
  if (size == ER_FAILED)
    {
      return ER_FAILED;
    }

  offset = xts_reserve_location_in_stream (size);
  if (offset == ER_FAILED || xts_mark_ptr_visited (list_merge_info, offset) == ER_FAILED)
    {
      return ER_FAILED;
    }

  if (size <= (int) OR_ALIGNED_BUF_SIZE (a_buf))
    {
      buf_p = buf;
    }
  else
    {
      buf_p = (char *) malloc (size);
      if (buf_p == NULL)
	{
	  xts_Xasl_errcode = ER_OUT_OF_VIRTUAL_MEMORY;
	  return ER_FAILED;
	}

      is_buf_alloced = true;
    }

  /* the whole size is copied to the stream, and packing can leave bytes of it unwritten: clear them */
  memset (buf_p, 0, size);

  if (xts_process_ls_merge_info (buf_p, list_merge_info) == NULL)
    {
      offset = ER_FAILED;
      goto end;
    }

  memcpy (&xts_Stream_buffer[offset], buf_p, size);

end:
  if (is_buf_alloced)
    {
      free_and_init (buf_p);
    }

  return offset;
}

static int
xts_save_update_info (const UPDATE_PROC_NODE * update_proc)
{
  int offset;
  int size;
  OR_ALIGNED_BUF (sizeof (*update_proc) * 2) a_buf;
  char *buf = OR_ALIGNED_BUF_START (a_buf);
  char *buf_p = NULL;
  bool is_buf_alloced = false;

  if (update_proc == NULL)
    {
      return NO_ERROR;
    }

  offset = xts_get_offset_visited_ptr (update_proc);
  if (offset != ER_FAILED)
    {
      return offset;
    }

  size = xts_sizeof_update_info (update_proc);
  if (size == ER_FAILED)
    {
      return ER_FAILED;
    }

  offset = xts_reserve_location_in_stream (size);
  if (offset == ER_FAILED || xts_mark_ptr_visited (update_proc, offset) == ER_FAILED)
    {
      return ER_FAILED;
    }

  if (size <= (int) OR_ALIGNED_BUF_SIZE (a_buf))
    {
      buf_p = buf;
    }
  else
    {
      buf_p = (char *) malloc (size);
      if (buf_p == NULL)
	{
	  xts_Xasl_errcode = ER_OUT_OF_VIRTUAL_MEMORY;
	  return ER_FAILED;
	}

      is_buf_alloced = true;
    }

  /* the whole size is copied to the stream, and packing can leave bytes of it unwritten: clear them */
  memset (buf_p, 0, size);

  if (xts_process_update_info (buf_p, update_proc) == NULL)
    {
      offset = ER_FAILED;
      goto end;
    }

  memcpy (&xts_Stream_buffer[offset], buf_p, size);

end:
  if (is_buf_alloced)
    {
      free_and_init (buf_p);
    }

  return offset;
}

static int
xts_save_delete_info (const DELETE_PROC_NODE * delete_proc)
{
  int offset;
  int size;
  OR_ALIGNED_BUF (sizeof (*delete_proc) * 2) a_buf;
  char *buf = OR_ALIGNED_BUF_START (a_buf);
  char *buf_p = NULL;
  bool is_buf_alloced = false;

  if (delete_proc == NULL)
    {
      return NO_ERROR;
    }

  offset = xts_get_offset_visited_ptr (delete_proc);
  if (offset != ER_FAILED)
    {
      return offset;
    }

  size = xts_sizeof_delete_info (delete_proc);
  if (size == ER_FAILED)
    {
      return ER_FAILED;
    }

  offset = xts_reserve_location_in_stream (size);
  if (offset == ER_FAILED || xts_mark_ptr_visited (delete_proc, offset) == ER_FAILED)
    {
      return ER_FAILED;
    }

  if (size <= (int) OR_ALIGNED_BUF_SIZE (a_buf))
    {
      buf_p = buf;
    }
  else
    {
      buf_p = (char *) malloc (size);
      if (buf_p == NULL)
	{
	  xts_Xasl_errcode = ER_OUT_OF_VIRTUAL_MEMORY;
	  return ER_FAILED;
	}

      is_buf_alloced = true;
    }

  /* the whole size is copied to the stream, and packing can leave bytes of it unwritten: clear them */
  memset (buf_p, 0, size);

  if (xts_process_delete_info (buf_p, delete_proc) == NULL)
    {
      offset = ER_FAILED;
      goto end;
    }

  memcpy (&xts_Stream_buffer[offset], buf_p, size);

end:
  if (is_buf_alloced)
    {
      free_and_init (buf_p);
    }

  return offset;
}

static int
xts_save_insert_info (const INSERT_PROC_NODE * insert_proc)
{
  int offset;
  int size;
  OR_ALIGNED_BUF (sizeof (*insert_proc) * 2) a_buf;
  char *buf = OR_ALIGNED_BUF_START (a_buf);
  char *buf_p = NULL;
  bool is_buf_alloced = false;

  if (insert_proc == NULL)
    {
      return NO_ERROR;
    }

  offset = xts_get_offset_visited_ptr (insert_proc);
  if (offset != ER_FAILED)
    {
      return offset;
    }

  size = xts_sizeof_insert_proc (insert_proc);
  if (size == ER_FAILED)
    {
      return ER_FAILED;
    }

  offset = xts_reserve_location_in_stream (size);
  if (offset == ER_FAILED || xts_mark_ptr_visited (insert_proc, offset) == ER_FAILED)
    {
      return ER_FAILED;
    }

  if (size <= (int) OR_ALIGNED_BUF_SIZE (a_buf))
    {
      buf_p = buf;
    }
  else
    {
      buf_p = (char *) malloc (size);
      if (buf_p == NULL)
	{
	  xts_Xasl_errcode = ER_OUT_OF_VIRTUAL_MEMORY;
	  return ER_FAILED;
	}

      is_buf_alloced = true;
    }

  /* the whole size is copied to the stream, and packing can leave bytes of it unwritten: clear them */
  memset (buf_p, 0, size);

  if (xts_process_insert_info (buf_p, insert_proc) == NULL)
    {
      offset = ER_FAILED;
      goto end;
    }

  memcpy (&xts_Stream_buffer[offset], buf_p, size);

end:
  if (is_buf_alloced)
    {
      free_and_init (buf_p);
    }

  return offset;
}
#endif

static int
xts_save_string (const char *string)
{
  int offset;
  int packed_length, length;

  offset = xts_get_offset_visited_ptr (string);
  if (offset != ER_FAILED)
    {
      return offset;
    }

  packed_length = or_packed_string_length (string, &length);

  assert (string != NULL || length == 0);

  offset = xts_reserve_location_in_stream (packed_length);
  if (offset == ER_FAILED || xts_mark_ptr_visited (string, offset) == ER_FAILED)
    {
      return ER_FAILED;
    }

  or_pack_string_with_length (&xts_Stream_buffer[offset], string, length);

  return offset;
}

/*
 * xts_save_scan_pred_image () - CBRD-27361: a scan's data filter compiled at XASL generation, as the image the server
 *   binds on the filter's first evaluation instead of compiling it (expr_scan_pred_image_pack ())
 *   return: the offset of [size][image] (size 0: the compiler declines the filter), 0 for no filter or no image
 *   pred(in): an access spec's where_pred
 */
static int
xts_save_scan_pred_image (const PRED_EXPR * pred)
{
  void *compiled;
  char *image = NULL;
  int size = 0, offset;

  if (pred == NULL || xts_Index_stream)
    {
      return 0;
    }
  compiled = expr_scan_pred_compile_at_generation (pred);
  if (compiled != NULL)
    {
      image = expr_scan_pred_image_pack (compiled, pred, &size);
      expr_scan_pred_free (compiled);
      if (image == NULL)
	{
	  /* a program the image cannot name, or no memory: the server compiles the filter itself */
	  return 0;
	}
    }

  offset = xts_reserve_location_in_stream (OR_INT_SIZE + size);
  if (offset == ER_FAILED)
    {
      free_and_init (image);
      return ER_FAILED;
    }
  (void) or_pack_int (&xts_Stream_buffer[offset], size);
  if (size > 0)
    {
      memcpy (&xts_Stream_buffer[offset + OR_INT_SIZE], image, size);
    }
  free_and_init (image);

  return offset;
}

/*
 * xts_save_valptr_prog_image () - CBRD-27361: an outptr list's projection program compiled at XASL generation, as
 *   the image the server binds on the list's first evaluation (expr_valptr_prog_image_at_generation ())
 *   return: the offset of [size][image] (size 0: the list keeps its interpreted fetch), 0 for no image
 *   outptr_list(in):
 *   share_spec(in): the list's node's single heap scan whose data filter the program may read, or NULL
 */
static int
xts_save_valptr_prog_image (const OUTPTR_LIST * outptr_list, const ACCESS_SPEC_TYPE * share_spec)
{
  char *image = NULL;
  int size = 0, offset, rc;

  if (xts_Index_stream)
    {
      return 0;
    }
  rc = expr_valptr_prog_image_at_generation (CONST_CAST (OUTPTR_LIST *, outptr_list), share_spec, &image, &size);
  if (rc < 0)
    {
      /* a program the image cannot name, or no memory: the server compiles the list itself */
      return 0;
    }

  offset = xts_reserve_location_in_stream (OR_INT_SIZE + size);
  if (offset == ER_FAILED)
    {
      free_and_init (image);
      return ER_FAILED;
    }
  (void) or_pack_int (&xts_Stream_buffer[offset], size);
  if (size > 0)
    {
      memcpy (&xts_Stream_buffer[offset + OR_INT_SIZE], image, size);
    }
  free_and_init (image);

  return offset;
}

/*
 * xts_save_agg_prog_image () - CBRD-27361: an aggregate list's operand program compiled at XASL generation, as the
 *   image the server binds on the list's first evaluation (expr_agg_prog_image_at_generation ())
 *   return: the offset of [size][image] (size 0: the operands keep their interpreted fetch), 0 for no image
 *   agg_list(in): the list (its head carries the program)
 *   buildvalue(in): the list is a BUILDVALUE's
 *   share_spec(in): the node's single heap scan whose data filter the program may read, or NULL
 */
static int
xts_save_agg_prog_image (const AGGREGATE_TYPE * agg_list, bool buildvalue, const ACCESS_SPEC_TYPE * share_spec)
{
  char *image = NULL;
  int size = 0, offset, rc;

  if (agg_list == NULL || xts_Index_stream)
    {
      return 0;
    }
  rc = expr_agg_prog_image_at_generation (agg_list, buildvalue, share_spec, &image, &size);
  if (rc < 0)
    {
      /* a program the image cannot name, or no memory: the server compiles the list itself */
      return 0;
    }

  offset = xts_reserve_location_in_stream (OR_INT_SIZE + size);
  if (offset == ER_FAILED)
    {
      free_and_init (image);
      return ER_FAILED;
    }
  (void) or_pack_int (&xts_Stream_buffer[offset], size);
  if (size > 0)
    {
      memcpy (&xts_Stream_buffer[offset + OR_INT_SIZE], image, size);
    }
  free_and_init (image);

  return offset;
}

#if defined(ENABLE_UNUSED_FUNCTION)
static int
xts_save_string_with_length (const char *string, int length)
{
  int offset;

  offset = xts_get_offset_visited_ptr (string);
  if (offset != ER_FAILED)
    {
      return offset;
    }

  offset = xts_reserve_location_in_stream (or_align_length (length));
  if (offset == ER_FAILED || xts_mark_ptr_visited (string, offset) == ER_FAILED)
    {
      return ER_FAILED;
    }

  or_pack_string_with_length (&xts_Stream_buffer[offset], (char *) string, length);

  return offset;
}

static int
xts_save_input_vals (const char *input_vals_p, int length)
{
  int offset;

  offset = xts_get_offset_visited_ptr (input_vals_p);
  if (offset != ER_FAILED)
    {
      return offset;
    }

  offset = xts_reserve_location_in_stream (length);
  if (offset == ER_FAILED || xts_mark_ptr_visited (input_vals_p, offset) == ER_FAILED)
    {
      return ER_FAILED;
    }

  memmove (&xts_Stream_buffer[offset], (char *) input_vals_p, length);

  return offset;
}
#endif

static int
xts_save_db_value_array (DB_VALUE ** db_value_array_p, int nelements)
{
  int offset;
  int *offset_array;
  int i;

  if (db_value_array_p == NULL)
    {
      return NO_ERROR;
    }

  offset_array = (int *) malloc (sizeof (int) * nelements);
  if (offset_array == NULL)
    {
      return ER_FAILED;
    }

  for (i = 0; i < nelements; i++)
    {
      offset_array[i] = xts_save_db_value (db_value_array_p[i]);
      if (offset_array[i] == ER_FAILED)
	{
	  offset = ER_FAILED;
	  goto end;
	}
    }

  offset = xts_save_int_array (offset_array, nelements);

end:
  free_and_init (offset_array);

  return offset;
}

/* CBRD-27583: an object domain keeps its class (include_classoids), as the catalog's does */
static int
xts_save_domain_array (TP_DOMAIN ** domain_array_p, int nelements)
{
  int offset, i, len;
  char *ptr;

  if (domain_array_p == NULL)
    {
      return 0;
    }

  for (len = 0, i = 0; i < nelements; i++)
    {
      len += or_packed_domain_size (domain_array_p[i], 1);
    }

  offset = xts_reserve_location_in_stream (len);
  if (offset == ER_FAILED)
    {
      return ER_FAILED;
    }

  ptr = &xts_Stream_buffer[offset];
  for (i = 0; i < nelements; i++)
    {
      ptr = or_pack_domain (ptr, domain_array_p[i], 1, 0);
    }

  return offset;
}

static int
xts_save_int_array (int *int_array, int nelements)
{
  int offset, i;
  char *ptr;

  if (int_array == NULL)
    {
      return 0;
    }

  offset = xts_reserve_location_in_stream (OR_INT_SIZE * nelements);
  if (offset == ER_FAILED)
    {
      return ER_FAILED;
    }

  ptr = &xts_Stream_buffer[offset];
  for (i = 0; i < nelements; ++i)
    {
      ptr = or_pack_int (ptr, int_array[i]);
    }

  return offset;
}

static int
xts_save_hfid_array (HFID * hfid_array, int nelements)
{
  int offset, i;
  char *ptr;

  if (hfid_array == NULL)
    {
      return 0;
    }

  offset = xts_reserve_location_in_stream (OR_HFID_SIZE * nelements);
  if (offset == ER_FAILED)
    {
      return ER_FAILED;
    }

  ptr = &xts_Stream_buffer[offset];
  for (i = 0; i < nelements; ++i)
    {
      ptr = or_pack_hfid (ptr, &hfid_array[i]);
    }

  return offset;
}

static int
xts_save_oid_array (OID * oid_array, int nelements)
{
  int offset, i;
  char *ptr;

  if (oid_array == NULL)
    {
      return 0;
    }

  offset = xts_reserve_location_in_stream (OR_OID_SIZE * nelements);
  if (offset == ER_FAILED)
    {
      return ER_FAILED;
    }

  ptr = &xts_Stream_buffer[offset];
  for (i = 0; i < nelements; ++i)
    {
      ptr = or_pack_oid (ptr, &oid_array[i]);
    }

  return offset;
}

/*
 * Save the regu_variable_list as an array to avoid recursion in the server.
 * Pack the array size first, then the array.
 */
#define OFFSET_BUFFER_SIZE 32

static int
xts_save_regu_variable_list (const REGU_VARIABLE_LIST regu_var_list)
{
  int offset;
  int *regu_var_offset_table;
  int offset_local_buffer[OFFSET_BUFFER_SIZE];
  REGU_VARIABLE_LIST regu_var_p;
  int nelements, i;

  if (regu_var_list == NULL)
    {
      return 0;
    }

  offset = xts_get_offset_visited_ptr (regu_var_list);
  if (offset != ER_FAILED)
    {
      return offset;
    }

  nelements = 0;
  for (regu_var_p = regu_var_list; regu_var_p; regu_var_p = regu_var_p->next)
    {
      ++nelements;
    }

  if (OFFSET_BUFFER_SIZE <= nelements)
    {
      regu_var_offset_table = (int *) malloc (sizeof (int) * (nelements + 1));
      if (regu_var_offset_table == NULL)
	{
	  return ER_FAILED;
	}
    }
  else
    {
      regu_var_offset_table = offset_local_buffer;
    }

  i = 0;
  regu_var_offset_table[i++] = nelements;
  for (regu_var_p = regu_var_list; regu_var_p; ++i, regu_var_p = regu_var_p->next)
    {
      regu_var_offset_table[i] = xts_save_regu_variable (&regu_var_p->value);
      if (regu_var_offset_table[i] == ER_FAILED)
	{
	  if (regu_var_offset_table != offset_local_buffer)
	    {
	      free_and_init (regu_var_offset_table);
	    }
	  return ER_FAILED;
	}
    }

  offset = xts_save_int_array (regu_var_offset_table, nelements + 1);

  if (regu_var_offset_table != offset_local_buffer)
    {
      free_and_init (regu_var_offset_table);
    }

  if (offset == ER_FAILED || xts_mark_ptr_visited (regu_var_list, offset) == ER_FAILED)
    {
      return ER_FAILED;
    }

  return offset;
}

static int
xts_save_regu_varlist_list (const REGU_VARLIST_LIST regu_var_list_list)
{
  int offset;
  int *regu_var_list_offset_table;
  int offset_local_buffer[OFFSET_BUFFER_SIZE];
  REGU_VARLIST_LIST regu_var_list_p;
  int nelements, i;

  if (regu_var_list_list == NULL)
    {
      return 0;
    }

  offset = xts_get_offset_visited_ptr (regu_var_list_list);
  if (offset != ER_FAILED)
    {
      return offset;
    }

  nelements = 0;
  for (regu_var_list_p = regu_var_list_list; regu_var_list_p; regu_var_list_p = regu_var_list_p->next)
    {
      ++nelements;
    }

  if (OFFSET_BUFFER_SIZE <= nelements)
    {
      regu_var_list_offset_table = (int *) malloc (sizeof (int) * (nelements + 1));
      if (regu_var_list_offset_table == NULL)
	{
	  return ER_FAILED;
	}
    }
  else
    {
      regu_var_list_offset_table = offset_local_buffer;
    }

  i = 0;
  regu_var_list_offset_table[i++] = nelements;
  for (regu_var_list_p = regu_var_list_list; regu_var_list_p; ++i, regu_var_list_p = regu_var_list_p->next)
    {
      regu_var_list_offset_table[i] = xts_save_regu_variable_list (regu_var_list_p->list);
      if (regu_var_list_offset_table[i] == ER_FAILED)
	{
	  if (regu_var_list_offset_table != offset_local_buffer)
	    {
	      free_and_init (regu_var_list_offset_table);
	    }
	  return ER_FAILED;
	}
    }

  offset = xts_save_int_array (regu_var_list_offset_table, nelements + 1);

  if (regu_var_list_offset_table != offset_local_buffer)
    {
      free_and_init (regu_var_list_offset_table);
    }

  if (offset == ER_FAILED || xts_mark_ptr_visited (regu_var_list_list, offset) == ER_FAILED)
    {
      return ER_FAILED;
    }

  return offset;
}

static int
xts_save_key_range_array (const KEY_RANGE * key_range_array, int nelements)
{
  int offset, i, j;
  int *key_range_offset_table;

  if (key_range_array == NULL)
    {
      return 0;
    }

  offset = xts_get_offset_visited_ptr (key_range_array);
  if (offset != ER_FAILED)
    {
      return offset;
    }

  key_range_offset_table = (int *) malloc (sizeof (int) * 3 * nelements);
  if (key_range_offset_table == NULL)
    {
      return ER_FAILED;
    }

  for (i = 0, j = 0; i < nelements; i++, j++)
    {
      key_range_offset_table[j] = key_range_array[i].range;

      if (key_range_array[i].key1)
	{
	  key_range_offset_table[++j] = xts_save_regu_variable (key_range_array[i].key1);
	  if (key_range_offset_table[j] == ER_FAILED)
	    {
	      free_and_init (key_range_offset_table);
	      return ER_FAILED;
	    }
	}
      else
	{
	  key_range_offset_table[++j] = 0;
	}

      if (key_range_array[i].key2)
	{
	  key_range_offset_table[++j] = xts_save_regu_variable (key_range_array[i].key2);
	  if (key_range_offset_table[j] == ER_FAILED)
	    {
	      free_and_init (key_range_offset_table);
	      return ER_FAILED;
	    }
	}
      else
	{
	  key_range_offset_table[++j] = 0;
	}
    }

  offset = xts_save_int_array (key_range_offset_table, 3 * nelements);

  free_and_init (key_range_offset_table);

  return offset;
}

static int
xts_save_key_val_array (const KEY_VAL_RANGE * key_val_array, int nelements)
{
  int offset, i;
  char *ptr;

  if (key_val_array == NULL)
    {
      return 0;
    }

  offset = xts_reserve_location_in_stream (sizeof (KEY_VAL_RANGE) * nelements);
  if (offset == ER_FAILED)
    {
      return ER_FAILED;
    }

  ptr = &xts_Stream_buffer[offset];
  for (i = 0; i < nelements; ++i)
    {
      ptr = or_pack_key_val_range (ptr, &key_val_array[i]);
    }

  return offset;
}

/* CBRD-27993: -1 for no key, else the slot count and, for a nonzero count, the offset of the saved slot values */
static char *
xts_process_memoize_key (char *ptr, const SQ_KEY * key)
{
  int offset;

  if (key == NULL)
    {
      return or_pack_int (ptr, -1);
    }

  ptr = or_pack_int (ptr, key->n_elements);
  if (key->n_elements == 0)
    {
      return ptr;
    }

  offset = xts_save_db_value_array (key->dbv_array, key->n_elements);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  return ptr;
}

static char *
xts_process_sq_cache (char *ptr, const SQ_CACHE * sq_cache)
{
  int offset, n_elements;

  if (sq_cache)
    {
      n_elements = sq_cache->sq_key_struct->n_elements;
      ptr = or_pack_int (ptr, n_elements);

      offset = xts_save_db_value_array (sq_cache->sq_key_struct->dbv_array, n_elements);
      if (offset == ER_FAILED)
	{
	  return NULL;
	}
      ptr = or_pack_int (ptr, offset);
    }
  else
    {
      n_elements = 0;
      ptr = or_pack_int (ptr, n_elements);

      offset = 0;
      ptr = or_pack_int (ptr, offset);
    }

  return ptr;
}

/*
 * xts_process_xasl_header () - Pack XASL node header in buffer.
 *
 * return      : buffer pointer after the packed XASL node header.
 * ptr (in)    : buffer pointer where XASL node header should be packed.
 * header (in) : XASL node header.
 */
static char *
xts_process_xasl_header (char *ptr, const XASL_NODE_HEADER header)
{
  if (ptr == NULL)
    {
      return NULL;
    }
  ASSERT_ALIGN (ptr, INT_ALIGNMENT);

  OR_PACK_XASL_NODE_HEADER (ptr, &header);
  return ptr;
};

static char *
xts_process_xasl_node (char *ptr, const XASL_NODE * xasl)
{
  int offset;
  int cnt, i;
  ACCESS_SPEC_TYPE *access_spec = NULL;

  assert (PTR_ALIGN (ptr, MAX_ALIGNMENT) == ptr);

  /* pack header first */
  ((XASL_NODE *) xasl)->header.id = xts_id_serial++;
  ptr = xts_process_xasl_header (ptr, xasl->header);

  ptr = or_pack_int (ptr, xasl->type);

  ptr = or_pack_int (ptr, xasl->flag);

  if (xasl->list_id == NULL)
    {
      ptr = or_pack_int (ptr, 0);
    }
  else
    {
      offset = xts_save_list_id (xasl->list_id);
      if (offset == ER_FAILED)
	{
	  return NULL;
	}
      ptr = or_pack_int (ptr, offset);
    }

  offset = xts_save_sort_list (xasl->after_iscan_list);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_sort_list (xasl->orderby_list);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_pred_expr (xasl->ordbynum_pred);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  /* CBRD-27583: its upper bounds' subtractions */
  ptr = xts_pack_orderbynum_bounds (ptr, xasl->ordbynum_pred);

  offset = xts_save_db_value (xasl->ordbynum_val);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_regu_variable (xasl->orderby_limit);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  ptr = or_pack_int (ptr, xasl->ordbynum_flag);

  offset = xts_save_regu_variable (xasl->limit_offset);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_regu_variable (xasl->limit_row_count);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);
  if (xasl->limit_row_count != NULL)
    {
      /* CBRD-27583: qexec_check_limit_clause runs the query only for a row count greater than an INT 0 */
      ptr = xts_pack_compare (ptr, xasl->limit_row_count->domain, &tp_Integer_domain);
      if (ptr == NULL)
	{
	  return NULL;
	}
    }

  offset = xts_save_val_list (xasl->single_tuple);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  ptr = or_pack_int (ptr, xasl->is_single_tuple);

  /* owning predicate-operand regu of an uncorrelated scalar subquery (NULL -> offset 0);
   * source-pointer dedup re-aliases it to the predicate regu on unpack. */
  offset = xts_save_regu_variable (xasl->precomp_owner_regu);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  /* enclosing query block sharing precomputed aptr subqueries (NULL -> offset 0);
   * visited-ptr dedup returns the parent's stream offset without recursion. */
  offset = xts_save_xasl_node (xasl->precomp_parent);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  ptr = or_pack_int (ptr, xasl->option);

  /* the node's scan whose data filter the list's program may read, as the server decides it
   * (qexec_set_expr_share_spec ()) */
  if (xasl->type == BUILDLIST_PROC)
    {
      xts_Outptr_share_spec = xasl_expr_share_spec (xasl);
    }
  offset = xts_save_outptr_list (xasl->outptr_list);
  xts_Outptr_share_spec = NULL;
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_outptr_list (xasl->ordby_post_outptr_list);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_regu_variable_list (xasl->ordby_post_regu_list);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_selupd_list (xasl->selected_upd_list);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  for (cnt = 0, access_spec = xasl->spec_list; access_spec; access_spec = access_spec->next, cnt++)
    ;				/* empty */
  ptr = or_pack_int (ptr, cnt);

  for (access_spec = xasl->spec_list; access_spec; access_spec = access_spec->next)
    {
      ptr = xts_process_access_spec_type (ptr, access_spec);
    }

  for (cnt = 0, access_spec = xasl->merge_spec; access_spec; access_spec = access_spec->next, cnt++)
    ;				/* empty */
  ptr = or_pack_int (ptr, cnt);

  for (access_spec = xasl->merge_spec; access_spec; access_spec = access_spec->next)
    {
      ptr = xts_process_access_spec_type (ptr, access_spec);
    }

  offset = xts_save_val_list (xasl->val_list);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_val_list (xasl->merge_val_list);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_xasl_node (xasl->aptr_list);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_xasl_node (xasl->bptr_list);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_xasl_node (xasl->dptr_list);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_pred_expr (xasl->during_join_pred);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_pred_expr (xasl->after_join_pred);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_pred_expr (xasl->if_pred);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_pred_expr (xasl->instnum_pred);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_db_value (xasl->instnum_val);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_db_value (xasl->save_instnum_val);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  ptr = or_pack_int (ptr, xasl->instnum_flag);

  offset = xts_save_xasl_node (xasl->fptr_list);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_xasl_node (xasl->scan_ptr);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_xasl_node (xasl->connect_by_ptr);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_db_value (xasl->level_val);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_regu_variable (xasl->level_regu);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_db_value (xasl->isleaf_val);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_regu_variable (xasl->isleaf_regu);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_db_value (xasl->iscycle_val);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_regu_variable (xasl->iscycle_regu);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  for (cnt = 0, access_spec = xasl->curr_spec; access_spec; access_spec = access_spec->next, cnt++)
    ;				/* empty */
  ptr = or_pack_int (ptr, cnt);

  for (access_spec = xasl->curr_spec; access_spec; access_spec = access_spec->next)
    {
      ptr = xts_process_access_spec_type (ptr, access_spec);
    }

  ptr = or_pack_int (ptr, (int) xasl->scan_op_type);

  ptr = or_pack_int (ptr, xasl->upd_del_class_cnt);

  ptr = or_pack_int (ptr, xasl->mvcc_reev_extra_cls_cnt);

  if (xasl->sub_xasl_id == NULL)
    {
      ptr = or_pack_int (ptr, 0);
    }
  else
    {
      offset = xts_save_sub_xasl_id (xasl->sub_xasl_id);
      if (offset == ER_FAILED)
	{
	  return NULL;
	}
      ptr = or_pack_int (ptr, offset);
    }

  ptr = or_pack_int (ptr, xasl->sub_host_var_count);

  for (i = 0; i < xasl->sub_host_var_count; i++)
    {
      ptr = or_pack_int (ptr, xasl->sub_host_var_index[i]);
    }

  /*
   * NOTE that the composite lock block is strictly a server side block
   * and is not packed.
   */

  switch (xasl->type)
    {
    case BUILDLIST_PROC:
      ptr = xts_process_buildlist_proc (ptr, &xasl->proc.buildlist);
      break;

    case BUILDVALUE_PROC:
      /* the node's scan whose data filter the operand program may read, as the server decides it
       * (qexec_set_expr_share_spec ()) */
      xts_Agg_share_spec = xasl_expr_share_spec (xasl);
      ptr = xts_process_buildvalue_proc (ptr, &xasl->proc.buildvalue);
      xts_Agg_share_spec = NULL;
      break;

    case MERGELIST_PROC:
      ptr = xts_process_mergelist_proc (ptr, &xasl->proc.mergelist);
      break;

    case HASHBUILD_PROC:
      ptr = xts_process_hashbuild_proc (ptr, &xasl->proc.hashbuild);
      break;

    case CONNECTBY_PROC:
      ptr = xts_process_connectby_proc (ptr, &xasl->proc.connect_by);
      break;

    case UPDATE_PROC:
      ptr = xts_process_update_proc (ptr, &xasl->proc.update);
      break;

    case DELETE_PROC:
      ptr = xts_process_delete_proc (ptr, &xasl->proc.delete_);
      break;

    case INSERT_PROC:
      ptr = xts_process_insert_proc (ptr, &xasl->proc.insert);
      break;

    case UNION_PROC:
    case DIFFERENCE_PROC:
    case INTERSECTION_PROC:
      ptr = xts_process_union_proc (ptr, &xasl->proc.union_);
      break;

    case OBJFETCH_PROC:
      ptr = xts_process_fetch_proc (ptr, &xasl->proc.fetch);
      break;

    case SCAN_PROC:
      break;

    case DO_PROC:
      break;

    case MERGE_PROC:
      ptr = xts_process_merge_proc (ptr, &xasl->proc.merge);
      break;

    case BUILD_SCHEMA_PROC:
      break;

    case CTE_PROC:
      ptr = xts_process_cte_proc (ptr, &xasl->proc.cte);
      break;

    default:
      xts_Xasl_errcode = ER_QPROC_INVALID_XASLNODE;
      return NULL;
    }

  if (ptr == NULL)
    {
      return NULL;
    }

  ptr = or_pack_int (ptr, (int) xasl->iscan_oid_order);

  if (xasl->query_alias)
    {
      offset = xts_save_string (xasl->query_alias);
    }
  else
    {
      offset = xts_save_string ("*** EMPTY QUERY ***");
    }
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_xasl_node (xasl->next);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  ptr = xts_process_sq_cache (ptr, xasl->sq_cache);
  if (ptr == NULL)
    {
      return NULL;
    }

  ptr = xts_process_memoize_key (ptr, xasl->memoize_key);
  if (ptr == NULL)
    {
      return NULL;
    }

  ptr = or_pack_int (ptr, xasl->parallelism);

  return ptr;
}

static char *
xts_process_filter_pred_node (char *ptr, const PRED_EXPR_WITH_CONTEXT * pred)
{
  int offset;

  offset = xts_save_pred_expr (pred->pred);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  ptr = or_pack_int (ptr, pred->num_attrs_pred);
  offset = xts_save_int_array (pred->attrids_pred, pred->num_attrs_pred);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_cache_attrinfo (pred->cache_pred);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  return ptr;
}

static char *
xts_process_func_pred (char *ptr, const FUNC_PRED * func_pred)
{
  int offset;

  offset = xts_save_regu_variable (func_pred->func_regu);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_cache_attrinfo (func_pred->cache_attrinfo);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  return ptr;
}

static char *
xts_process_cache_attrinfo (char *ptr)
{
  /*
   * We don't need to pack anything here, it is strictly a server side
   * structure.  Unfortunately, we must send something or else the ptrs
   * to this structure might conflict with a structure that might be
   * packed after it.  To avoid this we'll pack a single zero.
   */
  ptr = or_pack_int (ptr, 0);

  return ptr;
}

static char *
xts_process_union_proc (char *ptr, const UNION_PROC_NODE * union_proc)
{
  int offset;

  offset = xts_save_xasl_node (union_proc->left);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_xasl_node (union_proc->right);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  return ptr;
}

static char *
xts_process_fetch_proc (char *ptr, const FETCH_PROC_NODE * obj_set_fetch_proc)
{
  int offset;

  offset = xts_save_db_value (obj_set_fetch_proc->arg);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  ptr = or_pack_int (ptr, (int) obj_set_fetch_proc->fetch_res);

  offset = xts_save_pred_expr (obj_set_fetch_proc->set_pred);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  ptr = or_pack_int (ptr, (int) obj_set_fetch_proc->ql_flag);

  return ptr;
}

static char *
xts_process_buildlist_proc (char *ptr, const BUILDLIST_PROC_NODE * build_list_proc)
{
  int offset;

  /* ptr->output_columns not sent to server */

  offset = xts_save_xasl_node (build_list_proc->eptr_list);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_sort_list (build_list_proc->groupby_list);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_sort_list (build_list_proc->after_groupby_list);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  if (build_list_proc->push_list_id == NULL)
    {
      ptr = or_pack_int (ptr, 0);
    }
  else
    {
      offset = xts_save_list_id (build_list_proc->push_list_id);
      if (offset == ER_FAILED)
	{
	  return NULL;
	}
      ptr = or_pack_int (ptr, offset);
    }

  offset = xts_save_outptr_list (build_list_proc->g_outptr_list);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_regu_variable_list (build_list_proc->g_regu_list);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_val_list (build_list_proc->g_val_list);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_pred_expr (build_list_proc->g_having_pred);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_pred_expr (build_list_proc->g_grbynum_pred);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_db_value (build_list_proc->g_grbynum_val);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  ptr = or_pack_int (ptr, build_list_proc->g_hash_eligible);

  ptr = or_pack_int (ptr, build_list_proc->g_first_tuple);
  ptr = or_pack_int (ptr, build_list_proc->g_order_free);
  ptr = or_pack_int (ptr, build_list_proc->g_hkey_size);

  offset = xts_save_regu_variable_list (build_list_proc->g_hk_scan_regu_list);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_regu_variable_list (build_list_proc->g_hk_sort_regu_list);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_regu_variable_list (build_list_proc->g_scan_regu_list);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  ptr = or_pack_int (ptr, build_list_proc->g_func_count);
  ptr = or_pack_int (ptr, build_list_proc->g_grbynum_flag);
  ptr = or_pack_int (ptr, build_list_proc->g_with_rollup);

  offset = xts_save_aggregate_type (build_list_proc->g_agg_list);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_agg_prog_image (build_list_proc->g_agg_list, false, NULL);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_analytic_eval_type (build_list_proc->a_eval_list);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_regu_variable_list (build_list_proc->a_regu_list);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  /* CBRD-27583: the offset functions' conversions */
  ptr = xts_pack_analytic_offsets (ptr, build_list_proc);

  offset = xts_save_regu_variable_list (build_list_proc->a_scan_regu_list);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_outptr_list (build_list_proc->a_outptr_list);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_outptr_list (build_list_proc->a_outptr_list_ex);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_outptr_list (build_list_proc->a_outptr_list_interm);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_val_list (build_list_proc->a_val_list);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  return ptr;
}

static char *
xts_process_buildvalue_proc (char *ptr, const BUILDVALUE_PROC_NODE * build_value_proc)
{
  /* the node's scan, if any; not a list a nested node packs below */
  const ACCESS_SPEC_TYPE *share_spec = xts_Agg_share_spec;
  int offset;

  xts_Agg_share_spec = NULL;

  offset = xts_save_pred_expr (build_value_proc->having_pred);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_db_value (build_value_proc->grbynum_val);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_aggregate_type (build_value_proc->agg_list);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_agg_prog_image (build_value_proc->agg_list, true, share_spec);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_arith_type (build_value_proc->outarith_list);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  ptr = or_pack_int (ptr, build_value_proc->is_always_false);

  return ptr;
}

static char *
xts_process_mergelist_proc (char *ptr, const MERGELIST_PROC_NODE * merge_list_info)
{
  int offset;
  int cnt;
  ACCESS_SPEC_TYPE *access_spec = NULL;

  offset = xts_save_xasl_node (merge_list_info->outer_xasl);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  for (cnt = 0, access_spec = merge_list_info->outer_spec_list; access_spec; access_spec = access_spec->next, cnt++)
    ;				/* empty */
  ptr = or_pack_int (ptr, cnt);

  for (access_spec = merge_list_info->outer_spec_list; access_spec; access_spec = access_spec->next)
    {
      ptr = xts_process_access_spec_type (ptr, access_spec);
    }

  offset = xts_save_val_list (merge_list_info->outer_val_list);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_xasl_node (merge_list_info->inner_xasl);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  for (cnt = 0, access_spec = merge_list_info->inner_spec_list; access_spec; access_spec = access_spec->next, cnt++)
    ;				/* empty */
  ptr = or_pack_int (ptr, cnt);

  for (access_spec = merge_list_info->inner_spec_list; access_spec; access_spec = access_spec->next)
    {
      ptr = xts_process_access_spec_type (ptr, access_spec);
    }

  offset = xts_save_val_list (merge_list_info->inner_val_list);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  ptr = xts_process_ls_merge_info (ptr, &merge_list_info->ls_merge);
  if (ptr != NULL && merge_list_info->outer_xasl != NULL && merge_list_info->inner_xasl != NULL)
    {
      /* CBRD-27583: each merge column pair's comparison from the two lists' column domains */
      for (int k = 0; k < merge_list_info->ls_merge.ls_column_cnt && ptr != NULL; k++)
	{
	  ptr = xts_pack_compare (ptr, xts_join_key_domain (merge_list_info->outer_xasl,
							    merge_list_info->ls_merge.ls_outer_column[k],
							    merge_list_info->inner_xasl,
							    merge_list_info->ls_merge.ls_inner_column[k]),
				  xts_join_key_domain (merge_list_info->inner_xasl,
						       merge_list_info->ls_merge.ls_inner_column[k],
						       merge_list_info->outer_xasl,
						       merge_list_info->ls_merge.ls_outer_column[k]));
	}
    }
  return ptr;
}

/*
 * xts_process_hashbuild_proc () -
 *   return: The buffer pointer after the packed XASL node.
 *   ptr(in): The buffer pointer where the XASL node should be packed.
 *   node_p(in): The pointer to the XASL node that should be packed.
 */
static char *
xts_process_hashbuild_proc (char *ptr, const HASHBUILD_PROC_NODE * node_p)
{
  ptr = or_pack_int (ptr, node_p->key_cnt);
  ptr = or_pack_int (ptr, (int) node_p->join_type);
  ptr = or_pack_int (ptr, node_p->has_during_join_pred ? 1 : 0);
  ptr = or_pack_int (ptr, node_p->swapped ? 1 : 0);
  ptr = or_pack_int64 (ptr, (INT64) node_p->mem_limit);
  return ptr;
}

static char *
xts_process_cte_proc (char *ptr, const CTE_PROC_NODE * cte_proc)
{
  int offset;

  offset = xts_save_xasl_node (cte_proc->non_recursive_part);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_xasl_node (cte_proc->recursive_part);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  return ptr;
}

static char *
xts_process_ls_merge_info (char *ptr, const QFILE_LIST_MERGE_INFO * qfile_list_merge_info)
{
  int offset;

  ptr = or_pack_int (ptr, qfile_list_merge_info->join_type);

  ptr = or_pack_int (ptr, qfile_list_merge_info->single_fetch);

  ptr = or_pack_int (ptr, qfile_list_merge_info->ls_column_cnt);

  offset = xts_save_int_array (qfile_list_merge_info->ls_outer_column, qfile_list_merge_info->ls_column_cnt);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_int_array (qfile_list_merge_info->ls_outer_unique, qfile_list_merge_info->ls_column_cnt);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_int_array (qfile_list_merge_info->ls_inner_column, qfile_list_merge_info->ls_column_cnt);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_int_array (qfile_list_merge_info->ls_inner_unique, qfile_list_merge_info->ls_column_cnt);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  ptr = or_pack_int (ptr, qfile_list_merge_info->ls_pos_cnt);

  offset = xts_save_int_array (qfile_list_merge_info->ls_pos_list, qfile_list_merge_info->ls_pos_cnt);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_int_array (qfile_list_merge_info->ls_outer_inner_list, qfile_list_merge_info->ls_pos_cnt);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  return ptr;
}

static char *
xts_save_upddel_class_info (char *ptr, const UPDDEL_CLASS_INFO * upd_cls)
{
  int offset = 0, lob_ids_offset;
  int i;

  /* num_subclasses */
  ptr = or_pack_int (ptr, upd_cls->num_subclasses);

  /* class_oid */
  offset = xts_save_oid_array (upd_cls->class_oid, upd_cls->num_subclasses);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  /* class_hfid */
  offset = xts_save_hfid_array (upd_cls->class_hfid, upd_cls->num_subclasses);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  /* num_attrs */
  ptr = or_pack_int (ptr, upd_cls->num_attrs);

  /* att_id */
  offset = xts_save_int_array (upd_cls->att_id, upd_cls->num_attrs * upd_cls->num_subclasses);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);
  /* pruning info */
  ptr = or_pack_int (ptr, upd_cls->needs_pruning);
  /* has_uniques */
  ptr = or_pack_int (ptr, upd_cls->has_uniques);

  /* make sure num_lobfile_attrs and lobfile_attr_ids are both NULL or are both not NULL */
  assert ((upd_cls->num_lobfile_attrs && upd_cls->lobfile_attr_ids)
	  || (!upd_cls->num_lobfile_attrs && !upd_cls->lobfile_attr_ids));
  /* num_lobfile_attrs */
  offset = xts_save_int_array (upd_cls->num_lobfile_attrs, upd_cls->num_subclasses);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);
  /* lobfile_attr_ids */
  if (upd_cls->lobfile_attr_ids)
    {
      lob_ids_offset = xts_reserve_location_in_stream (upd_cls->num_subclasses * OR_INT_SIZE);
      if (lob_ids_offset == ER_FAILED)
	{
	  return NULL;
	}
      ptr = or_pack_int (ptr, lob_ids_offset);
      for (i = 0; i < upd_cls->num_subclasses; i++)
	{
	  offset = xts_save_int_array (upd_cls->lobfile_attr_ids[i], upd_cls->num_lobfile_attrs[i]);
	  if (offset == ER_FAILED)
	    {
	      return NULL;
	    }
	  /* xts_save_int_array () may realloc xts_Stream_buffer; locate the slot from the buffer start each time */
	  (void) or_pack_int (&xts_Stream_buffer[lob_ids_offset + i * OR_INT_SIZE], offset);
	}
    }
  else
    {
      ptr = or_pack_int (ptr, 0);
    }

  /* no of indexes in mvcc assignments extra classes */
  ptr = or_pack_int (ptr, upd_cls->num_extra_assign_reev);

  /* mvcc assignments extra classes */
  offset = xts_save_int_array (upd_cls->mvcc_extra_assign_reev, upd_cls->num_extra_assign_reev);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  return ptr;
}

static int
xts_save_upddel_class_info_array (const UPDDEL_CLASS_INFO * classes, int nelements)
{
  char *ptr = NULL, *buf = NULL;
  int idx, offset = ER_FAILED;
  int size = xts_sizeof_upddel_class_info (classes) * nelements;

  assert (nelements > 0);
  assert (size > 0);

  offset = xts_reserve_location_in_stream (size);
  if (offset == ER_FAILED)
    {
      offset = ER_FAILED;
      goto end;
    }

  ptr = buf = (char *) malloc (size);
  if (buf == NULL)
    {
      offset = ER_OUT_OF_VIRTUAL_MEMORY;
      goto end;
    }

  for (idx = 0; idx < nelements; idx++)
    {
      ptr = xts_save_upddel_class_info (ptr, &classes[idx]);
      if (ptr == NULL)
	{
	  offset = ER_FAILED;
	  goto end;
	}
    }
  memcpy (&xts_Stream_buffer[offset], buf, size);

end:
  if (buf != NULL)
    {
      free_and_init (buf);
    }

  return offset;
}

static char *
xts_save_update_assignment (char *ptr, const UPDATE_ASSIGNMENT * assign)
{
  int offset = 0;

  /* cls_idx */
  ptr = or_pack_int (ptr, assign->cls_idx);

  /* att_idx */
  ptr = or_pack_int (ptr, assign->att_idx);

  /* constant */
  if (assign->constant)
    {
      offset = xts_save_db_value (assign->constant);
      if (offset == ER_FAILED)
	{
	  return NULL;
	}
    }
  else
    {
      offset = 0;
    }
  ptr = or_pack_int (ptr, offset);

  /* regu_var */
  if (assign->regu_var)
    {
      offset = xts_save_regu_variable (assign->regu_var);
      if (offset == ER_FAILED)
	{
	  return NULL;
	}
    }
  else
    {
      offset = 0;
    }
  ptr = or_pack_int (ptr, offset);

  /* domain: the attribute's, with an object domain's class */
  ptr = or_pack_domain (ptr, assign->domain, 1, 0);

  return ptr;
}

static int
xts_save_update_assignment_array (const UPDATE_ASSIGNMENT * assigns, int nelements)
{
  char *ptr = NULL, *buf = NULL;
  int offset = ER_FAILED, idx;
  int size = 0;

  for (idx = 0; idx < nelements; idx++)
    {
      size += xts_sizeof_update_assignment (&assigns[idx]);
    }

  assert (nelements > 0);
  assert (size > 0);

  offset = xts_reserve_location_in_stream (size);
  if (offset == ER_FAILED)
    {
      offset = ER_FAILED;
      goto end;
    }

  ptr = buf = (char *) malloc (size);
  if (buf == NULL)
    {
      offset = ER_OUT_OF_VIRTUAL_MEMORY;
      goto end;
    }

  for (idx = 0; idx < nelements; idx++)
    {
      ptr = xts_save_update_assignment (ptr, &assigns[idx]);
      if (ptr == NULL)
	{
	  offset = ER_FAILED;
	  goto end;
	}
    }
  memcpy (&xts_Stream_buffer[offset], buf, size);

end:
  if (buf != NULL)
    {
      free_and_init (buf);
    }

  return offset;
}

static int
xts_save_packable_object (const cubpacking::packable_object & po)
{
  int offset, size, packed_length;
  char *ptr;

  offset = xts_get_offset_visited_ptr (&po);
  if (offset != ER_FAILED)
    {
      return offset;
    }

  packing_packer packer;
  cubmem::extensible_block eb;
  packer.set_buffer_and_pack_all (eb, po);

  packed_length = (int) packer.get_current_size ();
  size = OR_INT_SIZE + packed_length;

  offset = xts_reserve_location_in_stream (size);
  if (offset == ER_FAILED || xts_mark_ptr_visited (&po, offset) == ER_FAILED)
    {
      return ER_FAILED;
    }

  /* the length header holds only the packed data length; stx_build_pl_sig () reads it as the unpack range */
  ptr = &xts_Stream_buffer[offset];
  ptr = or_pack_int (ptr, packed_length);
  memcpy (ptr, eb.get_ptr (), packed_length);

  return offset;
}

static int
xts_save_odku_info (const ODKU_INFO * odku_info)
{
  int offset, return_offset;
  int size;
  char *ptr = NULL, *buf = NULL;

  if (odku_info == NULL)
    {
      return 0;
    }

  size = xts_sizeof_odku_info (odku_info);

  return_offset = xts_reserve_location_in_stream (size);
  if (return_offset == ER_FAILED)
    {
      return ER_FAILED;
    }

  ptr = buf = (char *) malloc (size);
  if (!buf)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (size_t) size);
      return ER_FAILED;
    }

  /* num_assigns */
  ptr = or_pack_int (ptr, odku_info->num_assigns);

  /* attr_ids */
  offset = xts_save_int_array (odku_info->attr_ids, odku_info->num_assigns);
  if (offset == ER_FAILED)
    {
      goto end;
    }
  ptr = or_pack_int (ptr, offset);

  /* assignments */
  offset = xts_save_update_assignment_array (odku_info->assignments, odku_info->num_assigns);
  if (offset == ER_FAILED)
    {
      goto end;
    }
  ptr = or_pack_int (ptr, offset);

  /* constraint predicate */
  if (odku_info->cons_pred)
    {
      offset = xts_save_pred_expr (odku_info->cons_pred);
      if (offset == ER_FAILED)
	{
	  goto end;
	}
    }
  else
    {
      offset = 0;
    }
  ptr = or_pack_int (ptr, offset);

  /* heap cache attr info */
  if (odku_info->attr_info)
    {
      offset = xts_save_cache_attrinfo (odku_info->attr_info);
      if (offset == ER_FAILED)
	{
	  goto end;
	}
    }
  else
    {
      offset = 0;
    }
  ptr = or_pack_int (ptr, offset);

  memcpy (&xts_Stream_buffer[return_offset], buf, size);
  offset = return_offset;

end:
  if (buf)
    {
      free_and_init (buf);
    }
  return offset;
}

static char *
xts_process_update_proc (char *ptr, const UPDATE_PROC_NODE * update_info)
{
  int offset;

  /* classes. A remote UPDATE + local subquery sink has no local class (num_classes == 0) and
   * xts_save_upddel_class_info_array asserts nelements > 0, so pack offset 0 directly -- the same shape the
   * DELETE sink packs, and stx_build_update_proc reads it back as NULL. */
  ptr = or_pack_int (ptr, update_info->num_classes);
  if (update_info->num_classes > 0)
    {
      offset = xts_save_upddel_class_info_array (update_info->classes, update_info->num_classes);
      if (offset == ER_FAILED)
	{
	  return NULL;
	}
    }
  else
    {
      offset = 0;
    }
  ptr = or_pack_int (ptr, offset);

  /* assigns. The sink builds the SET clause as text, so it leaves this array empty; like the class array
   * above, xts_save_update_assignment_array asserts nelements > 0, and the unpack reads offset 0 as NULL. */
  ptr = or_pack_int (ptr, update_info->num_assigns);
  if (update_info->num_assigns > 0)
    {
      offset = xts_save_update_assignment_array (update_info->assigns, update_info->num_assigns);
      if (offset == ER_FAILED)
	{
	  return NULL;
	}
    }
  else
    {
      offset = 0;
    }
  ptr = or_pack_int (ptr, offset);

  /* cons_pred */
  offset = xts_save_pred_expr (update_info->cons_pred);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  /* wait_msecs */
  ptr = or_pack_int (ptr, update_info->wait_msecs);

  /* no_logging */
  ptr = or_pack_int (ptr, update_info->no_logging);

  ptr = or_pack_int (ptr, update_info->no_supplemental_log);

  /* num_orderby_keys */
  ptr = or_pack_int (ptr, update_info->num_orderby_keys);

  /* num_assign_reev_classes */
  ptr = or_pack_int (ptr, update_info->num_assign_reev_classes);

  /* mvcc condition reevaluation data */
  ptr = or_pack_int (ptr, update_info->num_reev_classes);
  if (update_info->num_reev_classes)
    {
      offset = xts_save_int_array (update_info->mvcc_reev_classes, update_info->num_reev_classes);
      if (offset == ER_FAILED)
	{
	  return NULL;
	}
    }
  else
    {
      offset = 0;
    }
  ptr = or_pack_int (ptr, offset);

  /* remote UPDATE + local subquery sink fields */
  ptr = xts_process_remote_dml_sink (ptr, &update_info->sink);
  if (ptr == NULL)
    {
      return NULL;
    }

  offset = xts_save_string (update_info->remote_set_text);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  ptr = or_pack_int (ptr, update_info->remote_num_set_binds);

  return ptr;
}

/*
 * xts_process_remote_dml_sink () - pack the common DBLink remote push-sink fields (is_remote flag +
 *   url/user/pwd/table_name + the remote WHERE key column and operator + the USING INDEX clause), shared
 *   by the INSERT SELECT,
 *   DELETE and UPDATE local-subquery procs, and the MERGE local-source proc.
 *   return: advanced ptr, or NULL on failure
 */
static char *
xts_process_remote_dml_sink (char *ptr, const REMOTE_DML_SINK * sink)
{
  int offset;

  ptr = or_pack_int (ptr, (int) sink->is_remote);

  offset = xts_save_string (sink->url);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_string (sink->user);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_string (sink->pwd);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_string (sink->table_name);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_string (sink->remote_key_col);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_string (sink->remote_op);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_string (sink->remote_key_cast_type);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_string (sink->remote_using_index);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  return ptr;
}

static char *
xts_process_delete_proc (char *ptr, const DELETE_PROC_NODE * delete_info)
{
  int offset;

  ptr = or_pack_int (ptr, delete_info->num_classes);

  /* a remote DELETE + local subquery sink has no local classes (num_classes == 0); xts_save_upddel_class_info_array
   * asserts nelements > 0, so pack offset 0 directly (stx_build_delete_proc already treats num_classes == 0 as NULL). */
  if (delete_info->num_classes > 0)
    {
      offset = xts_save_upddel_class_info_array (delete_info->classes, delete_info->num_classes);
      if (offset == ER_FAILED)
	{
	  return NULL;
	}
    }
  else
    {
      offset = 0;
    }
  ptr = or_pack_int (ptr, offset);

  ptr = or_pack_int (ptr, delete_info->wait_msecs);

  ptr = or_pack_int (ptr, delete_info->no_logging);

  ptr = or_pack_int (ptr, delete_info->no_supplemental_log);

  /* mvcc condition reevaluation data */
  ptr = or_pack_int (ptr, delete_info->num_reev_classes);
  if (delete_info->num_reev_classes)
    {
      offset = xts_save_int_array (delete_info->mvcc_reev_classes, delete_info->num_reev_classes);
      if (offset == ER_FAILED)
	{
	  return NULL;
	}
    }
  else
    {
      offset = 0;
    }
  ptr = or_pack_int (ptr, offset);

  /* remote DELETE + local subquery sink fields */
  ptr = xts_process_remote_dml_sink (ptr, &delete_info->sink);
  if (ptr == NULL)
    {
      return NULL;
    }

  return ptr;
}

static char *
xts_process_insert_proc (char *ptr, const INSERT_PROC_NODE * insert_info)
{
  int offset, i;

  ptr = or_pack_oid (ptr, (OID *) (&insert_info->class_oid));

  ptr = or_pack_hfid (ptr, &insert_info->class_hfid);

  ptr = or_pack_int (ptr, insert_info->num_vals);

  ptr = or_pack_int (ptr, insert_info->num_default_expr);

  offset = xts_save_int_array (insert_info->att_id, insert_info->num_vals);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_pred_expr (insert_info->cons_pred);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  ptr = or_pack_int (ptr, insert_info->has_uniques);

  ptr = or_pack_int (ptr, insert_info->wait_msecs);

  ptr = or_pack_int (ptr, insert_info->no_logging);

  ptr = or_pack_int (ptr, insert_info->do_replace);

  ptr = or_pack_int (ptr, insert_info->pruning_type);

  offset = xts_save_odku_info (insert_info->odku);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  ptr = or_pack_int (ptr, insert_info->num_val_lists);

  for (i = 0; i < insert_info->num_val_lists; i++)
    {
      offset = xts_save_outptr_list (insert_info->valptr_lists[i]);
      if (offset == ER_FAILED)
	{
	  return NULL;
	}
      ptr = or_pack_int (ptr, offset);
    }

  offset = xts_save_db_value (insert_info->obj_oid);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  /* remote INSERT SELECT fields */
  ptr = xts_process_remote_dml_sink (ptr, &insert_info->sink);
  if (ptr == NULL)
    {
      return NULL;
    }

  ptr = or_pack_int (ptr, insert_info->remote_num_attrs);

  for (i = 0; i < insert_info->remote_num_attrs; i++)
    {
      offset = xts_save_string (insert_info->remote_attr_names[i]);
      if (offset == ER_FAILED)
	{
	  return NULL;
	}
      ptr = or_pack_int (ptr, offset);
    }

  ptr = or_pack_int (ptr, insert_info->remote_num_odku);
  ptr = or_pack_int (ptr, insert_info->remote_odku_val_start);
  ptr = or_pack_int (ptr, insert_info->remote_num_odku_bound);

  /* Column and value go out as a pair, so the two arrays cannot drift apart across the stream. */
  for (i = 0; i < insert_info->remote_num_odku; i++)
    {
      offset = xts_save_string (insert_info->remote_odku_cols[i]);
      if (offset == ER_FAILED)
	{
	  return NULL;
	}
      ptr = or_pack_int (ptr, offset);

      offset = xts_save_string (insert_info->remote_odku_exprs[i]);
      if (offset == ER_FAILED)
	{
	  return NULL;
	}
      ptr = or_pack_int (ptr, offset);
    }

  offset = xts_save_domain_array (insert_info->att_domains, insert_info->num_vals);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  ptr = or_pack_int (ptr, insert_info->num_default_slots);

  for (i = 0; i < insert_info->num_default_slots; i++)
    {
      ptr = or_pack_int (ptr, insert_info->default_slots[i].att_index);
      ptr = or_pack_int (ptr, (int) insert_info->default_slots[i].volatility);
      offset = xts_save_regu_variable (insert_info->default_slots[i].expr);
      if (offset == ER_FAILED)
	{
	  return NULL;
	}
      ptr = or_pack_int (ptr, offset);
      offset = xts_save_db_value (insert_info->default_slots[i].value);
      if (offset == ER_FAILED)
	{
	  return NULL;
	}
      ptr = or_pack_int (ptr, offset);
    }

  return ptr;
}

static char *
xts_process_merge_proc (char *ptr, const MERGE_PROC_NODE * merge_info)
{
  int offset, i;

  offset = xts_save_xasl_node (merge_info->update_xasl);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_xasl_node (merge_info->insert_xasl);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  ptr = or_pack_int (ptr, merge_info->has_delete);

  /* remote MERGE + local source sink fields */
  ptr = xts_process_remote_dml_sink (ptr, &merge_info->sink);
  if (ptr == NULL)
    {
      return NULL;
    }

  offset = xts_save_string (merge_info->remote_target_alias);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_string (merge_info->remote_source_alias);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_string (merge_info->remote_clause_text);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  /* A count is never negative, and a non-zero count comes with its arrays. A NULL cast array
   * would be read past below. A NULL int array would be sent as if absent, and unpacking takes
   * an absent array with a count for a broken stream. */
  if (merge_info->remote_num_binds < 0 || merge_info->remote_num_keys < 0
      || (merge_info->remote_num_binds > 0
	  && (merge_info->remote_bind_cast == NULL || merge_info->remote_bind_char_len == NULL))
      || (merge_info->remote_num_keys > 0 && merge_info->remote_key_pos == NULL))
    {
      assert (false);
      xts_Xasl_errcode = ER_QPROC_INVALID_XASLNODE;
      return NULL;
    }

  ptr = or_pack_int (ptr, merge_info->remote_num_binds);

  for (i = 0; i < merge_info->remote_num_binds; i++)
    {
      offset = xts_save_string (merge_info->remote_bind_cast[i]);
      if (offset == ER_FAILED)
	{
	  return NULL;
	}
      ptr = or_pack_int (ptr, offset);
    }

  offset = 0;
  if (merge_info->remote_num_binds > 0)
    {
      offset = xts_save_int_array (merge_info->remote_bind_char_len, merge_info->remote_num_binds);
      if (offset == ER_FAILED)
	{
	  return NULL;
	}
    }
  ptr = or_pack_int (ptr, offset);

  ptr = or_pack_int (ptr, merge_info->remote_num_keys);

  offset = 0;
  if (merge_info->remote_num_keys > 0)
    {
      offset = xts_save_int_array (merge_info->remote_key_pos, merge_info->remote_num_keys);
      if (offset == ER_FAILED)
	{
	  return NULL;
	}
    }
  ptr = or_pack_int (ptr, offset);

  return ptr;
}

static char *
xts_process_outptr_list (char *ptr, const OUTPTR_LIST * outptr_list)
{
  /* this list's node's scan, if any; not a list a nested node packs below */
  const ACCESS_SPEC_TYPE *share_spec = xts_Outptr_share_spec;
  int offset;

  xts_Outptr_share_spec = NULL;

  ptr = or_pack_int (ptr, outptr_list->valptr_cnt);

  offset = xts_save_regu_variable_list (outptr_list->valptrp);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_valptr_prog_image (outptr_list, share_spec);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  return ptr;
}

static char *
xts_process_selupd_list (char *ptr, const SELUPD_LIST * selupd_list)
{
  int offset;

  ptr = or_pack_oid (ptr, (OID *) (&selupd_list->class_oid));
  ptr = or_pack_hfid (ptr, &selupd_list->class_hfid);

  ptr = or_pack_int (ptr, selupd_list->select_list_size);

  ptr = or_pack_int (ptr, selupd_list->wait_msecs);

  offset = xts_save_regu_varlist_list (selupd_list->select_list);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_selupd_list (selupd_list->next);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  return ptr;
}

static char *
xts_process_pred_expr (char *ptr, const PRED_EXPR * pred_expr)
{
  int offset;

  ptr = or_pack_int (ptr, pred_expr->type);

  switch (pred_expr->type)
    {
    case T_PRED:
      ptr = xts_process_pred (ptr, &pred_expr->pe.m_pred);
      break;

    case T_EVAL_TERM:
      ptr = xts_process_eval_term (ptr, &pred_expr->pe.m_eval_term);
      break;

    case T_NOT_TERM:
      offset = xts_save_pred_expr (pred_expr->pe.m_not_term);
      if (offset == ER_FAILED)
	{
	  return NULL;
	}
      ptr = or_pack_int (ptr, offset);
      break;

    default:
      xts_Xasl_errcode = ER_QPROC_INVALID_XASLNODE;
      return NULL;
    }

  return ptr;
}

static char *
xts_process_pred (char *ptr, const PRED * pred)
{
  int offset;
  PRED_EXPR *rhs;

  offset = xts_save_pred_expr (pred->lhs);	/* lhs */
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  ptr = or_pack_int (ptr, pred->bool_op);	/* bool_op */

  rhs = pred->rhs;
  ptr = or_pack_int (ptr, rhs->type);	/* rhs-type */

  /* Traverse right-linear chains of AND/OR terms */
  while (rhs->type == T_PRED)
    {
      pred = &rhs->pe.m_pred;

      offset = xts_save_pred_expr (pred->lhs);	/* lhs */
      if (offset == ER_FAILED)
	{
	  return NULL;
	}
      ptr = or_pack_int (ptr, offset);

      ptr = or_pack_int (ptr, pred->bool_op);	/* bool_op */

      rhs = pred->rhs;
      ptr = or_pack_int (ptr, rhs->type);	/* rhs-type */
    }

  offset = xts_save_pred_expr (pred->rhs);	/* rhs */
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  return ptr;
}

static char *
xts_process_eval_term (char *ptr, const EVAL_TERM * eval_term)
{
  ptr = or_pack_int (ptr, eval_term->et_type);

  switch (eval_term->et_type)
    {
    case T_COMP_EVAL_TERM:
      ptr = xts_process_comp_eval_term (ptr, &eval_term->et.et_comp);
      break;

    case T_ALSM_EVAL_TERM:
      ptr = xts_process_alsm_eval_term (ptr, &eval_term->et.et_alsm);
      break;

    case T_LIKE_EVAL_TERM:
      ptr = xts_process_like_eval_term (ptr, &eval_term->et.et_like);
      break;

    case T_RLIKE_EVAL_TERM:
      ptr = xts_process_rlike_eval_term (ptr, &eval_term->et.et_rlike);
      break;

    default:
      xts_Xasl_errcode = ER_QPROC_INVALID_XASLNODE;
      return NULL;
    }

  return ptr;
}

static char *
xts_process_comp_eval_term (char *ptr, const COMP_EVAL_TERM * comp_eval_term)
{
  int offset;

  offset = xts_save_regu_variable (comp_eval_term->lhs);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_regu_variable (comp_eval_term->rhs);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  ptr = or_pack_int (ptr, comp_eval_term->rel_op);

  ptr = or_pack_int (ptr, comp_eval_term->type);

  if (!xts_Index_stream)
    {
      /* CBRD-27583: the comparison of the term's two values */
      ptr = xts_term_compares_values (comp_eval_term)
	? xts_pack_compare (ptr, comp_eval_term->lhs->domain, comp_eval_term->rhs->domain) : or_pack_int (ptr, 0);
      /* CBRD-27583: a partitioned class's pruning conversion of the value - 0 none, or 1 + the value's side and
       * the other side's domain */
      if (ptr != NULL)
	{
	  ptr = or_pack_int (ptr, comp_eval_term->prune_domain != NULL ? 1 + comp_eval_term->prune_side : 0);
	  if (comp_eval_term->prune_domain != NULL)
	    {
	      ptr = or_pack_domain (ptr, comp_eval_term->prune_domain, 0, 0);
	    }
	}
    }

  return ptr;
}

static char *
xts_process_alsm_eval_term (char *ptr, const ALSM_EVAL_TERM * alsm_eval_term)
{
  int offset;

  offset = xts_save_regu_variable (alsm_eval_term->elem);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_regu_variable (alsm_eval_term->elemset);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  ptr = or_pack_int (ptr, alsm_eval_term->eq_flag);

  ptr = or_pack_int (ptr, alsm_eval_term->rel_op);

  ptr = or_pack_int (ptr, alsm_eval_term->item_type);

  if (!xts_Index_stream)
    {
      /* CBRD-27583: what the item compares with - 0 none (the values), 1 one comparison, 2 a collection's
       * elements by the item key's row of the type pair comparison table */
      DOMAIN_COMPARE decided;
      DOMAIN_COMPARE_KEY item;
      const int kind = xts_decide_element_compare (alsm_eval_term, &decided, &item);
      if (kind == ER_FAILED)
	{
	  return NULL;
	}
      ptr = or_pack_int (ptr, kind);
      if (kind == 1)
	{
	  ptr = xts_pack_decided_compare (ptr, &decided);
	}
      else if (kind == 2)
	{
	  ptr = or_pack_int (ptr, item.type);
	  ptr = or_pack_int (ptr, item.codeset);
	  ptr = or_pack_int (ptr, item.collation);
	}
      /* CBRD-27583: a partitioned class's pruning conversion of the elements - 0 none, or 1 and the item's
       * domain and the elements' */
      ptr = or_pack_int (ptr, alsm_eval_term->prune_domain != NULL ? 1 : 0);
      if (alsm_eval_term->prune_domain != NULL)
	{
	  ptr = or_pack_domain (ptr, alsm_eval_term->prune_domain, 0, 0);
	  ptr = or_pack_domain (ptr, alsm_eval_term->prune_element, 0, 0);
	}
    }

  return ptr;
}

static char *
xts_process_like_eval_term (char *ptr, const LIKE_EVAL_TERM * like_eval_term)
{
  int offset;

  offset = xts_save_regu_variable (like_eval_term->src);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_regu_variable (like_eval_term->pattern);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_regu_variable (like_eval_term->esc_char);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  return ptr;
}

static char *
xts_process_rlike_eval_term (char *ptr, const RLIKE_EVAL_TERM * rlike_eval_term)
{
  int offset;

  offset = xts_save_regu_variable (rlike_eval_term->src);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_regu_variable (rlike_eval_term->pattern);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_regu_variable (rlike_eval_term->case_sensitive);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  return ptr;
}

static char *
xts_process_access_spec_type (char *ptr, const ACCESS_SPEC_TYPE * access_spec)
{
  int offset;

  if (ptr == NULL)
    {
      return NULL;
    }

  ptr = or_pack_int (ptr, access_spec->type);

  ptr = or_pack_int (ptr, access_spec->access);

  if (access_spec->access == ACCESS_METHOD_SEQUENTIAL || access_spec->access == ACCESS_METHOD_SEQUENTIAL_RECORD_INFO
      || access_spec->access == ACCESS_METHOD_SEQUENTIAL_PAGE_SCAN || access_spec->access == ACCESS_METHOD_JSON_TABLE)
    {
      ptr = or_pack_int (ptr, 0);
    }
  else
    {
      offset = xts_save_indx_info (access_spec->indexptr);
      if (offset == ER_FAILED)
	{
	  return NULL;
	}

      ptr = or_pack_int (ptr, offset);
    }

  offset = xts_save_pred_expr (access_spec->where_key);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_pred_expr (access_spec->where_pred);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_scan_pred_image (access_spec->where_pred);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_pred_expr (access_spec->where_range);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  switch (access_spec->type)
    {
    case TARGET_CLASS:
    case TARGET_CLASS_ATTR:
      ptr = xts_process_cls_spec_type (ptr, &ACCESS_SPEC_CLS_SPEC (access_spec));
      break;

    case TARGET_LIST:
      ptr = xts_process_list_spec_type (ptr, &ACCESS_SPEC_LIST_SPEC (access_spec));
      break;

    case TARGET_SHOWSTMT:
      ptr = xts_process_showstmt_spec_type (ptr, &ACCESS_SPEC_SHOWSTMT_SPEC (access_spec));
      break;

    case TARGET_REGUVAL_LIST:
      ptr = xts_process_rlist_spec_type (ptr, &ACCESS_SPEC_LIST_SPEC (access_spec));
      break;

    case TARGET_SET:
      ptr = xts_process_set_spec_type (ptr, &ACCESS_SPEC_SET_SPEC (access_spec));
      break;

    case TARGET_METHOD:
      ptr = xts_process_method_spec_type (ptr, &ACCESS_SPEC_METHOD_SPEC (access_spec));
      break;

    case TARGET_JSON_TABLE:
      ptr = xts_process (ptr, ACCESS_SPEC_JSON_TABLE_SPEC (access_spec));
      break;

    case TARGET_DBLINK:
      ptr = xts_process_dblink_spec_type (ptr, &ACCESS_SPEC_DBLINK_SPEC (access_spec));
      break;

    case TARGET_HASH_PROBE:
      ptr = xts_process_hash_probe_spec_type (ptr, &ACCESS_SPEC_HASH_PROBE_SPEC (access_spec));
      break;

    default:
      xts_Xasl_errcode = ER_QPROC_INVALID_XASLNODE;
      return NULL;
    }

  if (ptr == NULL)
    {
      return NULL;
    }

  /* ptr->s_id not sent to server */

  ptr = or_pack_int (ptr, access_spec->single_fetch);

  ptr = or_pack_int (ptr, access_spec->pruning_type);

  offset = xts_save_db_value (access_spec->s_dbval);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  ptr = or_pack_int (ptr, access_spec->flags);

  ptr = or_pack_int (ptr, access_spec->num_parallel_threads);

  return ptr;
}

static char *
xts_process_indx_info (char *ptr, const INDX_INFO * indx_info)
{
  int offset;

  ptr = or_pack_btid (ptr, &indx_info->btid);

  ptr = or_pack_int (ptr, indx_info->coverage);

  ptr = or_pack_int (ptr, indx_info->range_type);

  ptr = xts_process_key_info (ptr, &indx_info->key_info);

  ptr = or_pack_int (ptr, indx_info->orderby_desc);

  ptr = or_pack_int (ptr, indx_info->groupby_desc);

  ptr = or_pack_int (ptr, indx_info->use_desc_index);

  ptr = or_pack_int (ptr, indx_info->orderby_skip);

  ptr = or_pack_int (ptr, indx_info->groupby_skip);

  ptr = or_pack_int (ptr, indx_info->analytic_sort_cols);

  ptr = or_pack_int (ptr, indx_info->analytic_desc_cols);

  ptr = or_pack_int (ptr, indx_info->use_iss);

  ptr = or_pack_int (ptr, indx_info->ils_prefix_len);

  ptr = or_pack_int (ptr, indx_info->func_idx_col_id);

  ptr = or_pack_int (ptr, indx_info->num_key_attrs);

  offset = xts_save_int_array (indx_info->key_attr_ids, indx_info->num_key_attrs);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  ptr = or_pack_int (ptr, indx_info->key_prefix_length);

  /* the B-tree's key domain: the server matches it with the root header's, which keeps an OBJECT key as OBJECT (its
   * key values are OIDs) - so no OBJECT-to-OID packing here */
  ptr = or_pack_domain (ptr, indx_info->key_type, 0, 0);

  /* CBRD-27583: each key range's written key domains, after a mask of the ones it has */
  for (int i = 0; i < indx_info->key_info.key_cnt; i++)
    {
      const KEY_RANGE *range = &indx_info->key_info.key_ranges[i];
      ptr = or_pack_int (ptr, (range->key1_domain != NULL ? 1 : 0) | (range->key2_domain != NULL ? 2 : 0));
      if (range->key1_domain != NULL)
	{
	  ptr = or_pack_domain (ptr, range->key1_domain, 0, 0);
	}
      if (range->key2_domain != NULL)
	{
	  ptr = or_pack_domain (ptr, range->key2_domain, 0, 0);
	}
    }

  ptr = xts_pack_key_compares (ptr, indx_info);

  if (indx_info->cov_list_id == NULL)
    {
      ptr = or_pack_int (ptr, 0);
    }
  else
    {
      offset = xts_save_list_id (indx_info->cov_list_id);
      if (offset == ER_FAILED)
	{
	  return NULL;
	}
      ptr = or_pack_int (ptr, offset);
    }

  if (indx_info->use_iss)
    {
      ptr = or_pack_int (ptr, (int) indx_info->iss_range.range);

      offset = xts_save_regu_variable (indx_info->iss_range.key1);
      if (offset == ER_FAILED)
	{
	  return NULL;
	}
      ptr = or_pack_int (ptr, offset);

      /* Key 2 is ALWAYS NULL (see pt_create_iss_range(), so we do not stream it */

      offset = xts_save_pred_expr (indx_info->iss_seq_filter);
      if (offset == ER_FAILED)
	{
	  return NULL;
	}
      ptr = or_pack_int (ptr, offset);

      ptr = xts_pack_iss_bound (ptr, &indx_info->iss_bound);
      if (ptr == NULL)
	{
	  return NULL;
	}
    }
  else
    {
      ptr = or_pack_int (ptr, 0);	/* dummy indx_info->iss_range.range */
      ptr = or_pack_int (ptr, 0);	/* dummy offset of iss_range.key1 */
    }

  return ptr;
}

/*
 * xts_pack_iss_bound () - the bound of the column an index skip scan skips: its range, its keys and the domains they
 *			   are written with
 *   return: the stream after it, NULL on error
 *   ptr(in):
 *   bound(in):
 */
static char *
xts_pack_iss_bound (char *ptr, const KEY_RANGE * bound)
{
  int offset;

  ptr = or_pack_int (ptr, (int) bound->range);

  offset = xts_save_regu_variable (bound->key1);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_regu_variable (bound->key2);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  ptr = or_pack_int (ptr, (bound->key1_domain != NULL ? 1 : 0) | (bound->key2_domain != NULL ? 2 : 0));
  if (bound->key1_domain != NULL)
    {
      ptr = or_pack_domain (ptr, bound->key1_domain, 0, 0);
    }
  if (bound->key2_domain != NULL)
    {
      ptr = or_pack_domain (ptr, bound->key2_domain, 0, 0);
    }

  return ptr;
}

static char *
xts_process_key_info (char *ptr, const KEY_INFO * key_info)
{
  int offset;

  ptr = or_pack_int (ptr, key_info->key_cnt);

  if (key_info->key_cnt > 0)
    {
      offset = xts_save_key_range_array (key_info->key_ranges, key_info->key_cnt);
      if (offset == ER_FAILED)
	{
	  return NULL;
	}
      ptr = or_pack_int (ptr, offset);
    }
  else
    {
      ptr = or_pack_int (ptr, 0);
    }

  if (key_info->key_cnt > 0)
    {
      offset = xts_save_key_val_array (key_info->key_vals, key_info->key_cnt);
      if (offset == ER_FAILED)
	{
	  return NULL;
	}
      ptr = or_pack_int (ptr, offset);
    }
  else
    {
      ptr = or_pack_int (ptr, 0);
    }

  ptr = or_pack_int (ptr, key_info->is_constant);
  ptr = or_pack_int (ptr, key_info->key_limit_reset);

  offset = xts_save_regu_variable (key_info->key_limit_l);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_regu_variable (key_info->key_limit_u);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  return ptr;
}

static char *
xts_process_cls_spec_type (char *ptr, const CLS_SPEC_TYPE * cls_spec)
{
  int offset;

  ptr = or_pack_hfid (ptr, &cls_spec->hfid);

  ptr = or_pack_oid (ptr, (OID *) (&cls_spec->cls_oid));

  offset = xts_save_regu_variable_list (cls_spec->cls_regu_list_key);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_regu_variable_list (cls_spec->cls_regu_list_pred);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_regu_variable_list (cls_spec->cls_regu_list_rest);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_regu_variable_list (cls_spec->cls_regu_list_range);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_outptr_list (cls_spec->cls_output_val_list);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_regu_variable_list (cls_spec->cls_regu_val_list);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  ptr = or_pack_int (ptr, cls_spec->num_attrs_key);

  offset = xts_save_int_array (cls_spec->attrids_key, cls_spec->num_attrs_key);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_cache_attrinfo (cls_spec->cache_key);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  ptr = or_pack_int (ptr, cls_spec->num_attrs_pred);

  offset = xts_save_int_array (cls_spec->attrids_pred, cls_spec->num_attrs_pred);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_cache_attrinfo (cls_spec->cache_pred);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  ptr = or_pack_int (ptr, cls_spec->num_attrs_rest);

  offset = xts_save_int_array (cls_spec->attrids_rest, cls_spec->num_attrs_rest);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_cache_attrinfo (cls_spec->cache_rest);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  ptr = or_pack_int (ptr, cls_spec->schema_type);

  ptr = or_pack_int (ptr, cls_spec->num_attrs_reserved);

  offset = xts_save_db_value_array (cls_spec->cache_reserved, cls_spec->num_attrs_reserved);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_regu_variable_list (cls_spec->cls_regu_list_reserved);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  ptr = or_pack_int (ptr, cls_spec->num_attrs_range);

  offset = xts_save_int_array (cls_spec->attrids_range, cls_spec->num_attrs_range);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_cache_attrinfo (cls_spec->cache_range);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  return ptr;
}

static char *
xts_process_list_spec_type (char *ptr, const LIST_SPEC_TYPE * list_spec)
{
  int offset;

  offset = xts_save_xasl_node (list_spec->xasl_node);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_regu_variable_list (list_spec->list_regu_list_pred);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_regu_variable_list (list_spec->list_regu_list_rest);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_regu_variable_list (list_spec->list_regu_list_build);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_regu_variable_list (list_spec->list_regu_list_probe);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  ptr = or_pack_int (ptr, list_spec->hash_list_scan_yn);

  return ptr;
}

static char *
xts_process_showstmt_spec_type (char *ptr, const SHOWSTMT_SPEC_TYPE * showstmt_spec)
{
  int offset;

  ptr = or_pack_int (ptr, showstmt_spec->show_type);

  offset = xts_save_regu_variable_list (showstmt_spec->arg_list);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  return ptr;
}

static char *
xts_process_rlist_spec_type (char *ptr, const LIST_SPEC_TYPE * list_spec)
{
  /* here, currently empty implementation, actually, it can do some extra info save. */
  return ptr;
}

static char *
xts_process_set_spec_type (char *ptr, const SET_SPEC_TYPE * set_spec)
{
  int offset;

  offset = xts_save_regu_variable (set_spec->set_ptr);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_regu_variable_list (set_spec->set_regu_list);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  return ptr;
}

static char *
xts_process_json_table_column_behavior (char *ptr, const json_table_column_behavior * behavior)
{
  ptr = or_pack_int (ptr, behavior->m_behavior);

  if (behavior->m_behavior == JSON_TABLE_DEFAULT_VALUE)
    {
      ptr = xts_process_db_value (ptr, behavior->m_default_value);
    }

  return ptr;
}

static char *
xts_process (char *ptr, const json_table_column & jtc)
{
  int offset;
  char *start_ptr = ptr;

  // save json function
  ptr = or_pack_int (ptr, jtc.m_function);

  // save output db_value pointer
  offset = xts_save_db_value (jtc.m_output_value_pointer);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  if (jtc.m_function == JSON_TABLE_ORDINALITY)
    {
      // nothing else required
      xts_debug_check (jtc, start_ptr, ptr);
      return ptr;
    }

  // save domain
  ptr = or_pack_domain (ptr, jtc.m_domain, 0, 0);

  // save path
  assert (jtc.m_path != NULL);
  offset = xts_save_string (jtc.m_path);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  // save column_name
  assert (jtc.m_column_name != NULL);
  offset = xts_save_string (jtc.m_column_name);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  if (jtc.m_function == JSON_TABLE_EXISTS)
    {
      xts_debug_check (jtc, start_ptr, ptr);
      return ptr;
    }

  // save on_error_behavior
  ptr = xts_process_json_table_column_behavior (ptr, &jtc.m_on_error);
  ptr = xts_process_json_table_column_behavior (ptr, &jtc.m_on_empty);

  xts_debug_check (jtc, start_ptr, ptr);

  return ptr;
}

static char *
xts_process (char *ptr, const json_table_node & jtn)
{
  int offset;
  char *start_ptr = ptr;

  // save string
  offset = xts_save_string (jtn.m_path);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  // save m_output_columns
  ptr = or_pack_int (ptr, (int) jtn.m_output_columns_size);
  for (size_t i = 0; i < jtn.m_output_columns_size; ++i)
    {
      ptr = xts_process (ptr, jtn.m_output_columns[i]);
    }

  // save nested nodes
  ptr = or_pack_int (ptr, (int) jtn.m_nested_nodes_size);
  for (size_t i = 0; i < jtn.m_nested_nodes_size; ++i)
    {
      ptr = xts_process (ptr, jtn.m_nested_nodes[i]);
    }

  ptr = or_pack_int (ptr, (int) jtn.m_id);

  ptr = or_pack_int (ptr, (int) jtn.m_is_iterable_node);

  xts_debug_check (jtn, start_ptr, ptr);

  return ptr;
}

static char *
xts_process (char *ptr, const json_table_spec_node & json_table_spec)
{
  int offset;
  char *start_ptr = ptr;

  ptr = or_pack_int (ptr, (int) json_table_spec.m_node_count);

  offset = xts_save_regu_variable (json_table_spec.m_json_reguvar);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  ptr = xts_process (ptr, *json_table_spec.m_root_node);

  xts_debug_check (json_table_spec, start_ptr, ptr);

  return ptr;
}

static char *
xts_process_method_spec_type (char *ptr, const METHOD_SPEC_TYPE * method_spec)
{
  int offset;

  offset = xts_save_xasl_node (method_spec->xasl_node);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_regu_variable_list (method_spec->method_regu_list);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_packable_object (*(method_spec->sig_array));
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  return ptr;
}

static char *
xts_process_dblink_spec_type (char *ptr, const DBLINK_SPEC_TYPE * dblink_spec)
{
  int offset;

  offset = xts_save_regu_variable_list (dblink_spec->dblink_regu_list_pred);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_regu_variable_list (dblink_spec->dblink_regu_list_rest);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  ptr = or_pack_int (ptr, dblink_spec->corr_key_count);

  offset = xts_save_regu_variable_list (dblink_spec->corr_key_regu_list);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  ptr = or_pack_int (ptr, dblink_spec->host_var_count);
  if (dblink_spec->host_var_count > 0)
    {
      offset = xts_save_int_array (dblink_spec->host_var_index, dblink_spec->host_var_count);
      if (offset == ER_FAILED)
	{
	  return NULL;
	}
      ptr = or_pack_int (ptr, offset);
    }

  offset = xts_save_string (dblink_spec->conn_url);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_string (dblink_spec->conn_user);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_string (dblink_spec->conn_password);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_string (dblink_spec->conn_sql);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  return ptr;
}

static char *
xts_process_hash_probe_spec_type (char *ptr, const HASH_PROBE_SPEC_TYPE * spec)
{
  int offset;

  offset = xts_save_xasl_node (spec->build_xasl);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  ptr = or_pack_int (ptr, (int) spec->join_type);
  ptr = or_pack_int (ptr, spec->swapped ? 1 : 0);
  ptr = or_pack_int (ptr, spec->key_cnt);

  offset = xts_save_regu_variable_list (spec->probe_key_list);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  ptr = or_pack_int (ptr, spec->build_val_cnt);
  for (int i = 0; i < spec->build_val_cnt; i++)
    {
      ptr = or_pack_int (ptr, spec->build_val_pos[i]);
    }

  return xts_pack_hash_probe_keys (ptr, spec);
}

static char *
xts_process_list_id (char *ptr, const QFILE_LIST_ID * list_id)
{
  /* is from client to server */
  assert_release (list_id->type_list.type_cnt == 0);
  assert_release (list_id->type_list.domp == NULL);

  return or_pack_listid (ptr, (void *) list_id);
}

static char *
xts_process_val_list (char *ptr, const VAL_LIST * val_list)
{
  int offset;
  int i;
  QPROC_DB_VALUE_LIST p;

  ptr = or_pack_int (ptr, val_list->val_cnt);

  for (i = 0, p = val_list->valp; i < val_list->val_cnt; i++, p = p->next)
    {
      offset = xts_save_db_value (p->val);
      if (offset == ER_FAILED)
	{
	  return NULL;
	}

      ptr = or_pack_int (ptr, offset);
      /* !OID_ISNULL(&p->dom->class_oid) need? */
      ptr = OR_PACK_DOMAIN_OBJECT_TO_OID (ptr, p->dom, 0, 0);
    }

  return ptr;
}

/* CBRD-27583: whether a regu's value is converted from the domain it is read in (original_domain) into domain */
static bool
xts_regu_converts (const REGU_VARIABLE * regu_var)
{
  assert (regu_var->original_domain == NULL || regu_var->domain != NULL);
  return regu_var->original_domain != NULL && regu_var->original_domain != regu_var->domain;
}

static char *
xts_process_regu_variable (char *ptr, const REGU_VARIABLE * regu_var)
{
  int offset;

  /* the type, then the domain: a regu value list is a container of values, not a value, and carries none */
  ptr = or_pack_int (ptr, regu_var->type);
  assert ((regu_var->type == TYPE_REGU_VAR_LIST) == (regu_var->domain == NULL));
  if (regu_var->type != TYPE_REGU_VAR_LIST)
    {
      ptr = OR_PACK_DOMAIN_OBJECT_TO_OID (ptr, regu_var->domain, 0, 0);
    }

  /* CBRD-27583: a value its consumer wants in another domain carries the domain it is read in and the mode */
  ptr = or_pack_int (ptr, xts_regu_converts (regu_var));
  if (xts_regu_converts (regu_var))
    {
      ptr = OR_PACK_DOMAIN_OBJECT_TO_OID (ptr, regu_var->original_domain, 0, 0);
      ptr = or_pack_int (ptr, regu_var->conv_mode);
    }

  assert (!REGU_VARIABLE_IS_FLAGED (regu_var, REGU_VARIABLE_FETCH_ALL_CONST));
  assert (!REGU_VARIABLE_IS_FLAGED (regu_var, REGU_VARIABLE_FETCH_NOT_CONST));
  assert (!REGU_VARIABLE_IS_FLAGED (regu_var, REGU_VARIABLE_INFER_COLLATION));
  ptr = or_pack_int (ptr, regu_var->flags);

  offset = xts_save_db_value (regu_var->vfetch_to);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_xasl_node (regu_var->xasl);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  ptr = xts_pack_regu_variable_value (ptr, regu_var);

  return ptr;
}

static char *
xts_pack_regu_variable_value (char *ptr, const REGU_VARIABLE * regu_var)
{
  int offset;

  assert (ptr != NULL && regu_var != NULL);

  switch (regu_var->type)
    {
    case TYPE_REGU_VAR_LIST:
      ptr = xts_process_regu_variable_list (ptr, regu_var->value.regu_var_list);
      if (ptr == NULL)
	{
	  return NULL;
	}
      break;

    case TYPE_REGUVAL_LIST:
      ptr = xts_process_regu_value_list (ptr, regu_var->value.reguval_list);
      if (ptr == NULL)
	{
	  return NULL;
	}
      break;

    case TYPE_DBVAL:
      ptr = xts_process_db_value (ptr, &regu_var->value.dbval);
      if (ptr == NULL)
	{
	  return NULL;
	}
      break;

    case TYPE_CONSTANT:
    case TYPE_ORDERBY_NUM:
      offset = xts_save_db_value (regu_var->value.dbvalptr);
      if (offset == ER_FAILED)
	{
	  return NULL;
	}
      ptr = or_pack_int (ptr, offset);
      break;

    case TYPE_INARITH:
    case TYPE_OUTARITH:
      offset = xts_save_arith_type (regu_var->value.arithptr);
      if (offset == ER_FAILED)
	{
	  return NULL;
	}
      ptr = or_pack_int (ptr, offset);
      break;

    case TYPE_SP:
      xts_Has_sp_call = true;
      offset = xts_save_sp_type (regu_var->value.sp_ptr);
      if (offset == ER_FAILED)
	{
	  return NULL;
	}
      ptr = or_pack_int (ptr, offset);
      break;

    case TYPE_FUNC:
      offset = xts_save_function_type (regu_var->value.funcp);
      if (offset == ER_FAILED)
	{
	  return NULL;
	}
      ptr = or_pack_int (ptr, offset);
      break;

    case TYPE_ATTR_ID:
    case TYPE_SHARED_ATTR_ID:
    case TYPE_CLASS_ATTR_ID:
      ptr = xts_process_attr_descr (ptr, &regu_var->value.attr_descr);
      if (ptr == NULL)
	{
	  return NULL;
	}
      break;

    case TYPE_LIST_ID:
      offset = xts_save_srlist_id (regu_var->value.srlist_id);
      if (offset == ER_FAILED)
	{
	  return NULL;
	}
      ptr = or_pack_int (ptr, offset);
      break;

    case TYPE_POSITION:
      ptr = xts_process_pos_descr (ptr, &regu_var->value.pos_descr);
      if (ptr == NULL)
	{
	  return NULL;
	}
      break;

    case TYPE_POS_VALUE:
      ptr = or_pack_int (ptr, regu_var->value.val_pos);
      break;

    case TYPE_OID:
    case TYPE_CLASSOID:
      break;

    default:
      xts_Xasl_errcode = ER_QPROC_INVALID_XASLNODE;
      return NULL;
    }

  return ptr;
}

static char *
xts_process_attr_descr (char *ptr, const ATTR_DESCR * attr_descr)
{
  int offset;

  ptr = or_pack_int (ptr, attr_descr->id);

  ptr = or_pack_int (ptr, attr_descr->type);

  offset = xts_save_cache_attrinfo (attr_descr->cache_attrinfo);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  return ptr;
}

static char *
xts_process_pos_descr (char *ptr, const QFILE_TUPLE_VALUE_POSITION * position_descr)
{
  ptr = or_pack_int (ptr, position_descr->pos_no);
  ptr = OR_PACK_DOMAIN_OBJECT_TO_OID (ptr, position_descr->dom, 0, 0);

  return ptr;
}

static char *
xts_process_db_value (char *ptr, const DB_VALUE * value)
{
  ptr = or_pack_db_value (ptr, (DB_VALUE *) value);
  pr_clear_compressed_string ((DB_VALUE *) value);

  return ptr;
}

static char *
xts_process_arith_type (char *ptr, const ARITH_TYPE * arith)
{
  int offset;

  ptr = OR_PACK_DOMAIN_OBJECT_TO_OID (ptr, arith->domain, 0, 0);

  offset = xts_save_db_value (arith->value);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  ptr = or_pack_int (ptr, arith->opcode);

  offset = xts_save_regu_variable (arith->leftptr);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_regu_variable (arith->rightptr);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_regu_variable (arith->thirdptr);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  ptr = or_pack_int (ptr, arith->misc_operand);
  ptr = or_pack_int (ptr, arith->fails);

  if (arith->opcode == T_CASE || arith->opcode == T_DECODE || arith->opcode == T_PREDICATE || arith->opcode == T_IF)
    {
      offset = xts_save_pred_expr (arith->pred);
      if (offset == ER_FAILED)
	{
	  return NULL;
	}
      ptr = or_pack_int (ptr, offset);
    }

  if (!xts_Index_stream && (arith->opcode == T_FIELD || arith->opcode == T_NULLIF || arith->opcode == T_LEAST
			    || arith->opcode == T_GREATEST))
    {
      /* CBRD-27583: the comparisons FIELD, NULLIF, LEAST and GREATEST make - FIELD its third operand (the
       * innermost node's, REGU_VARIABLE_FIELD_COMPARE) with the left and the right, the others their two operands */
      const bool field = arith->opcode == T_FIELD;
      const REGU_VARIABLE *const sides[2][2] = {
	{field ? arith->thirdptr : arith->leftptr, field ? arith->leftptr : arith->rightptr},
	{arith->thirdptr, arith->rightptr}
      };
      for (int k = 0; k < (field ? 2 : 1) && ptr != NULL; k++)
	{
	  ptr = xts_pack_compare (ptr, sides[k][0] != NULL ? sides[k][0]->domain : NULL,
				  sides[k][1] != NULL ? sides[k][1]->domain : NULL);
	}
    }

  if (!xts_Index_stream && arith_decides_arith (arith))
    {
      /* CBRD-27583: what the operator makes of its operands */
      ptr = or_pack_int (ptr, xts_arith_decided (arith));
    }

  return ptr;
}

static char *
xts_process_aggregate_type (char *ptr, const AGGREGATE_TYPE * aggregate)
{
  int offset;

  ptr = OR_PACK_DOMAIN_OBJECT_TO_OID (ptr, aggregate->domain, 0, 0);

  offset = xts_save_db_value (aggregate->accumulator.value);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_db_value (aggregate->accumulator.value2);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  ptr = or_pack_int64 (ptr, aggregate->accumulator.curr_cnt);

  offset = xts_save_aggregate_type (aggregate->next);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  ptr = or_pack_int (ptr, aggregate->function);

  ptr = or_pack_int (ptr, aggregate->option);

  ptr = or_pack_int (ptr, (int) aggregate->opr_dbtype);

  ptr = xts_process_regu_variable_list (ptr, aggregate->operands);
  if (ptr == NULL)
    {
      return NULL;
    }

  if (aggregate->list_id == NULL)
    {
      ptr = or_pack_int (ptr, 0);
    }
  else
    {
      offset = xts_save_list_id (aggregate->list_id);
      if (offset == ER_FAILED)
	{
	  return NULL;
	}
      ptr = or_pack_int (ptr, offset);
    }

  ptr = or_pack_btid (ptr, (BTID *) (&aggregate->btid));
  if (ptr == NULL)
    {
      return NULL;
    }

  offset = xts_save_sort_list (aggregate->sort_list);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  if (aggregate->function == PT_PERCENTILE_CONT || aggregate->function == PT_PERCENTILE_DISC)
    {
      /* percentile_reguvar */
      offset = xts_save_regu_variable (aggregate->info.percentile.percentile_reguvar);
      if (offset == ER_FAILED)
	{
	  return NULL;
	}

      ptr = or_pack_int (ptr, offset);
    }

  int flagint = 0;
  flagint |= (aggregate->flag.agg_optimized ? 1 : 0) << 0;
  flagint |= (aggregate->flag.min_max_optimized ? 1 : 0) << 1;
  flagint |= (aggregate->flag.part_key_descending ? 1 : 0) << 2;
  flagint |= (aggregate->flag.dummy ? 1 : 0) << 3;

  ptr = or_pack_int (ptr, flagint);
  ptr = or_pack_int (ptr, offset);

  /* CBRD-27583: the accumulator's plan */
  DOMAIN_ACCUMULATOR_PLAN plan;
  xts_plan_aggregate (aggregate, &plan);
  return xts_pack_accumulator_plan (ptr, &plan);
}

static char *
xts_process_function_type (char *ptr, const FUNCTION_TYPE * function)
{
  int offset;

  offset = xts_save_db_value (function->value);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  ptr = or_pack_int (ptr, function->ftype);

  offset = xts_save_regu_variable_list (function->operand);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  return ptr;
}

static char *
xts_process_analytic_type (char *ptr, const ANALYTIC_TYPE * analytic)
{
  int offset;

  ptr = OR_PACK_DOMAIN_OBJECT_TO_OID (ptr, analytic->domain, 0, 0);

  offset = xts_save_db_value (analytic->value);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_db_value (analytic->value2);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_db_value (analytic->out_value);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  ptr = or_pack_int (ptr, analytic->offset_idx);

  ptr = or_pack_int (ptr, analytic->default_idx);

  offset = xts_save_analytic_type (analytic->next);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  ptr = or_pack_int (ptr, analytic->function);

  ptr = or_pack_int (ptr, analytic->option);

  ptr = or_pack_int (ptr, (int) analytic->opr_dbtype);

  ptr = xts_process_regu_variable (ptr, &analytic->operand);
  if (ptr == NULL)
    {
      return NULL;
    }

  if (analytic->list_id == NULL)
    {
      ptr = or_pack_int (ptr, 0);
    }
  else
    {
      offset = xts_save_list_id (analytic->list_id);
      if (offset == ER_FAILED)
	{
	  return NULL;
	}
      ptr = or_pack_int (ptr, offset);
    }

  ptr = or_pack_int (ptr, analytic->sort_prefix_size);

  ptr = or_pack_int (ptr, analytic->sort_list_size);

  ptr = or_pack_int (ptr, analytic->flag);

  ptr = or_pack_int (ptr, analytic->from_last);

  ptr = or_pack_int (ptr, analytic->ignore_nulls);

  ptr = or_pack_int (ptr, analytic->is_const_operand);

  if (analytic->function == PT_PERCENTILE_CONT || analytic->function == PT_PERCENTILE_DISC)
    {
      offset = xts_save_regu_variable (analytic->info.percentile.percentile_reguvar);
      if (offset == ER_FAILED)
	{
	  return NULL;
	}

      ptr = or_pack_int (ptr, offset);
    }

  /* CBRD-27583: the accumulator's plan */
  DOMAIN_ACCUMULATOR_PLAN plan;
  xts_plan_analytic (analytic, &plan);
  return xts_pack_accumulator_plan (ptr, &plan);
}

static char *
xts_process_sp_type (char *ptr, const SP_TYPE * sp)
{
  int offset;

  offset = xts_save_db_value (sp->value);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_regu_variable_list (sp->args);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_packable_object (*sp->sig);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  ptr = or_pack_int (ptr, sp->num_default_args);

  return ptr;
}

static char *
xts_process_analytic_eval_type (char *ptr, const ANALYTIC_EVAL_TYPE * analytic_eval)
{
  int offset;

  offset = xts_save_analytic_type (analytic_eval->head);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_sort_list (analytic_eval->sort_list);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_analytic_eval_type (analytic_eval->next);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  ptr = or_pack_int (ptr, analytic_eval->sort_list_size);

  return ptr;
}

static char *
xts_process_srlist_id (char *ptr, const QFILE_SORTED_LIST_ID * sort_list_id)
{
  int offset;

  ptr = or_pack_int (ptr, sort_list_id->sorted);

  offset = xts_save_list_id (sort_list_id->list_id);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  return ptr;
}

static char *
xts_process_sort_list (char *ptr, const SORT_LIST * sort_list)
{
  int offset;

  offset = xts_save_sort_list (sort_list->next);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  ptr = xts_process_pos_descr (ptr, &sort_list->pos_descr);
  if (ptr == NULL)
    {
      return NULL;
    }

  ptr = or_pack_int (ptr, sort_list->s_order);
  ptr = or_pack_int (ptr, sort_list->s_nulls);

  /* others (not sent to server) */

  return ptr;
}

static char *
xts_process_connectby_proc (char *ptr, const CONNECTBY_PROC_NODE * connectby_proc)
{
  int offset;

  offset = xts_save_pred_expr (connectby_proc->start_with_pred);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_pred_expr (connectby_proc->after_connect_by_pred);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_list_id (connectby_proc->input_list_id);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_list_id (connectby_proc->start_with_list_id);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_regu_variable_list (connectby_proc->regu_list_pred);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_regu_variable_list (connectby_proc->regu_list_rest);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_val_list (connectby_proc->prior_val_list);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_outptr_list (connectby_proc->prior_outptr_list);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_regu_variable_list (connectby_proc->prior_regu_list_pred);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_regu_variable_list (connectby_proc->prior_regu_list_rest);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_regu_variable_list (connectby_proc->after_cb_regu_list_pred);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  offset = xts_save_regu_variable_list (connectby_proc->after_cb_regu_list_rest);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  ptr = or_pack_int (ptr, (int) connectby_proc->single_table_opt);

  return ptr;
}

/*
 * xts_process_regu_value_list () -
 *   return:
 *   ptr(in)                    :
 *   regu_value_list(int)        :
 */
static char *
xts_process_regu_value_list (char *ptr, const REGU_VALUE_LIST * regu_value_list)
{
  REGU_VALUE_ITEM *regu_value_item;
  REGU_DATATYPE type;

  assert (regu_value_list != NULL);

  ptr = or_pack_int (ptr, regu_value_list->count);
  for (regu_value_item = regu_value_list->regu_list; regu_value_item; regu_value_item = regu_value_item->next)
    {
      type = regu_value_item->value->type;
      if (type != TYPE_DBVAL && type != TYPE_INARITH && type != TYPE_POS_VALUE)
	{
	  xts_Xasl_errcode = ER_QPROC_INVALID_XASLNODE;
	  return NULL;
	}
      ptr = or_pack_int (ptr, type);

      ptr = xts_pack_regu_variable_value (ptr, regu_value_item->value);
      if (ptr == NULL)
	{
	  return NULL;
	}
    }

  return ptr;
}

/*
 * xts_sizeof_xasl_node () -
 *   return:
 *   xasl(in)    :
 */
static int
xts_sizeof_xasl_node (const XASL_NODE * xasl)
{
  int size = 0;
  int tmp_size = 0;
  ACCESS_SPEC_TYPE *access_spec = NULL;

  size += (XASL_NODE_HEADER_SIZE	/* header */
	   + OR_INT_SIZE	/* type */
	   + OR_INT_SIZE	/* flag */
	   + PTR_SIZE		/* list_id */
	   + PTR_SIZE		/* after_iscan_list */
	   + PTR_SIZE		/* orderby_list */
	   + PTR_SIZE		/* ordbynum_pred */
	   + PTR_SIZE		/* ordbynum_val */
	   + PTR_SIZE		/* orderby_limit */
	   + OR_INT_SIZE	/* ordbynum_flag */
	   + PTR_SIZE		/* single_tuple */
	   + OR_INT_SIZE	/* is_single_tuple */
	   + OR_INT_SIZE	/* option */
	   + PTR_SIZE		/* outptr_list */
	   + PTR_SIZE		/* ordby_post_outptr_list */
	   + PTR_SIZE		/* ordby_post_regu_list */
	   + PTR_SIZE		/* selected_upd_list */
	   + PTR_SIZE		/* val_list */
	   + PTR_SIZE		/* merge_val_list */
	   + PTR_SIZE		/* aptr_list */
	   + PTR_SIZE		/* bptr_list */
	   + PTR_SIZE		/* dptr_list */
	   + PTR_SIZE		/* during_join_pred */
	   + PTR_SIZE		/* after_join_pred */
	   + PTR_SIZE		/* if_pred */
	   + PTR_SIZE		/* instnum_pred */
	   + PTR_SIZE		/* instnum_val */
	   + PTR_SIZE		/* save_instnum_val */
	   + OR_INT_SIZE	/* instnum_flag */
	   + PTR_SIZE		/* limit_offset */
	   + PTR_SIZE		/* limit_row_count */
	   + PTR_SIZE		/* fptr_list */
	   + PTR_SIZE		/* scan_ptr */
	   + PTR_SIZE		/* connect_by_ptr */
	   + PTR_SIZE		/* level_val */
	   + PTR_SIZE		/* level_regu */
	   + PTR_SIZE		/* isleaf_val */
	   + PTR_SIZE		/* isleaf_regu */
	   + PTR_SIZE		/* iscycle_val */
	   + PTR_SIZE		/* iscycle_regu */
	   + OR_INT_SIZE	/* scan_op_type */
	   + OR_INT_SIZE	/* upd_del_class_cnt */
	   + OR_INT_SIZE);	/* mvcc_reev_extra_cls_cnt */

  size += xts_sizeof_orderbynum_bounds (xasl->ordbynum_pred);

  size += PTR_SIZE;		/* precomp_owner_regu offset */
  size += PTR_SIZE;		/* precomp_parent offset */

  size += OR_INT_SIZE;		/* number of access specs in spec_list */
  for (access_spec = xasl->spec_list; access_spec; access_spec = access_spec->next)
    {
      size += xts_sizeof_access_spec_type (access_spec);
    }

  size += OR_INT_SIZE;		/* number of access specs in merge_spec */
  for (access_spec = xasl->merge_spec; access_spec; access_spec = access_spec->next)
    {
      size += xts_sizeof_access_spec_type (access_spec);
    }

  size += OR_INT_SIZE;		/* number of access specs in curr_spec */
  for (access_spec = xasl->curr_spec; access_spec; access_spec = access_spec->next)
    {
      size += xts_sizeof_access_spec_type (access_spec);
    }

  size += PTR_SIZE;		/* for subquery's xasl_id */
  size += OR_INT_SIZE;		/* for subquery's host variable count */
  size += (OR_INT_SIZE * xasl->sub_host_var_count);

  if (xasl->limit_row_count != NULL)
    {
      tmp_size = xts_sizeof_compare (xasl->limit_row_count->domain, &tp_Integer_domain);
      if (tmp_size == ER_FAILED)
	{
	  return ER_FAILED;
	}
      size += tmp_size;		/* the row count's comparison */
    }

  switch (xasl->type)
    {
    case BUILDLIST_PROC:
      tmp_size = xts_sizeof_buildlist_proc (&xasl->proc.buildlist);
      if (tmp_size == ER_FAILED)
	{
	  return ER_FAILED;
	}
      size += tmp_size;
      break;

    case BUILDVALUE_PROC:
      tmp_size = xts_sizeof_buildvalue_proc (&xasl->proc.buildvalue);
      if (tmp_size == ER_FAILED)
	{
	  return ER_FAILED;
	}
      size += tmp_size;
      break;

    case MERGELIST_PROC:
      tmp_size = xts_sizeof_mergelist_proc (&xasl->proc.mergelist);
      if (tmp_size == ER_FAILED)
	{
	  return ER_FAILED;
	}
      size += tmp_size;
      break;

    case HASHBUILD_PROC:
      tmp_size = xts_sizeof_hashbuild_proc (&xasl->proc.hashbuild);
      if (tmp_size == ER_FAILED)
	{
	  return ER_FAILED;
	}
      size += tmp_size;
      break;

    case CONNECTBY_PROC:
      tmp_size = xts_sizeof_connectby_proc (&xasl->proc.connect_by);
      if (tmp_size == ER_FAILED)
	{
	  return ER_FAILED;
	}
      size += tmp_size;
      break;

    case UPDATE_PROC:
      tmp_size = xts_sizeof_update_proc (&xasl->proc.update);
      if (tmp_size == ER_FAILED)
	{
	  return ER_FAILED;
	}
      size += tmp_size;
      break;

    case DELETE_PROC:
      tmp_size = xts_sizeof_delete_proc (&xasl->proc.delete_);
      if (tmp_size == ER_FAILED)
	{
	  return ER_FAILED;
	}
      size += tmp_size;
      break;

    case INSERT_PROC:
      tmp_size = xts_sizeof_insert_proc (&xasl->proc.insert);
      if (tmp_size == ER_FAILED)
	{
	  return ER_FAILED;
	}
      size += tmp_size;
      break;

    case UNION_PROC:
    case DIFFERENCE_PROC:
    case INTERSECTION_PROC:
      tmp_size = xts_sizeof_union_proc (&xasl->proc.union_);
      if (tmp_size == ER_FAILED)
	{
	  return ER_FAILED;
	}
      size += tmp_size;
      break;

    case OBJFETCH_PROC:
      tmp_size = xts_sizeof_fetch_proc (&xasl->proc.fetch);
      if (tmp_size == ER_FAILED)
	{
	  return ER_FAILED;
	}
      size += tmp_size;
      break;

    case SCAN_PROC:
      break;

    case DO_PROC:
      break;

    case BUILD_SCHEMA_PROC:
      break;

    case MERGE_PROC:
      size += xts_sizeof_merge_proc (&xasl->proc.merge);
      break;

    case CTE_PROC:
      size += xts_sizeof_cte_proc (&xasl->proc.cte);
      break;

    default:
      xts_Xasl_errcode = ER_QPROC_INVALID_XASLNODE;
      return ER_FAILED;
    }

  size += (OR_INT_SIZE		/* iscan_oid_order */
	   + PTR_SIZE		/* query_alias */
	   + PTR_SIZE		/* next */
	   + OR_INT_SIZE	/* sq_cache_n_elements */
	   + PTR_SIZE		/* sq_cache */
	   + OR_INT_SIZE	/* memoize key n_elements */
	   + PTR_SIZE		/* memoize key slots */
	   + OR_INT_SIZE);	/* parallelism */

  return size;
}

/*
 * xts_sizeof_filter_pred_node () -
 *   return:
 *   pred(in): PRED_EXPR_WITH_CONTEXT
 */
static int
xts_sizeof_filter_pred_node (const PRED_EXPR_WITH_CONTEXT * pred)
{
  int size = 0;

  size += (PTR_SIZE		/* PRED_EXPR pointer: pred */
	   + OR_INT_SIZE	/* num_attrs_pred */
	   + PTR_SIZE		/* array pointer : */
	   + PTR_SIZE);		/* HEAP_CACHE_ATTRINFO pointer: cache_pred */

  return size;
}

/*
 * xts_sizeof_func_pred () -
 *   return:
 *   xasl(in):
 */
static int
xts_sizeof_func_pred (const FUNC_PRED * xasl)
{
  int size = 0;

  size += (PTR_SIZE		/* REGU_VAR pointer */
	   + PTR_SIZE);		/* HEAP_CACHE_ATTRINFO pointer */

  return size;
}

/*
 * xts_sizeof_cache_attrinfo () -
 *   return:
 *   ptr(in)    :
 */
static int
xts_sizeof_cache_attrinfo (const HEAP_CACHE_ATTRINFO * cache_attrinfo)
{
  return OR_INT_SIZE;		/* dummy 0 */
}

/*
 * xts_sizeof_union_proc () -
 *   return:
 *   ptr(in)    :
 */
static int
xts_sizeof_union_proc (const UNION_PROC_NODE * union_proc)
{
  int size = 0;

  size += (PTR_SIZE		/* left */
	   + PTR_SIZE);		/* right */

  return size;
}

/*
 * xts_sizeof_fetch_proc () -
 *   return:
 *   ptr(in)    :
 */
static int
xts_sizeof_fetch_proc (const FETCH_PROC_NODE * obj_set_fetch_proc)
{
  int size = 0;

  size += (PTR_SIZE		/* arg */
	   + OR_INT_SIZE	/* fetch_res */
	   + PTR_SIZE		/* set_pred */
	   + OR_INT_SIZE);	/* ql_flag */

  return size;
}

/*
 * xts_sizeof_buildlist_proc () -
 *   return:
 *   ptr(in)    :
 */
static int
xts_sizeof_buildlist_proc (const BUILDLIST_PROC_NODE * build_list)
{
  int size = 0;

  size += (0			/* output_columns (not sent to server) */
	   + PTR_SIZE		/* eptr_list */
	   + PTR_SIZE		/* groupby_list */
	   + PTR_SIZE		/* after_groupby_list */
	   + PTR_SIZE		/* push_list_id */
	   + PTR_SIZE		/* g_outptr_list */
	   + PTR_SIZE		/* g_regu_list */
	   + PTR_SIZE		/* g_val_list */
	   + PTR_SIZE		/* g_having_pred */
	   + PTR_SIZE		/* g_grbynum_pred */
	   + PTR_SIZE		/* g_grbynum_val */
	   + PTR_SIZE		/* g_hk_scan_regu_list */
	   + PTR_SIZE		/* g_hk_sort_regu_list */
	   + PTR_SIZE		/* g_scan_regu_list */
	   + OR_INT_SIZE	/* g_grbynum_flag */
	   + OR_INT_SIZE	/* g_with_rollup */
	   + OR_INT_SIZE	/* g_hash_eligible */
	   + OR_INT_SIZE	/* g_first_tuple */
	   + OR_INT_SIZE	/* g_order_free */
	   + OR_INT_SIZE	/* g_hkey_size */
	   + OR_INT_SIZE	/* g_func_count */
	   + PTR_SIZE		/* g_agg_list */
	   + PTR_SIZE		/* g_agg_list's compiled image */
	   + PTR_SIZE		/* a_func_list */
	   + PTR_SIZE		/* a_regu_list */
	   + PTR_SIZE		/* a_scan_regu_list */
	   + PTR_SIZE		/* a_outptr_list */
	   + PTR_SIZE		/* a_outptr_list_ex */
	   + PTR_SIZE		/* a_outptr_list_interm */
	   + PTR_SIZE);		/* a_val_list */

  size += xts_sizeof_analytic_offsets (build_list);
  return size;
}

/*
 * xts_sizeof_buildvalue_proc () -
 *   return:
 *   ptr(in)    :
 */
static int
xts_sizeof_buildvalue_proc (const BUILDVALUE_PROC_NODE * build_value)
{
  int size = 0;

  size += (PTR_SIZE		/* having_pred */
	   + PTR_SIZE		/* grbynum_val */
	   + PTR_SIZE		/* agg_list */
	   + PTR_SIZE		/* agg_list's compiled image */
	   + PTR_SIZE		/* outarith_list */
	   + OR_INT_SIZE);	/* is_always_false */

  return size;
}

/*
 * xts_sizeof_ls_merge_info () -
 *   return:
 *   ptr(in)    :
 */
static int
xts_sizeof_ls_merge_info (const QFILE_LIST_MERGE_INFO * qfile_list_merge_info)
{
  int size = 0;

  size += (OR_INT_SIZE		/* join_type */
	   + OR_INT_SIZE	/* single_fetch */
	   + OR_INT_SIZE	/* ls_column_cnt */
	   + PTR_SIZE		/* ls_outer_column */
	   + PTR_SIZE		/* ls_outer_unique */
	   + PTR_SIZE		/* ls_inner_column */
	   + PTR_SIZE		/* ls_inner_unique */
	   + OR_INT_SIZE	/* ls_pos_cnt */
	   + PTR_SIZE		/* ls_outer_inner_list */
	   + PTR_SIZE);		/* ls_pos_list */

  return size;
}

/*
 * xts_sizeof_mergelist_proc () -
 *   return:
 *   ptr(in)    :
 */
static int
xts_sizeof_mergelist_proc (const MERGELIST_PROC_NODE * merge_list_info)
{
  int size = 0;
  ACCESS_SPEC_TYPE *access_spec = NULL;

  size += (PTR_SIZE		/* outer_xasl */
	   + PTR_SIZE		/* outer_val_list */
	   + PTR_SIZE		/* inner_xasl */
	   + PTR_SIZE		/* inner_val_list */
	   + xts_sizeof_ls_merge_info (&merge_list_info->ls_merge));	/* ls_merge_info */

  size += OR_INT_SIZE;		/* count of access specs in outer_spec_list */
  for (access_spec = merge_list_info->outer_spec_list; access_spec; access_spec = access_spec->next)
    {
      size += xts_sizeof_access_spec_type (access_spec);
    }

  size += OR_INT_SIZE;		/* count of access specs in inner_spec_list */
  for (access_spec = merge_list_info->inner_spec_list; access_spec; access_spec = access_spec->next)
    {
      size += xts_sizeof_access_spec_type (access_spec);
    }

  if (merge_list_info->outer_xasl != NULL && merge_list_info->inner_xasl != NULL)
    {
      const QFILE_LIST_MERGE_INFO *merge = &merge_list_info->ls_merge;
      for (int k = 0; k < merge->ls_column_cnt; k++)
	{
	  const TP_DOMAIN *outer = xts_join_key_domain (merge_list_info->outer_xasl, merge->ls_outer_column[k],
							merge_list_info->inner_xasl, merge->ls_inner_column[k]);
	  const TP_DOMAIN *inner = xts_join_key_domain (merge_list_info->inner_xasl, merge->ls_inner_column[k],
							merge_list_info->outer_xasl, merge->ls_outer_column[k]);
	  const int compare_size = xts_sizeof_compare (outer, inner);
	  if (compare_size == ER_FAILED)
	    {
	      return ER_FAILED;
	    }
	  size += compare_size;
	}
    }

  return size;
}

/*
 * xts_sizeof_hashbuild_proc () -
 *   return: The size required for the XASL node to be packed.
 *   node_p(in): The pointer to the XASL node that should be packed.
 */
static int
xts_sizeof_hashbuild_proc (const HASHBUILD_PROC_NODE * node_p)
{
  (void) node_p;
  return 4 * OR_INT_SIZE + OR_BIGINT_ALIGNED_SIZE;
}

static int
xts_sizeof_hash_probe_spec_type (const HASH_PROBE_SPEC_TYPE * spec)
{
  int size = 0;
  int tmp_size = 0;

  size += PTR_SIZE;		/* build_xasl */
  size += OR_INT_SIZE;		/* join_type */
  size += OR_INT_SIZE;		/* swapped */
  size += OR_INT_SIZE;		/* key_cnt */
  size += PTR_SIZE;		/* probe_key_list */
  size += OR_INT_SIZE;		/* build_val_cnt */
  size += spec->build_val_cnt * OR_INT_SIZE;	/* build_val_pos */

  tmp_size = xts_sizeof_hash_probe_keys (spec);
  if (tmp_size == ER_FAILED)
    {
      return ER_FAILED;
    }
  size += tmp_size;

  return size;
}

/*
 * xts_sizeof_upddel_class_info () -
 *   return:
 *   ptr(in)    :
 */
static int
xts_sizeof_upddel_class_info (const UPDDEL_CLASS_INFO * upd_cls)
{
  int size = 0;

  size += (OR_INT_SIZE		/* num_subclasses */
	   + PTR_SIZE		/* class_oid */
	   + PTR_SIZE		/* class_hfid */
	   + OR_INT_SIZE	/* num_attrs */
	   + PTR_SIZE		/* att_id */
	   + OR_INT_SIZE	/* needs pruning */
	   + OR_INT_SIZE	/* has_uniques */
	   + PTR_SIZE		/* num_lobfile_attrs */
	   + PTR_SIZE		/* lobfile_attr_ids */
	   + OR_INT_SIZE	/* num_extra_assign_reev */
	   + PTR_SIZE);		/* mvcc_extra_assign_reev */

  return size;
}

/*
 * xts_sizeof_update_assignment () -
 *   return:
 *   ptr(in)    :
 */
static int
xts_sizeof_update_assignment (const UPDATE_ASSIGNMENT * assign)
{
  int size = 0;

  size += (OR_INT_SIZE		/* cls_idx */
	   + OR_INT_SIZE	/* att_idx */
	   + PTR_SIZE		/* constant */
	   + PTR_SIZE		/* regu_var */
	   + or_packed_domain_size (assign->domain, 1));	/* domain */

  return size;
}

static int
xts_sizeof_odku_info (const ODKU_INFO * odku_info)
{
  int size = 0;

  size += (OR_INT_SIZE		/* num_assigns */
	   + PTR_SIZE		/* attr_ids */
	   + PTR_SIZE		/* assignments */
	   + PTR_SIZE		/* cons_pred */
	   + PTR_SIZE);		/* attr_info */

  return size;
}

/*
 * xts_sizeof_update_proc () -
 *   return:
 *   ptr(in)    :
 */
static int
xts_sizeof_update_proc (const UPDATE_PROC_NODE * update_info)
{
  int size = 0;

  size += (OR_INT_SIZE		/* num_classes */
	   + PTR_SIZE		/* classes */
	   + PTR_SIZE		/* cons_pred */
	   + OR_INT_SIZE	/* num_assigns */
	   + PTR_SIZE		/* assignments */
	   + OR_INT_SIZE	/* wait_msecs */
	   + OR_INT_SIZE	/* no_logging */
	   + OR_INT_SIZE	/* no_supplemental_log */
	   + OR_INT_SIZE	/* num_orderby_keys */
	   + OR_INT_SIZE	/* num_assign_reev_classes */
	   + OR_INT_SIZE	/* num_cond_reev_classes */
	   + PTR_SIZE		/* mvcc_cond_reev_classes */
	   + xts_sizeof_remote_dml_sink ()	/* remote UPDATE + local subquery sink fields */
	   + PTR_SIZE		/* remote_set_text */
	   + OR_INT_SIZE);	/* remote_num_set_binds */

  return size;
}

/*
 * xts_sizeof_remote_dml_sink () - size of the common DBLink remote push-sink fields (is_remote flag +
 *   url/user/pwd/table_name + the remote WHERE key column and operator + the USING INDEX clause), shared
 *   by the INSERT SELECT,
 *   DELETE and UPDATE local-subquery procs, and the MERGE local-source proc.
 *   return:
 */
static int
xts_sizeof_remote_dml_sink (void)
{
  return (OR_INT_SIZE		/* is_remote */
	  + PTR_SIZE		/* url */
	  + PTR_SIZE		/* user */
	  + PTR_SIZE		/* pwd */
	  + PTR_SIZE		/* table_name */
	  + PTR_SIZE		/* remote_key_col */
	  + PTR_SIZE		/* remote_op */
	  + PTR_SIZE		/* remote_key_cast_type */
	  + PTR_SIZE);		/* remote_using_index */
}

/*
 * xts_sizeof_delete_proc () -
 *   return:
 *   ptr(in)    :
 */
static int
xts_sizeof_delete_proc (const DELETE_PROC_NODE * delete_info)
{
  int size = 0;

  size += (PTR_SIZE		/* classes */
	   + OR_INT_SIZE	/* num_classes */
	   + OR_INT_SIZE	/* wait_msecs */
	   + OR_INT_SIZE	/* no_logging */
	   + OR_INT_SIZE	/* no_supplemental_log */
	   + OR_INT_SIZE	/* num_cond_reev_classes */
	   + PTR_SIZE		/* mvcc_cond_reev_classes */
	   + xts_sizeof_remote_dml_sink ());	/* remote DELETE + local subquery sink fields */

  return size;
}

/*
 * xts_sizeof_insert_proc () -
 *   return:
 *   ptr(in)    :
 */
static int
xts_sizeof_insert_proc (const INSERT_PROC_NODE * insert_info)
{
  int size = 0;

  size += (OR_OID_SIZE		/* class_oid */
	   + OR_HFID_SIZE	/* class_hfid */
	   + OR_INT_SIZE	/* num_vals */
	   + OR_INT_SIZE	/* num_default_expr */
	   + PTR_SIZE		/* array pointer: att_id */
	   + PTR_SIZE		/* constraint predicate: cons_pred */
	   + PTR_SIZE		/* odku */
	   + OR_INT_SIZE	/* has_uniques */
	   + OR_INT_SIZE	/* wait_msecs */
	   + OR_INT_SIZE	/* no_logging */
	   + OR_INT_SIZE	/* do_replace */
	   + OR_INT_SIZE	/* pruning_type */
	   + OR_INT_SIZE	/* num_val_lists */
	   + PTR_SIZE		/* obj_oid */
	   + (insert_info->num_val_lists * PTR_SIZE)	/* valptr_lists */
	   + xts_sizeof_remote_dml_sink ()	/* remote INSERT SELECT fields */
	   + OR_INT_SIZE	/* remote_num_attrs */
	   + (insert_info->remote_num_attrs * PTR_SIZE)	/* remote_attr_names */
	   + OR_INT_SIZE	/* remote_num_odku */
	   + OR_INT_SIZE	/* remote_odku_val_start */
	   + OR_INT_SIZE	/* remote_num_odku_bound */
	   + (insert_info->remote_num_odku * 2 * PTR_SIZE)	/* remote_odku_cols + remote_odku_exprs */
	   + PTR_SIZE		/* att_domains */
	   + OR_INT_SIZE	/* num_default_slots */
	   + (insert_info->num_default_slots * (OR_INT_SIZE + OR_INT_SIZE + PTR_SIZE + PTR_SIZE)));	/* default_slots */

  return size;
}

/*
 * xts_sizeof_merge_proc () -
 *   return:
 *   ptr(in)    :
 */
static int
xts_sizeof_merge_proc (const MERGE_PROC_NODE * merge_info)
{
  int size = 0;

  size += (PTR_SIZE		/* update_xasl */
	   + PTR_SIZE		/* insert_xasl */
	   + OR_INT_SIZE	/* has_delete */
	   + xts_sizeof_remote_dml_sink ()	/* remote MERGE + local source sink fields */
	   + PTR_SIZE		/* remote_target_alias */
	   + PTR_SIZE		/* remote_source_alias */
	   + PTR_SIZE		/* remote_clause_text */
	   + OR_INT_SIZE	/* remote_num_binds */
	   + (merge_info->remote_num_binds * PTR_SIZE)	/* remote_bind_cast */
	   + PTR_SIZE		/* remote_bind_char_len */
	   + OR_INT_SIZE	/* remote_num_keys */
	   + PTR_SIZE);		/* remote_key_pos */

  return size;
}

/*
 * xts_sizeof_cte_proc () -
 * return
 * ptr(in)  :
 */
static int
xts_sizeof_cte_proc (const CTE_PROC_NODE * cte_info)
{
  int size = 0;

  size += (PTR_SIZE		/* non_recursive_part */
	   + PTR_SIZE		/* recursive_part */
	   + PTR_SIZE);		/* list_id */

  return size;
}

/*
 * xts_sizeof_outptr_list () -
 *   return:
 *   ptr(in)    :
 */
static int
xts_sizeof_outptr_list (const OUTPTR_LIST * outptr_list)
{
  int size = 0;

  size += (OR_INT_SIZE		/* valptr_cnt */
	   + PTR_SIZE		/* valptrp */
	   + PTR_SIZE);		/* the list's compiled image */

  return size;
}

/*
 * xts_sizeof_pred_expr () -
 *   return:
 *   ptr(in)    :
 */
static int
xts_sizeof_pred_expr (const PRED_EXPR * pred_expr)
{
  int size = 0;
  int tmp_size = 0;

  size += OR_INT_SIZE;		/* type_node */
  switch (pred_expr->type)
    {
    case T_PRED:
      tmp_size = xts_sizeof_pred (&pred_expr->pe.m_pred);
      if (tmp_size == ER_FAILED)
	{
	  return ER_FAILED;
	}
      size += tmp_size;
      break;

    case T_EVAL_TERM:
      tmp_size = xts_sizeof_eval_term (&pred_expr->pe.m_eval_term);
      if (tmp_size == ER_FAILED)
	{
	  return ER_FAILED;
	}
      size += tmp_size;
      break;

    case T_NOT_TERM:
      size += PTR_SIZE;
      break;

    default:
      xts_Xasl_errcode = ER_QPROC_INVALID_XASLNODE;
      return ER_FAILED;
    }

  return size;
}

/*
 * xts_sizeof_selupd_list () -
 *   return:
 *   ptr(in)    :
 */
static int
xts_sizeof_selupd_list (const SELUPD_LIST * selupd_list)
{
  int size = 0;

  size = (OR_OID_SIZE		/* class_oid */
	  + OR_HFID_SIZE	/* class_hfid */
	  + OR_INT_SIZE		/* select_list_size */
	  + PTR_SIZE		/* select_list */
	  + OR_INT_SIZE		/* wait_msecs */
	  + PTR_SIZE);		/* next */

  return size;
}

/*
 * xts_sizeof_pred () -
 *   return:
 *   ptr(in)    :
 */
static int
xts_sizeof_pred (const PRED * pred)
{
  int size = 0;
  PRED_EXPR *rhs;

  size += (PTR_SIZE		/* lhs */
	   + OR_INT_SIZE);	/* bool_op */

  rhs = pred->rhs;
  size += OR_INT_SIZE;		/* rhs-type */

  /* Traverse right-linear chains of AND/OR terms */
  while (rhs->type == T_PRED)
    {
      pred = &rhs->pe.m_pred;

      size += (PTR_SIZE		/* lhs */
	       + OR_INT_SIZE);	/* bool_op */

      rhs = pred->rhs;
      size += OR_INT_SIZE;	/* rhs-type */
    }

  size += PTR_SIZE;

  return size;
}

/*
 * xts_sizeof_eval_term () -
 *   return:
 *   ptr(in)    :
 */
static int
xts_sizeof_eval_term (const EVAL_TERM * eval_term)
{
  int size = 0;
  int tmp_size = 0;

  size += OR_INT_SIZE;		/* et_type */
  switch (eval_term->et_type)
    {
    case T_COMP_EVAL_TERM:
      tmp_size = xts_sizeof_comp_eval_term (&eval_term->et.et_comp);
      if (tmp_size == ER_FAILED)
	{
	  return ER_FAILED;
	}
      size += tmp_size;
      break;

    case T_ALSM_EVAL_TERM:
      tmp_size = xts_sizeof_alsm_eval_term (&eval_term->et.et_alsm);
      if (tmp_size == ER_FAILED)
	{
	  return ER_FAILED;
	}
      size += tmp_size;
      break;

    case T_LIKE_EVAL_TERM:
      tmp_size = xts_sizeof_like_eval_term (&eval_term->et.et_like);
      if (tmp_size == ER_FAILED)
	{
	  return ER_FAILED;
	}
      size += tmp_size;
      break;

    case T_RLIKE_EVAL_TERM:
      tmp_size = xts_sizeof_rlike_eval_term (&eval_term->et.et_rlike);
      if (tmp_size == ER_FAILED)
	{
	  return ER_FAILED;
	}
      size += tmp_size;
      break;

    default:
      xts_Xasl_errcode = ER_QPROC_INVALID_XASLNODE;
      return ER_FAILED;
    }

  return size;
}

/*
 * xts_sizeof_comp_eval_term () -
 *   return:
 *   ptr(in)    :
 */
static int
xts_sizeof_comp_eval_term (const COMP_EVAL_TERM * comp_eval_term)
{
  int size = 0;

  size += (PTR_SIZE		/* lhs */
	   + PTR_SIZE		/* rhs */
	   + OR_INT_SIZE	/* rel_op */
	   + OR_INT_SIZE);	/* type */

  if (!xts_Index_stream)
    {
      const int compare_size = xts_term_compares_values (comp_eval_term)
	? xts_sizeof_compare (comp_eval_term->lhs->domain, comp_eval_term->rhs->domain) : OR_INT_SIZE;
      if (compare_size == ER_FAILED)
	{
	  return ER_FAILED;
	}
      size += compare_size + OR_INT_SIZE;
      if (comp_eval_term->prune_domain != NULL)
	{
	  size += or_packed_domain_size (comp_eval_term->prune_domain, 0);
	}
    }

  return size;
}

/*
 * xts_sizeof_alsm_eval_term () -
 *   return:
 *   ptr(in)    :
 */
static int
xts_sizeof_alsm_eval_term (const ALSM_EVAL_TERM * alsm_eval_term)
{
  int size = 0;

  size += (PTR_SIZE		/* elem */
	   + PTR_SIZE		/* elemset */
	   + OR_INT_SIZE	/* eq_flag */
	   + OR_INT_SIZE	/* rel_op */
	   + OR_INT_SIZE);	/* item_type */

  if (!xts_Index_stream)
    {
      DOMAIN_COMPARE decided;
      DOMAIN_COMPARE_KEY item;
      const int kind = xts_decide_element_compare (alsm_eval_term, &decided, &item);
      if (kind == ER_FAILED)
	{
	  return ER_FAILED;
	}
      size += OR_INT_SIZE + (kind == 1 ? xts_sizeof_decided_compare (&decided) : kind == 2 ? 3 * OR_INT_SIZE : 0);
      size += OR_INT_SIZE;
      if (alsm_eval_term->prune_domain != NULL)
	{
	  size += or_packed_domain_size (alsm_eval_term->prune_domain, 0)
	    + or_packed_domain_size (alsm_eval_term->prune_element, 0);
	}
    }

  return size;
}

/*
 * xts_sizeof_like_eval_term () -
 *   return:
 *   ptr(in)    :
 */
static int
xts_sizeof_like_eval_term (const LIKE_EVAL_TERM * like_eval_term)
{
  int size = 0;

  size += (PTR_SIZE		/* src */
	   + PTR_SIZE		/* pattern */
	   + PTR_SIZE);		/* esc_char */

  return size;
}

/*
 * xts_sizeof_rlike_eval_term () -
 *   return: size of rlike eval term
 *   rlike_eval_term(in):
 */
static int
xts_sizeof_rlike_eval_term (const RLIKE_EVAL_TERM * rlike_eval_term)
{
  int size = 0;

  size += (PTR_SIZE		/* src */
	   + PTR_SIZE		/* pattern */
	   + PTR_SIZE);		/* case_sensitive */

  return size;
}

/*
 * xts_sizeof_access_spec_type () -
 *   return:
 *   ptr(in)    :
 */
static int
xts_sizeof_access_spec_type (const ACCESS_SPEC_TYPE * access_spec)
{
  int size = 0;
  int tmp_size = 0;

  size += (OR_INT_SIZE		/* type */
	   + OR_INT_SIZE	/* access */
	   + OR_INT_SIZE	/* flags */
	   + OR_INT_SIZE	/* num_parallel_threads */
	   + PTR_SIZE		/* index_ptr */
	   + PTR_SIZE		/* where_key */
	   + PTR_SIZE		/* where_pred */
	   + PTR_SIZE		/* where_pred's compiled image */
	   + PTR_SIZE);		/* where_range */

  switch (access_spec->type)
    {
    case TARGET_CLASS:
    case TARGET_CLASS_ATTR:
      tmp_size = xts_sizeof_cls_spec_type (&ACCESS_SPEC_CLS_SPEC (access_spec));
      if (tmp_size == ER_FAILED)
	{
	  return ER_FAILED;
	}
      size += tmp_size;
      break;

    case TARGET_LIST:
      tmp_size = xts_sizeof_list_spec_type (&ACCESS_SPEC_LIST_SPEC (access_spec));
      if (tmp_size == ER_FAILED)
	{
	  return ER_FAILED;
	}
      size += tmp_size;
      break;

    case TARGET_SHOWSTMT:
      tmp_size = xts_sizeof_showstmt_spec_type (&ACCESS_SPEC_SHOWSTMT_SPEC (access_spec));
      if (tmp_size == ER_FAILED)
	{
	  return ER_FAILED;
	}
      size += tmp_size;
      break;

    case TARGET_REGUVAL_LIST:
      /* currently do nothing */
      break;

    case TARGET_SET:
      tmp_size = xts_sizeof_set_spec_type (&ACCESS_SPEC_SET_SPEC (access_spec));
      if (tmp_size == ER_FAILED)
	{
	  return ER_FAILED;
	}
      size += tmp_size;
      break;

    case TARGET_METHOD:
      tmp_size = xts_sizeof_method_spec_type (&ACCESS_SPEC_METHOD_SPEC (access_spec));
      if (tmp_size == ER_FAILED)
	{
	  return ER_FAILED;
	}
      size += tmp_size;
      break;

    case TARGET_DBLINK:
      tmp_size = xts_sizeof_dblink_spec_type (&ACCESS_SPEC_DBLINK_SPEC (access_spec));
      if (tmp_size == ER_FAILED)
	{
	  return ER_FAILED;
	}
      size += tmp_size;
      break;

    case TARGET_HASH_PROBE:
      tmp_size = xts_sizeof_hash_probe_spec_type (&ACCESS_SPEC_HASH_PROBE_SPEC (access_spec));
      if (tmp_size == ER_FAILED)
	{
	  return ER_FAILED;
	}
      size += tmp_size;
      break;

    case TARGET_JSON_TABLE:
      tmp_size = xts_sizeof (ACCESS_SPEC_JSON_TABLE_SPEC (access_spec));
      if (tmp_size == ER_FAILED)
	{
	  return ER_FAILED;
	}
      size += tmp_size;
      break;

    default:
      xts_Xasl_errcode = ER_QPROC_INVALID_XASLNODE;
      return ER_FAILED;
    }

  size += (0			/* s_id (not sent to server) */
	   + OR_INT_SIZE	/* grouped_scan */
	   + OR_INT_SIZE	/* fixed_scan */
	   + OR_INT_SIZE	/* qualified_scan */
	   + OR_INT_SIZE	/* single_fetch */
	   + OR_INT_SIZE	/* pruning_type */
	   + PTR_SIZE);		/* s_dbval */

  return size;
}

/*
 * xts_sizeof_indx_info () -
 *   return:
 *   ptr(in)    :
 */
static int
xts_sizeof_indx_info (const INDX_INFO * indx_info)
{
  int size = 0;
  int tmp_size = 0;

  size = OR_BTID_ALIGNED_SIZE;	/* btid */

  size += (OR_INT_SIZE		/* coverage */
	   + PTR_SIZE		/* coverage list id */
	   + OR_INT_SIZE);	/* range_type */

  tmp_size = xts_sizeof_key_info (&indx_info->key_info);
  if (tmp_size == ER_FAILED)
    {
      return ER_FAILED;
    }
  size += tmp_size;

  size += (OR_INT_SIZE		/* orderby_desc */
	   + OR_INT_SIZE	/* groupby_desc */
	   + OR_INT_SIZE	/* use_desc_index */
	   + OR_INT_SIZE	/* orderby_skip */
	   + OR_INT_SIZE	/* groupby_skip */
	   + OR_INT_SIZE	/* analytic_sort_cols */
	   + OR_INT_SIZE	/* analytic_desc_cols */
	   + OR_INT_SIZE	/* use_iss boolean (int) */
	   + OR_INT_SIZE	/* ils_prefix_len (int) */
	   + OR_INT_SIZE	/* func_idx_col_id (int) */
	   + OR_INT_SIZE	/* num_key_attrs */
	   + PTR_SIZE		/* key_attr_ids */
	   + OR_INT_SIZE	/* key_prefix_length */
	   + OR_INT_SIZE	/* iss_range's range */
	   + PTR_SIZE		/* iss_range's key1 */
	   + PTR_SIZE		/* iss_seq_filter */
	   + OR_INT_SIZE	/* iss_bound's range */
	   + PTR_SIZE		/* iss_bound's key1 */
	   + PTR_SIZE		/* iss_bound's key2 */
	   + OR_INT_SIZE);	/* iss_bound's written key domains' mask */

  size += indx_info->iss_bound.key1_domain != NULL ? or_packed_domain_size (indx_info->iss_bound.key1_domain, 0) : 0;
  size += indx_info->iss_bound.key2_domain != NULL ? or_packed_domain_size (indx_info->iss_bound.key2_domain, 0) : 0;

  size += or_packed_domain_size (indx_info->key_type, 0);	/* key_type */

  for (int i = 0; i < indx_info->key_info.key_cnt; i++)
    {
      const KEY_RANGE *range = &indx_info->key_info.key_ranges[i];
      size += OR_INT_SIZE;	/* the written key domains' mask */
      size += range->key1_domain != NULL ? or_packed_domain_size (range->key1_domain, 0) : 0;
      size += range->key2_domain != NULL ? or_packed_domain_size (range->key2_domain, 0) : 0;
    }

  size += xts_sizeof_key_compares (indx_info);

  return size;
}

/*
 * xts_pack_decided_compare () - CBRD-27583: a comparison XASL generation decided: its method and the fields
 *   of its outcome (DOMAIN_COMPARE), and the domain a converted side is converted into; stx_unpack_decided_compare
 *   looks its cmpval and converters up
 */
static char *
xts_pack_decided_compare (char *ptr, const DOMAIN_COMPARE * compare)
{
  const int converts = (compare->conv[0] != NULL ? 1 : 0) | (compare->conv[1] != NULL ? 2 : 0);
  ptr = or_pack_int (ptr, compare->method | (compare->coercion << 8) | (compare->first << 16) | (converts << 24));
  ptr = or_pack_int (ptr, compare->source[0] | (compare->source[1] << 8) | (compare->converted_first << 16)
		     | ((compare->rank + 2) << 24));
  ptr = or_pack_int (ptr, (compare->collation & 0xFFFF) | ((compare->codeset_side + 1) << 16));
  if (converts != 0)
    {
      /* both sides converted are converted into one domain (domain_resolve_comparison) */
      assert (converts != 3 || compare->target[0] == compare->target[1]);
      ptr = or_pack_domain (ptr, (TP_DOMAIN *) compare->target[(converts & 1) ? 0 : 1], 0, 0);
    }
  return ptr;
}

static int
xts_sizeof_decided_compare (const DOMAIN_COMPARE * compare)
{
  int size = 3 * OR_INT_SIZE;
  if (compare->conv[0] != NULL || compare->conv[1] != NULL)
    {
      size += or_packed_domain_size ((TP_DOMAIN *) compare->target[compare->conv[0] != NULL ? 0 : 1], 0);
    }
  return size;
}

/*
 * xts_pack_compare () - CBRD-27583: the comparison of a value of each of two domains, decided where the compiler
 *   serializes it, for an unpack that only looks its pointers up: an int (0: none, comparison method VALUES; 1:
 *   decided) and the decided comparison (xts_pack_decided_compare). The inputs are the final domains the server
 *   reads - a regu's after pt_set_operand_conversion, a list column's (domain_list_column_compared) - and packing
 *   changes none of them.
 */
static char *
xts_pack_compare (char *ptr, const TP_DOMAIN * lhs, const TP_DOMAIN * rhs)
{
  const TP_DOMAIN *const domain[2] = { lhs, rhs };
  DOMAIN_COMPARE decided;
  bool by_type;
  if (domain_decide_comparison (domain, &decided, &by_type) != NO_ERROR)
    {
      xts_Xasl_errcode = ER_OUT_OF_VIRTUAL_MEMORY;
      return NULL;
    }
  ptr = or_pack_int (ptr, by_type ? 1 : 0);
  return by_type ? xts_pack_decided_compare (ptr, &decided) : ptr;
}

static int
xts_sizeof_compare (const TP_DOMAIN * lhs, const TP_DOMAIN * rhs)
{
  const TP_DOMAIN *const domain[2] = { lhs, rhs };
  DOMAIN_COMPARE decided;
  bool by_type;
  if (domain_decide_comparison (domain, &decided, &by_type) != NO_ERROR)
    {
      xts_Xasl_errcode = ER_OUT_OF_VIRTUAL_MEMORY;
      return ER_FAILED;
    }
  return OR_INT_SIZE + (by_type ? xts_sizeof_decided_compare (&decided) : 0);
}

/* CBRD-27583: a term that compares two values - not a set comparison, not a list side */
static bool
xts_term_compares_values (const COMP_EVAL_TERM * term)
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
 * xts_decide_element_compare () - CBRD-27583: what an ALL/SOME term compares its item with, from the domains: a
 *   list's column (its subquery's column 0, eval_some_list_eval) or a right side that is no collection by one
 *   comparison, a collection's elements - its data - by the item key's row of the type pair comparison table
 *   return: 0 none (the values decide), 1 decided, 2 item; ER_FAILED
 */
static int
xts_decide_element_compare (const ALSM_EVAL_TERM * term, DOMAIN_COMPARE * decided, DOMAIN_COMPARE_KEY * item)
{
  if (term->elem == NULL || term->elemset == NULL)
    {
      return 0;
    }
  const bool list = term->elemset->type == TYPE_LIST_ID;
  const TP_DOMAIN *const domain[2] = { term->elem->domain,
    list ? domain_list_column_compared (term->elemset->xasl, 0) : term->elemset->domain
  };
  bool by_type;
  if (domain_decide_comparison (domain, decided, &by_type) != NO_ERROR)
    {
      xts_Xasl_errcode = ER_OUT_OF_VIRTUAL_MEMORY;
      return ER_FAILED;
    }
  if (!by_type)
    {
      return 0;
    }
  if (!list && TP_IS_SET_TYPE (TP_DOMAIN_TYPE (domain[1])))
    {
      /* the server reads an OBJECT regu's domain as OID (OR_PACK_DOMAIN_OBJECT_TO_OID) */
      domain_compare_key_of (domain_key_value_domain (domain[0]), item);
      return 2;
    }
  return 1;
}

/*
 * xts_join_key_domain () - CBRD-27583: a hash or merge join key column's domain (domain_list_column_joined); a
 *   pair whose both columns are NULL-typed (NULL binds under arithmetic on both sides) is decided as that NULL domain
 *   against itself: its values match no row
 */
static TP_DOMAIN *
xts_join_key_domain (const XASL_NODE * xasl, int pos, const XASL_NODE * other_xasl, int other_pos)
{
  TP_DOMAIN *domain = domain_list_column_joined (xasl, pos, other_xasl, other_pos);
  if (domain == NULL)
    {
      TP_DOMAIN *own = domain_list_column_of (xasl, pos);
      const TP_DOMAIN *other = domain_list_column_of (other_xasl, other_pos);
      if (own != NULL && other != NULL && TP_DOMAIN_TYPE (own) == DB_TYPE_NULL
	  && TP_DOMAIN_TYPE (other) == DB_TYPE_NULL)
	{
	  return own;
	}
    }
  return domain;
}

/*
 * xts_pack_hash_join_keys () - CBRD-27583: a hash join's key column pairs, decided from the two inputs' column
 *   domains (domain_decide_hash_join_key): an int (0 none - a list whose column the execution fixes, decided by each
 *   execution; 1 decided), then per pair the two column domains, the sides' conversion kinds and whether a common
 *   domain holds the pair, that domain, and the comparison of the two values
 */
static bool
xts_resolve_hash_probe_key_pair (const HASH_PROBE_SPEC_TYPE * spec, int key_idx, REGU_VARIABLE_LIST probe_node,
				 TP_DOMAIN ** probe_own_out, TP_DOMAIN ** build_own_out, TP_DOMAIN ** probe_dec_out,
				 TP_DOMAIN ** build_dec_out)
{
  const TP_DOMAIN *probe_own = (probe_node != NULL) ? probe_node->value.domain : NULL;
  const TP_DOMAIN *build_own =
    (spec->build_xasl != NULL) ? domain_output_column (spec->build_xasl->outptr_list, key_idx) : NULL;

  if (probe_own == NULL || build_own == NULL || domain_is_variable (probe_own) || domain_is_variable (build_own))
    {
      return false;
    }

  const TP_DOMAIN *probe_dec = probe_own;
  const TP_DOMAIN *build_dec = build_own;
  if (TP_DOMAIN_TYPE (probe_own) == DB_TYPE_NULL && TP_DOMAIN_TYPE (build_own) != DB_TYPE_NULL)
    {
      probe_dec = build_own;
    }
  else if (TP_DOMAIN_TYPE (build_own) == DB_TYPE_NULL && TP_DOMAIN_TYPE (probe_own) != DB_TYPE_NULL)
    {
      build_dec = probe_own;
    }

  *probe_own_out = (TP_DOMAIN *) domain_key_value_domain (probe_own);
  *build_own_out = (TP_DOMAIN *) domain_key_value_domain (build_own);
  *probe_dec_out = (TP_DOMAIN *) domain_key_value_domain (probe_dec);
  *build_dec_out = (TP_DOMAIN *) domain_key_value_domain (build_dec);
  return true;
}

static char *
xts_pack_hash_probe_keys (char *ptr, const HASH_PROBE_SPEC_TYPE * spec)
{
  bool fixed = (spec->key_cnt > 0 && spec->build_xasl != NULL);
  REGU_VARIABLE_LIST pnode = spec->probe_key_list;
  for (int i = 0; i < spec->key_cnt && fixed; i++, pnode = (pnode != NULL) ? pnode->next : NULL)
    {
      TP_DOMAIN *po, *bo, *pd, *bd;
      fixed = xts_resolve_hash_probe_key_pair (spec, i, pnode, &po, &bo, &pd, &bd);
    }
  ptr = or_pack_int (ptr, fixed ? 1 : 0);
  pnode = spec->probe_key_list;
  for (int i = 0; i < spec->key_cnt && fixed; i++, pnode = pnode->next)
    {
      TP_DOMAIN *probe_own = NULL, *build_own = NULL, *probe_dec = NULL, *build_dec = NULL;
      const TP_DOMAIN *common = NULL;
      int conv_kind[2];
      DOMAIN_COMPARE compare;

      (void) xts_resolve_hash_probe_key_pair (spec, i, pnode, &probe_own, &build_own, &probe_dec, &build_dec);
      if (domain_decide_hash_join_key (probe_dec, build_dec, &common, conv_kind, &compare) != NO_ERROR)
	{
	  xts_Xasl_errcode = ER_OUT_OF_VIRTUAL_MEMORY;
	  return NULL;
	}
      ptr = or_pack_domain (ptr, probe_own, 0, 0);
      ptr = or_pack_domain (ptr, build_own, 0, 0);
      ptr = or_pack_int (ptr, conv_kind[0] | (conv_kind[1] << 8) | ((common != NULL ? 1 : 0) << 16));
      if (common != NULL)
	{
	  ptr = or_pack_domain (ptr, (TP_DOMAIN *) common, 0, 0);
	}
      ptr = xts_pack_decided_compare (ptr, &compare);
    }
  return ptr;
}

static int
xts_sizeof_hash_probe_keys (const HASH_PROBE_SPEC_TYPE * spec)
{
  bool fixed = (spec->key_cnt > 0 && spec->build_xasl != NULL);
  REGU_VARIABLE_LIST pnode = spec->probe_key_list;
  for (int i = 0; i < spec->key_cnt && fixed; i++, pnode = (pnode != NULL) ? pnode->next : NULL)
    {
      TP_DOMAIN *po, *bo, *pd, *bd;
      fixed = xts_resolve_hash_probe_key_pair (spec, i, pnode, &po, &bo, &pd, &bd);
    }
  int size = OR_INT_SIZE;
  pnode = spec->probe_key_list;
  for (int i = 0; i < spec->key_cnt && fixed; i++, pnode = pnode->next)
    {
      TP_DOMAIN *probe_own = NULL, *build_own = NULL, *probe_dec = NULL, *build_dec = NULL;
      const TP_DOMAIN *common = NULL;
      int conv_kind[2];
      DOMAIN_COMPARE compare;

      (void) xts_resolve_hash_probe_key_pair (spec, i, pnode, &probe_own, &build_own, &probe_dec, &build_dec);
      if (domain_decide_hash_join_key (probe_dec, build_dec, &common, conv_kind, &compare) != NO_ERROR)
	{
	  xts_Xasl_errcode = ER_OUT_OF_VIRTUAL_MEMORY;
	  return ER_FAILED;
	}
      size += or_packed_domain_size (probe_own, 0) + or_packed_domain_size (build_own, 0) + OR_INT_SIZE
	+ (common != NULL ? or_packed_domain_size ((TP_DOMAIN *) common, 0) : 0)
	+ xts_sizeof_decided_compare (&compare);
    }
  return size;
}

/*
 * CBRD-27583: the plans of the server's arithmetic outside a node, decided where the compiler serializes them
 * (domain_plan_*) from the domains the server reads (an OBJECT as OID), for an unpack that only looks their converters
 * up. A conversion is an int (0 none; else 1 | mode << 4 | source type << 8) and its target domain; a coercion plan an
 * int (arith kind | type << 8), per side an int (1: an operand domain, 2: a conversion into it, | mode << 4 |
 * source type << 8) and that domain, and the conversion of its value into its holder's domain; an accumulator
 * plan an int (1: value_dom, 2: value2_dom, 4: accumulator_takes),
 * those domains, the operand, distinct and divide coercion plans and the first and final conversions.
 */
static char *
xts_pack_conversion (char *ptr, const DOMAIN_CONVERSION * conversion)
{
  if (conversion->target == NULL)
    {
      return or_pack_int (ptr, 0);
    }
  ptr = or_pack_int (ptr, 1 | (conversion->mode << 4) | (conversion->source << 8));
  return or_pack_domain (ptr, (TP_DOMAIN *) conversion->target, 0, 0);
}

static int
xts_sizeof_conversion (const DOMAIN_CONVERSION * conversion)
{
  return OR_INT_SIZE + (conversion->target != NULL ? or_packed_domain_size ((TP_DOMAIN *) conversion->target, 0) : 0);
}

static char *
xts_pack_coercion_plan (char *ptr, const DOMAIN_COERCION_PLAN * plan)
{
  ptr = or_pack_int (ptr, plan->arith.kind | (plan->arith.type << 8));
  for (int i = 0; i < 2; i++)
    {
      const DOMAIN_CONVERSION *conversion = &plan->conv[i];
      /* a side converts into its operand domain */
      assert (conversion->target == NULL || conversion->target == plan->operand_domain[i]);
      ptr = or_pack_int (ptr, (plan->operand_domain[i] != NULL ? 1 : 0)
			 | (conversion->target != NULL ? 2 | (conversion->mode << 4) | (conversion->source << 8) : 0));
      if (plan->operand_domain[i] != NULL)
	{
	  ptr = or_pack_domain (ptr, (TP_DOMAIN *) plan->operand_domain[i], 0, 0);
	}
    }
  return xts_pack_conversion (ptr, &plan->result);
}

static int
xts_sizeof_coercion_plan (const DOMAIN_COERCION_PLAN * plan)
{
  int size = 3 * OR_INT_SIZE;
  for (int i = 0; i < 2; i++)
    {
      size += plan->operand_domain[i] != NULL ? or_packed_domain_size ((TP_DOMAIN *) plan->operand_domain[i], 0) : 0;
    }
  return size + xts_sizeof_conversion (&plan->result);
}

static char *
xts_pack_accumulator_plan (char *ptr, const DOMAIN_ACCUMULATOR_PLAN * plan)
{
  ptr = or_pack_int (ptr, (plan->value_dom != NULL ? 1 : 0) | (plan->value2_dom != NULL ? 2 : 0)
		     | (plan->accumulator_takes ? 4 : 0));
  if (plan->value_dom != NULL)
    {
      ptr = or_pack_domain (ptr, (TP_DOMAIN *) plan->value_dom, 0, 0);
    }
  if (plan->value2_dom != NULL)
    {
      ptr = or_pack_domain (ptr, (TP_DOMAIN *) plan->value2_dom, 0, 0);
    }
  ptr = xts_pack_coercion_plan (ptr, &plan->operand_coercion);
  ptr = xts_pack_coercion_plan (ptr, &plan->distinct_coercion);
  ptr = xts_pack_coercion_plan (ptr, &plan->divide_coercion);
  ptr = xts_pack_conversion (ptr, &plan->first_conv);
  return xts_pack_conversion (ptr, &plan->final_conv);
}

static int
xts_sizeof_accumulator_plan (const DOMAIN_ACCUMULATOR_PLAN * plan)
{
  return OR_INT_SIZE + (plan->value_dom != NULL ? or_packed_domain_size ((TP_DOMAIN *) plan->value_dom, 0) : 0)
    + (plan->value2_dom != NULL ? or_packed_domain_size ((TP_DOMAIN *) plan->value2_dom, 0) : 0)
    + xts_sizeof_coercion_plan (&plan->operand_coercion) + xts_sizeof_coercion_plan (&plan->distinct_coercion)
    + xts_sizeof_coercion_plan (&plan->divide_coercion) + xts_sizeof_conversion (&plan->first_conv)
    + xts_sizeof_conversion (&plan->final_conv);
}

/* the domain of the value a function's operand gives: an arithmetic node's, else the regu's */
static const TP_DOMAIN *
xts_argument_domain (const REGU_VARIABLE * operand)
{
  return operand == NULL ? NULL : operand->type == TYPE_INARITH || operand->type == TYPE_OUTARITH
    ? operand->value.arithptr->domain : operand->domain;
}

/* an aggregate's accumulator plan (domain_plan_aggregate_accumulator), from its domain and its argument's */
static void
xts_plan_aggregate (const AGGREGATE_TYPE * aggregate, DOMAIN_ACCUMULATOR_PLAN * plan)
{
  const TP_DOMAIN *argument = xts_argument_domain (aggregate->operands != NULL ? &aggregate->operands->value : NULL);
  domain_plan_aggregate_accumulator (aggregate->function, domain_key_value_domain (aggregate->domain),
				     domain_key_value_domain (argument), plan);
}

/* an analytic function's accumulator plan (domain_plan_analytic_accumulator), from its domain and its argument's */
static void
xts_plan_analytic (const ANALYTIC_TYPE * analytic, DOMAIN_ACCUMULATOR_PLAN * plan)
{
  domain_plan_analytic_accumulator (analytic->function, analytic->option, domain_key_value_domain (analytic->domain),
				    domain_key_value_domain (xts_argument_domain (&analytic->operand)), plan);
}

/*
 * xts_arith_decided () - CBRD-27583: what an addition, subtraction, multiplication or division makes of its
 *   operands' domains (domain_resolve_operand_coercion): an int, kind | type << 8; DOMAIN_ARITH_UNRESOLVED for an
 *   operand of no fixed domain, which unpack refuses
 */
static int
xts_arith_decided (const ARITH_TYPE * arith)
{
  if (arith->leftptr == NULL || arith->rightptr == NULL || arith->leftptr->domain == NULL
      || TP_DOMAIN_TYPE (arith->leftptr->domain) == DB_TYPE_VARIABLE || arith->rightptr->domain == NULL
      || TP_DOMAIN_TYPE (arith->rightptr->domain) == DB_TYPE_VARIABLE)
    {
      return DOMAIN_ARITH_UNRESOLVED;
    }
  /* the server reads an OBJECT regu's domain as OID (OR_PACK_DOMAIN_OBJECT_TO_OID) */
  const TP_DOMAIN *left = domain_key_value_domain (arith->leftptr->domain);
  const TP_DOMAIN *right = domain_key_value_domain (arith->rightptr->domain);
  const DOMAIN_OPERAND operands[2] = {
    {left, TP_DOMAIN_TYPE (left), -1, false}, {right, TP_DOMAIN_TYPE (right), -1, false}
  };
  DOMAIN_OPERAND_COERCION coercion;
  domain_resolve_operand_coercion (arith->opcode, operands, &coercion);
  return coercion.arith.kind | (coercion.arith.type << 8);
}

/* a LEAD / LAG / NTH_VALUE's offset and default conversions (domain_plan_analytic_offset), from the domains of their
 * regus in the read list */
static void
xts_plan_analytic_offset (const ANALYTIC_TYPE * analytic, const REGU_VARIABLE_LIST read_list,
			  DOMAIN_COERCION_PLAN * plan)
{
  const int read_idx[2] = { analytic->offset_idx, analytic->default_idx };
  const TP_DOMAIN *source[2];
  for (int i = 0; i < 2; i++)
    {
      REGU_VARIABLE_LIST regu = read_list;
      for (int k = read_idx[i]; k > 0 && regu != NULL; k--)
	{
	  regu = regu->next;
	}
      source[i] = regu != NULL ? domain_key_value_domain (regu->value.domain) : NULL;
    }
  domain_plan_analytic_offset (analytic->function, domain_key_value_domain (analytic->domain), source[0], source[1],
			       plan);
}

/* whether an analytic function has an offset and a default: LEAD, LAG, NTH_VALUE */
static bool
xts_analytic_is_offset (const ANALYTIC_TYPE * analytic)
{
  return analytic->function == PT_LEAD || analytic->function == PT_LAG || analytic->function == PT_NTH_VALUE;
}

/* CBRD-27583: each LEAD / LAG / NTH_VALUE's offset and default conversions, a coercion plan, in the order of
 * the analytic evaluations and their functions */
static char *
xts_pack_analytic_offsets (char *ptr, const BUILDLIST_PROC_NODE * node)
{
  for (const ANALYTIC_EVAL_TYPE * eval = node->a_eval_list; eval != NULL; eval = eval->next)
    {
      for (const ANALYTIC_TYPE * analytic = eval->head; analytic != NULL; analytic = analytic->next)
	{
	  if (xts_analytic_is_offset (analytic))
	    {
	      DOMAIN_COERCION_PLAN plan;
	      xts_plan_analytic_offset (analytic, node->a_regu_list, &plan);
	      ptr = xts_pack_coercion_plan (ptr, &plan);
	    }
	}
    }
  return ptr;
}

static int
xts_sizeof_analytic_offsets (const BUILDLIST_PROC_NODE * node)
{
  int size = 0;
  for (const ANALYTIC_EVAL_TYPE * eval = node->a_eval_list; eval != NULL; eval = eval->next)
    {
      for (const ANALYTIC_TYPE * analytic = eval->head; analytic != NULL; analytic = analytic->next)
	{
	  if (xts_analytic_is_offset (analytic))
	    {
	      DOMAIN_COERCION_PLAN plan;
	      xts_plan_analytic_offset (analytic, node->a_regu_list, &plan);
	      size += xts_sizeof_coercion_plan (&plan);
	    }
	}
    }
  return size;
}

/* CBRD-27583: the number of ORDERBY_NUM () < bound of the predicate (xasl_for_each_orderbynum_less_than) and
 * the operand coercion of bound - 1 of each, a coercion plan */
static void
xts_plan_orderbynum_bound (const REGU_VARIABLE * bound, DOMAIN_COERCION_PLAN * plan)
{
  const DOMAIN_OPERAND operands[2] = {
    {NULL, TP_DOMAIN_TYPE (domain_key_value_domain (bound->domain)), -1, false}, {NULL, DB_TYPE_INTEGER, -1, false}
  };
  domain_plan_operand_coercion (T_SUB, operands, plan);
  /* the difference into the bound's domain (qexec_get_orderbynum_upper_bound) */
  domain_plan_coercion_result (plan, domain_key_value_domain (bound->domain));
}

static char *
xts_pack_orderbynum_bounds (char *ptr, const PRED_EXPR * pred)
{
  int count = 0;
  /* *INDENT-OFF* */
  xasl_for_each_orderbynum_less_than (pred, [&count] (const COMP_EVAL_TERM *, const REGU_VARIABLE *) { count++; });
  /* *INDENT-ON* */
  ptr = or_pack_int (ptr, count);
  /* *INDENT-OFF* */
  xasl_for_each_orderbynum_less_than (pred, [&ptr] (const COMP_EVAL_TERM *, const REGU_VARIABLE * bound)
    {
      DOMAIN_COERCION_PLAN plan;
      xts_plan_orderbynum_bound (bound, &plan);
      ptr = xts_pack_coercion_plan (ptr, &plan);
    });
  /* *INDENT-ON* */
  return ptr;
}

static int
xts_sizeof_orderbynum_bounds (const PRED_EXPR * pred)
{
  int size = OR_INT_SIZE;	/* count */
  /* *INDENT-OFF* */
  xasl_for_each_orderbynum_less_than (pred, [&size] (const COMP_EVAL_TERM *, const REGU_VARIABLE * bound)
    {
      DOMAIN_COERCION_PLAN plan;
      xts_plan_orderbynum_bound (bound, &plan);
      size += xts_sizeof_coercion_plan (&plan);
    });
  /* *INDENT-ON* */
  return size;
}

/*
 * xts_pack_key_compares () - CBRD-27583: an index scan's search key bound comparisons (pt_decide_key_compares):
 *   the number of distinct bounds; with any, the key columns, each column's classes and the comparisons of each
 *   ordered pair of them, each bound's flags (merges: the index-side conversion can make keys equal; a non-leaf
 *   comparison), comparisons with the index keys
 *   and classes, then each key range's and the index skip scan's fetch range's bounds (key1 | key2 << 16, 0xFFFF none)
 */
static char *
xts_pack_key_compares (char *ptr, const INDX_INFO * indx_info)
{
  ptr = or_pack_int (ptr, indx_info->n_key_bounds);
  if (indx_info->n_key_bounds == 0)
    {
      return ptr;
    }
  const DOMAIN_KEY_RANGES *ranges = indx_info->key_ranges_compares;
  ptr = or_pack_int (ptr, ranges->n_columns);
  for (int c = 0; c < ranges->n_columns; c++)
    {
      const int n = ranges->n_classes[c];
      ptr = or_pack_int (ptr, n);
      for (int i = 0; i < n * n; i++)
	{
	  ptr = xts_pack_decided_compare (ptr, &ranges->tables[c][i]);
	}
    }
  for (int b = 0; b < indx_info->n_key_bounds; b++)
    {
      const DOMAIN_KEY_BOUND *bound = &indx_info->key_bounds[b];
      const bool nonleaf = bound->nonleaf_compares != bound->compares;
      ptr = or_pack_int (ptr, (bound->merges ? 1 : 0) | (nonleaf ? 2 : 0));
      for (int c = 0; c < bound->n_columns; c++)
	{
	  ptr = xts_pack_decided_compare (ptr, &bound->compares[c]);
	  ptr = or_pack_int (ptr, bound->classes[c]);
	}
      if (nonleaf)
	{
	  ptr = xts_pack_decided_compare (ptr, bound->nonleaf_compares);
	}
    }
  /* *INDENT-OFF* */
  auto bound_pair = [indx_info] (const KEY_RANGE * range)
  {
    const int key1 = range->key1_bound != NULL ? (int) (range->key1_bound - indx_info->key_bounds) : 0xFFFF;
    const int key2 = range->key2_bound != NULL ? (int) (range->key2_bound - indx_info->key_bounds) : 0xFFFF;
    return key1 | (key2 << 16);
  };
  /* *INDENT-ON* */
  for (int i = 0; i < indx_info->key_info.key_cnt; i++)
    {
      ptr = or_pack_int (ptr, bound_pair (&indx_info->key_info.key_ranges[i]));
    }
  if (indx_info->use_iss)
    {
      ptr = or_pack_int (ptr, bound_pair (&indx_info->iss_range));
      ptr = or_pack_int (ptr, bound_pair (&indx_info->iss_bound));
    }
  return ptr;
}

static int
xts_sizeof_key_compares (const INDX_INFO * indx_info)
{
  int size = OR_INT_SIZE;	/* n_key_bounds */
  if (indx_info->n_key_bounds == 0)
    {
      return size;
    }
  const DOMAIN_KEY_RANGES *ranges = indx_info->key_ranges_compares;
  size += OR_INT_SIZE;		/* n_columns */
  for (int c = 0; c < ranges->n_columns; c++)
    {
      const int n = ranges->n_classes[c];
      size += OR_INT_SIZE;
      for (int i = 0; i < n * n; i++)
	{
	  size += xts_sizeof_decided_compare (&ranges->tables[c][i]);
	}
    }
  for (int b = 0; b < indx_info->n_key_bounds; b++)
    {
      const DOMAIN_KEY_BOUND *bound = &indx_info->key_bounds[b];
      size += OR_INT_SIZE;	/* flags */
      for (int c = 0; c < bound->n_columns; c++)
	{
	  size += xts_sizeof_decided_compare (&bound->compares[c]) + OR_INT_SIZE;
	}
      if (bound->nonleaf_compares != bound->compares)
	{
	  size += xts_sizeof_decided_compare (bound->nonleaf_compares);
	}
    }
  size += indx_info->key_info.key_cnt * OR_INT_SIZE + (indx_info->use_iss ? 2 * OR_INT_SIZE : 0);
  return size;
}

/*
 * xts_sizeof_key_info () -
 *   return:
 *   ptr(in)    :
 */
static int
xts_sizeof_key_info (const KEY_INFO * key_info)
{
  int size = 0;

  size += (OR_INT_SIZE		/* key_cnt */
	   + PTR_SIZE		/* key_ranges */
	   + PTR_SIZE		/* key_vals */
	   + OR_INT_SIZE	/* is_constant */
	   + OR_INT_SIZE	/* key_limit_reset */
	   + PTR_SIZE		/* key_limit_l */
	   + PTR_SIZE);		/* key_limit_u */

  return size;
}

/*
 * xts_sizeof_cls_spec_type () -
 *   return:
 *   ptr(in)    :
 */
static int
xts_sizeof_cls_spec_type (const CLS_SPEC_TYPE * cls_spec)
{
  int size = 0;

  size += (PTR_SIZE		/* cls_regu_list_key */
	   + PTR_SIZE		/* cls_regu_list_pred */
	   + PTR_SIZE		/* cls_regu_list_rest */
	   + PTR_SIZE		/* cls_regu_list_range */
	   + PTR_SIZE		/* cls_output_val_list */
	   + PTR_SIZE		/* regu_val_list */
	   + OR_HFID_SIZE	/* hfid */
	   + OR_OID_SIZE	/* cls_oid */
	   + OR_INT_SIZE	/* num_attrs_key */
	   + PTR_SIZE		/* attrids_key */
	   + PTR_SIZE		/* cache_key */
	   + OR_INT_SIZE	/* num_attrs_pred */
	   + PTR_SIZE		/* attrids_pred */
	   + PTR_SIZE		/* cache_pred */
	   + OR_INT_SIZE	/* num_attrs_rest */
	   + PTR_SIZE		/* attrids_rest */
	   + PTR_SIZE		/* cache_rest */
	   + OR_INT_SIZE	/* schema_type */
	   + OR_INT_SIZE	/* num_attrs_reserved */
	   + PTR_SIZE		/* cache_reserved */
	   + PTR_SIZE		/* cls_regu_list_reserved */
	   + PTR_SIZE		/* atrtrids_range */
	   + PTR_SIZE		/* cache_range */
	   + OR_INT_SIZE);	/* num_attrs_range */

  return size;
}

/*
 * xts_sizeof_list_spec_type () -
 *   return:
 *   ptr(in)    :
 */
static int
xts_sizeof_list_spec_type (const LIST_SPEC_TYPE * list_spec)
{
  int size = 0;

  size += (PTR_SIZE		/* list_regu_list_pred */
	   + PTR_SIZE		/* list_regu_list_rest */
	   + PTR_SIZE		/* list_regu_list_build */
	   + PTR_SIZE		/* list_regu_list_probe */
	   + OR_INT_SIZE	/* hash_list_scan_yn */
	   + PTR_SIZE);		/* xasl_node */

  return size;
}

/*
 * xts_sizeof_showstmt_spec_type () -
 *   return:
 *   ptr(in)    :
 */
static int
xts_sizeof_showstmt_spec_type (const SHOWSTMT_SPEC_TYPE * showstmt_spec)
{
  int size = 0;

  size += (OR_INT_SIZE		/* show_type */
	   + PTR_SIZE);		/* arg_list */

  return size;
}

/*
 * xts_sizeof_set_spec_type () -
 *   return:
 *   ptr(in)    :
 */
static int
xts_sizeof_set_spec_type (const SET_SPEC_TYPE * set_spec)
{
  int size = 0;

  size += (PTR_SIZE		/* set_regu_list */
	   + PTR_SIZE);		/* set_ptr */

  return size;
}

/*
 * xts_sizeof_method_spec_type () -
 *   return:
 *   ptr(in)    :
 */
static int
xts_sizeof_method_spec_type (const METHOD_SPEC_TYPE * method_spec)
{
  int size = 0;

  size += (PTR_SIZE		/* method_regu_list */
	   + PTR_SIZE		/* xasl_node */
	   + PTR_SIZE);		/* sig_array */

  return size;
}

/*
 * xts_sizeof_dblink_spec_type () -
 *   return:
 *   ptr(in)    :
 */
static int
xts_sizeof_dblink_spec_type (const DBLINK_SPEC_TYPE * dblink_spec)
{
  int size = 0;

  size += (PTR_SIZE		/* dblink_regu_list_pred */
	   + PTR_SIZE		/* dblink_regu_list_rest */
	   + OR_INT_SIZE	/* corr_key_count */
	   + PTR_SIZE		/* corr_key_regu_list */
	   + OR_INT_SIZE	/* host_var_count */
	   + PTR_SIZE		/* host_var_index */
	   + PTR_SIZE		/* conn_rul */
	   + PTR_SIZE		/* conn_user */
	   + PTR_SIZE		/* conn_password */
	   + PTR_SIZE);		/* conn_sql */

  return size;
}

static int
xts_sizeof_json_table_column_behavior (const json_table_column_behavior * behavior)
{
  int size = OR_INT_SIZE;	// json_table_column_behavior_type

  if (behavior->m_behavior == JSON_TABLE_DEFAULT_VALUE)
    {
      size += OR_VALUE_ALIGNED_SIZE (behavior->m_default_value);
    }

  return size;
}

static int
xts_sizeof (const json_table_column & json_table_column)
{
  int size = 0;

  size += OR_INT_SIZE;		/* m_function */
  size += PTR_SIZE;		/* m_output_value_pointer */

  if (json_table_column.m_function == JSON_TABLE_ORDINALITY)
    {
      // that's all
      return size;
    }

  size += or_packed_domain_size (json_table_column.m_domain, 0);	/* m_domain */
  size += PTR_SIZE;		/* m_path */
  size += PTR_SIZE;		/* m_column_name */

  if (json_table_column.m_function == JSON_TABLE_EXISTS)
    {
      return size;
    }

  size += xts_sizeof_json_table_column_behavior (&json_table_column.m_on_error);
  size += xts_sizeof_json_table_column_behavior (&json_table_column.m_on_empty);

  return size;
}

static int
xts_sizeof (const json_table_node & jtn)
{
  int size = 0;

  size += PTR_SIZE;		// m_path

  size += OR_INT_SIZE;		// m_output_columns_size
  for (size_t i = 0; i < jtn.m_output_columns_size; ++i)
    {
      size += xts_sizeof (jtn.m_output_columns[i]);	// m_output_columns
    }

  size += OR_INT_SIZE;		// m_nested_nodes_size
  for (size_t i = 0; i < jtn.m_nested_nodes_size; ++i)
    {
      size += xts_sizeof (jtn.m_nested_nodes[i]);	// m_nested_nodes
    }

  size += OR_INT_SIZE;		// m_id

  size += OR_INT_SIZE;		// expand type

  return size;
}

/*
 * xts_sizeof_json_table_spec_type () -
 *   return:
 *   ptr(in)    :
 */
static int
xts_sizeof (const json_table_spec_node & json_table_spec)
{
  int size = 0;

  // reguvar needs to be set
  size += (PTR_SIZE		/* regu_var */
	   + OR_INT_SIZE	/* json_table_node number */
    );				/* json_table_node */

  size += xts_sizeof (*json_table_spec.m_root_node);

  return size;
}

/*
 * xts_sizeof_list_id () -
 *   return:xts_process_db_value
 *   ptr(in)    :
 */
static int
xts_sizeof_list_id (const QFILE_LIST_ID * list_id)
{
  int size = 0;

  size = or_listid_length ((void *) list_id);

  return size;
}

/*
 * xts_sizeof_val_list () -
 *   return:
 *   ptr(in)    :
 */
static int
xts_sizeof_val_list (const VAL_LIST * val_list)
{
  int size = 0;
  QPROC_DB_VALUE_LIST p = NULL;

  size += OR_INT_SIZE;		/* val_cnt */

  for (p = val_list->valp; p; p = p->next)
    {
      size += PTR_SIZE;		/* p->val */
      size += or_packed_domain_size (p->dom, true);	/* p->dom */
    }

  return size;
}

/*
 * xts_sizeof_regu_variable () -
 *   return:
 *   ptr(in)    :
 */
static int
xts_sizeof_regu_variable (const REGU_VARIABLE * regu_var)
{
  int size = 0;
  int tmp_size = 0;

  if (regu_var == NULL)
    {
      return 0;
    }

  size += (OR_INT_SIZE		/* type */
	   + (regu_var->type != TYPE_REGU_VAR_LIST ? or_packed_domain_size (regu_var->domain, 0) : 0)	/* domain */
	   + OR_INT_SIZE	/* converts */
	   + OR_INT_SIZE	/* flags */
	   + PTR_SIZE		/* vfetch_to */
	   + PTR_SIZE);		/* REGU_VARIABLE_XASL */
  if (xts_regu_converts (regu_var))
    {
      /* original_domain, conv_mode */
      size += or_packed_domain_size (regu_var->original_domain, 0) + OR_INT_SIZE;
    }

  tmp_size = xts_get_regu_variable_value_size (regu_var);
  if (tmp_size == ER_FAILED)
    {
      return ER_FAILED;
    }
  size += tmp_size;

  return size;
}

/*
 * xts_get_regu_variable_value_size () -
 *   return:
 *   regu_var(in)    :
 */
static int
xts_get_regu_variable_value_size (const REGU_VARIABLE * regu_var)
{
  int size = ER_FAILED;

  assert (regu_var);

  switch (regu_var->type)
    {
    case TYPE_REGU_VAR_LIST:
      size = xts_sizeof_regu_variable_list (regu_var->value.regu_var_list);
      break;

    case TYPE_REGUVAL_LIST:
      size = xts_sizeof_regu_value_list (regu_var->value.reguval_list);
      break;

    case TYPE_DBVAL:
      size = OR_VALUE_ALIGNED_SIZE ((DB_VALUE *) (&regu_var->value.dbval));
      break;

    case TYPE_CONSTANT:
    case TYPE_ORDERBY_NUM:
      size = PTR_SIZE;		/* dbvalptr */
      break;

    case TYPE_INARITH:
    case TYPE_OUTARITH:
      size = PTR_SIZE;		/* arithptr */
      break;

    case TYPE_SP:
      size = PTR_SIZE;		/* sp_ptr */
      break;

    case TYPE_FUNC:
      size = PTR_SIZE;		/* funcp */
      break;

    case TYPE_ATTR_ID:
    case TYPE_SHARED_ATTR_ID:
    case TYPE_CLASS_ATTR_ID:
      size = xts_sizeof_attr_descr (&regu_var->value.attr_descr);
      break;

    case TYPE_LIST_ID:
      size = PTR_SIZE;		/* srlist_id */
      break;

    case TYPE_POSITION:
      size = xts_sizeof_pos_descr (&regu_var->value.pos_descr);
      break;

    case TYPE_POS_VALUE:
      size = OR_INT_SIZE;	/* val_pos */
      break;

    case TYPE_OID:
    case TYPE_CLASSOID:
      size = 0;
      break;
    default:
      xts_Xasl_errcode = ER_QPROC_INVALID_XASLNODE;
    }

  return size;
}

/*
 * xts_sizeof_attr_descr () -
 *   return:
 *   ptr(in)    :
 */
static int
xts_sizeof_attr_descr (const ATTR_DESCR * attr_descr)
{
  int size = 0;

  size += (OR_INT_SIZE		/* id */
	   + OR_INT_SIZE	/* type */
	   + PTR_SIZE);		/* cache_attrinfo */

  return size;
}

/*
 * xts_sizeof_pos_descr () -
 *   return:
 *   ptr(in)    :
 */
static int
xts_sizeof_pos_descr (const QFILE_TUPLE_VALUE_POSITION * position_descr)
{
  int size = 0;

  size += (OR_INT_SIZE		/* pos_no */
	   + or_packed_domain_size (position_descr->dom, 0));	/* type */

  return size;
}

/*
 * xts_sizeof_db_value () -
 *   return:
 *   ptr(in)    :
 */
static int
xts_sizeof_db_value (const DB_VALUE * value)
{
  return or_db_value_size ((DB_VALUE *) value);
}

/*
 * xts_sizeof_arith_type () -
 *   return:
 *   ptr(in)    :
 */
static int
xts_sizeof_arith_type (const ARITH_TYPE * arith)
{
  int size = 0;
  int case_pred_size = 0;

  case_pred_size = ((arith->opcode == T_CASE || arith->opcode == T_DECODE || arith->opcode == T_PREDICATE
		     || arith->opcode == T_IF) ? PTR_SIZE : 0);

  size += (PTR_SIZE		/* next */
	   + PTR_SIZE		/* value */
	   + OR_INT_SIZE	/* operator */
	   + PTR_SIZE		/* leftptr */
	   + PTR_SIZE		/* rightptr */
	   + PTR_SIZE		/* thirdptr */
	   + OR_INT_SIZE	/* misc_operand */
	   + OR_INT_SIZE	/* fails */
	   + case_pred_size	/* case pred */
	   + or_packed_domain_size (arith->domain, 0));

  if (!xts_Index_stream && (arith->opcode == T_FIELD || arith->opcode == T_NULLIF || arith->opcode == T_LEAST
			    || arith->opcode == T_GREATEST))
    {
      const bool field = arith->opcode == T_FIELD;
      const REGU_VARIABLE *const sides[2][2] = {
	{field ? arith->thirdptr : arith->leftptr, field ? arith->leftptr : arith->rightptr},
	{arith->thirdptr, arith->rightptr}
      };
      for (int k = 0; k < (field ? 2 : 1); k++)
	{
	  const int compare_size = xts_sizeof_compare (sides[k][0] != NULL ? sides[k][0]->domain : NULL,
						       sides[k][1] != NULL ? sides[k][1]->domain : NULL);
	  if (compare_size == ER_FAILED)
	    {
	      return ER_FAILED;
	    }
	  size += compare_size;
	}
    }


  if (!xts_Index_stream && arith_decides_arith (arith))
    {
      size += OR_INT_SIZE;	/* decided arith */
    }
  return size;
}

/*
 * xts_sizeof_aggregate_type () -
 *   return:
 *   ptr(in)    :
 */
static int
xts_sizeof_aggregate_type (const AGGREGATE_TYPE * aggregate)
{
  int size = 0;
  int tmp_size = 0;

  size += (or_packed_domain_size (aggregate->domain, 0)	/* domain */
	   + PTR_SIZE		/* next */
	   + PTR_SIZE		/* value */
	   + PTR_SIZE		/* value2 */
	   + OR_INT_SIZE	/* curr_cnt */
	   + OR_INT_SIZE	/* function */
	   + OR_INT_SIZE	/* option */
	   + OR_INT_SIZE	/* opr_dbtype */
	   + OR_INT_SIZE);	/* is_ended */

  tmp_size = xts_sizeof_regu_variable_list (aggregate->operands);
  if (tmp_size == ER_FAILED)
    {
      return ER_FAILED;
    }
  size += tmp_size;

  size += (PTR_SIZE		/* list_id */
	   + OR_INT_SIZE + OR_BTID_ALIGNED_SIZE);

  size += PTR_SIZE;		/* sort_info */

  /* percentile value */
  if (aggregate->function == PT_PERCENTILE_CONT || aggregate->function == PT_PERCENTILE_DISC)
    {
      /* percentile_reguvar */
      size += OR_INT_SIZE;
      if (aggregate->info.percentile.percentile_reguvar != NULL)
	{
	  tmp_size = xts_sizeof_regu_variable (aggregate->info.percentile.percentile_reguvar);
	  if (tmp_size == ER_FAILED)
	    {
	      return ER_FAILED;
	    }

	  size += tmp_size;
	}
    }

  size += OR_INT_SIZE;		/* flag */

  DOMAIN_ACCUMULATOR_PLAN plan;
  xts_plan_aggregate (aggregate, &plan);
  size += xts_sizeof_accumulator_plan (&plan);
  return size;
}

/*
 * xts_sizeof_function_type () -
 *   return:
 *   ptr(in)    :
 */
static int
xts_sizeof_sp_type (const SP_TYPE * sp)
{
  int size = 0;

  size += (PTR_SIZE		/* value */
	   + PTR_SIZE		/* sig */
	   + PTR_SIZE		/* args */
	   + OR_INT_SIZE);	/* num_default_args */

  return size;
}

/*
 * xts_sizeof_function_type () -
 *   return:
 *   ptr(in)    :
 */
static int
xts_sizeof_function_type (const FUNCTION_TYPE * function)
{
  int size = 0;

  size += (PTR_SIZE		/* value */
	   + OR_INT_SIZE	/* ftype */
	   + PTR_SIZE);		/* operand */

  return size;
}

/*
 * xts_sizeof_analytic_type () -
 *   return:
 *   ptr(in)    :
 */
static int
xts_sizeof_analytic_type (const ANALYTIC_TYPE * analytic)
{
  int size = 0;
  int tmp_size = 0;

  size += (or_packed_domain_size (analytic->domain, 0) + PTR_SIZE	/* next */
	   + PTR_SIZE		/* value */
	   + PTR_SIZE		/* value2 */
	   + PTR_SIZE		/* valptr_value */
	   + PTR_SIZE		/* list_id */
	   + OR_INT_SIZE	/* function */
	   + OR_INT_SIZE	/* offset_idx */
	   + OR_INT_SIZE	/* default_idx */
	   + OR_INT_SIZE	/* option */
	   + OR_INT_SIZE	/* opr_dbtype */
	   + OR_INT_SIZE	/* sort_prefix_size */
	   + OR_INT_SIZE	/* sort_list_size */
	   + OR_INT_SIZE	/* flag */
	   + OR_INT_SIZE	/* from_last */
	   + OR_INT_SIZE	/* ignore_nulls */
	   + OR_INT_SIZE);	/* is_const_opr */

  tmp_size = xts_sizeof_regu_variable (&analytic->operand);
  if (tmp_size == ER_FAILED)
    {
      return ER_FAILED;
    }
  size += tmp_size;

  /* percentile value */
  if (analytic->function == PT_PERCENTILE_CONT || analytic->function == PT_PERCENTILE_DISC)
    {
      size += OR_INT_SIZE;
      if (analytic->info.percentile.percentile_reguvar != NULL)
	{
	  tmp_size = xts_sizeof_regu_variable (analytic->info.percentile.percentile_reguvar);
	  if (tmp_size == ER_FAILED)
	    {
	      return ER_FAILED;
	    }

	  size += tmp_size;
	}
    }


  DOMAIN_ACCUMULATOR_PLAN plan;
  xts_plan_analytic (analytic, &plan);
  size += xts_sizeof_accumulator_plan (&plan);
  return size;
}

/*
 * xts_sizeof_analytic_eval_type () -
 *   return:
 *   ptr(in)    :
 */
static int
xts_sizeof_analytic_eval_type (const ANALYTIC_EVAL_TYPE * analytic_eval)
{
  int size = 0;

  size = (PTR_SIZE		/* next */
	  + PTR_SIZE		/* head */
	  + PTR_SIZE		/* sort_list */
	  + OR_INT_SIZE);	/* sort_list_size */
  return size;
}

/*
 * xts_sizeof_srlist_id () -
 *   return:
 *   ptr(in)    :
 */
static int
xts_sizeof_srlist_id (const QFILE_SORTED_LIST_ID * sort_list_id)
{
  int size = 0;

  size += (OR_INT_SIZE		/* sorted */
	   + PTR_SIZE);		/* list_id */

  return size;
}

/*
 * xts_sizeof_sort_list () -
 *   return:
 *   ptr(in)    :
 */
static int
xts_sizeof_sort_list (const SORT_LIST * sort_lis)
{
  int size = 0;
  int tmp_size = 0;

  size += PTR_SIZE;		/* next */

  tmp_size = xts_sizeof_pos_descr (&sort_lis->pos_descr);
  if (tmp_size == ER_FAILED)
    {
      return ER_FAILED;
    }
  size += tmp_size;

  size += (0			/* other (not sent to server) */
	   + OR_INT_SIZE	/* s_order */
	   + OR_INT_SIZE);	/* s_nulls */

  return size;
}

/*
 * xts_sizeof_connectby_proc () -
 *   return:
 *   ptr(in)    :
 */
static int
xts_sizeof_connectby_proc (const CONNECTBY_PROC_NODE * connectby)
{
  int size = 0;

  size += (PTR_SIZE		/* start_with_pred */
	   + PTR_SIZE		/* after_connect_by_pred */
	   + PTR_SIZE		/* input_list_id */
	   + PTR_SIZE		/* start_with_list_id */
	   + PTR_SIZE		/* regu_list_pred */
	   + PTR_SIZE		/* regu_list_rest */
	   + PTR_SIZE		/* prior_val_list */
	   + PTR_SIZE		/* prior_outptr_list */
	   + PTR_SIZE		/* prior_regu_list_pred */
	   + PTR_SIZE		/* prior_regu_list_rest */
	   + PTR_SIZE		/* after_cb_regu_list_pred */
	   + PTR_SIZE		/* after_cb_regu_list_rest */
	   + OR_INT_SIZE);	/* single_table_opt */

  return size;
}

/*
 * xts_sizeof_regu_value_list () -
 *   return:
 *   regu_value_list(in)    :
 */
static int
xts_sizeof_regu_value_list (const REGU_VALUE_LIST * regu_value_list)
{
  int size, tmp_size;
  REGU_VALUE_ITEM *regu_value_item;

  assert (regu_value_list);

  size = tmp_size = 0;

  size += OR_INT_SIZE;
  for (regu_value_item = regu_value_list->regu_list; regu_value_item; regu_value_item = regu_value_item->next)
    {
      tmp_size = xts_get_regu_variable_value_size (regu_value_item->value);

      if (tmp_size == ER_FAILED)
	{
	  return ER_FAILED;
	}

      size += OR_INT_SIZE + tmp_size;	/* OR_INT_SIZE for type */
    }

  return size;
}

/*
 * xts_sizeof_regu_variable_list () -
 *   return: size or ER_FAILED
 *   regu_value_list(in)    :
 */
static int
xts_sizeof_regu_variable_list (const REGU_VARIABLE_LIST regu_var_list)
{
  int size = 0, tmp_size = 0;
  REGU_VARIABLE_LIST regu_var = regu_var_list;

  assert (regu_var_list != NULL);

  size += OR_INT_SIZE;
  while (regu_var)
    {
      tmp_size = xts_get_regu_variable_value_size (&regu_var->value);
      regu_var = regu_var->next;

      if (tmp_size == ER_FAILED)
	{
	  return ER_FAILED;
	}

      size += OR_INT_SIZE + tmp_size;	/* OR_INT_SIZE for type */
    }

  return size;
}

/*
 * xts_mark_ptr_visited () -
 *   return: if successful, return NO_ERROR, otherwise
 *           ER_FAILED and error code is set to xasl_errcode
 *   ptr(in)    : pointer constant to be marked visited
 *   offset(in) : where the node pointed by 'ptr' is stored
 *
 * Note: mark the given pointer constant as visited to avoid
 * duplicated stored of a node which is pointed by more	than one node
 */
static int
xts_mark_ptr_visited (const void *ptr, int offset)
{
  int new_lwm;
  int block_no;

  block_no = xasl_stream_get_ptr_block (ptr);

  new_lwm = xts_Ptr_lwm[block_no];

  if (xts_Ptr_max[block_no] == 0)
    {
      xts_Ptr_max[block_no] = START_PTR_PER_BLOCK;
      xts_Ptr_blocks[block_no] = (XTS_VISITED_PTR *) malloc (sizeof (XTS_VISITED_PTR) * xts_Ptr_max[block_no]);
    }
  else if (xts_Ptr_max[block_no] <= new_lwm)
    {
      xts_Ptr_max[block_no] *= 2;
      xts_Ptr_blocks[block_no] =
	(XTS_VISITED_PTR *) realloc (xts_Ptr_blocks[block_no], sizeof (XTS_VISITED_PTR) * xts_Ptr_max[block_no]);
    }

  if (xts_Ptr_blocks[block_no] == (XTS_VISITED_PTR *) NULL)
    {
      xts_Xasl_errcode = ER_OUT_OF_VIRTUAL_MEMORY;
      return ER_FAILED;
    }

  xts_Ptr_blocks[block_no][new_lwm].ptr = ptr;
  xts_Ptr_blocks[block_no][new_lwm].offset = offset;

  xts_Ptr_lwm[block_no]++;

  return NO_ERROR;
}

/*
 * xts_get_offset_visited_ptr () -
 *   return: if the ptr is already visited, the offset of
 *           position where the node pointed by 'ptr' is stored,
 *           otherwise, ER_FAILED (xasl_errcode is NOT set)
 *   ptr(in)    : pointer constant to be checked if visited or not
 *
 * Note: check if the node pointed by `ptr` is already stored or
 * not to avoid multiple store of the same node
 */
static int
xts_get_offset_visited_ptr (const void *ptr)
{
  int block_no;
  int element_no;

  block_no = xasl_stream_get_ptr_block (ptr);

  if (xts_Ptr_lwm[block_no] <= 0)
    {
      return ER_FAILED;
    }

  for (element_no = 0; element_no < xts_Ptr_lwm[block_no]; element_no++)
    {
      if (ptr == xts_Ptr_blocks[block_no][element_no].ptr)
	{
	  return xts_Ptr_blocks[block_no][element_no].offset;
	}
    }

  return ER_FAILED;
}

/*
 * xts_free_visited_ptrs () -
 *   return:
 *
 * Note: free memory allocated to manage visited ptr constants
 */
static void
xts_free_visited_ptrs (void)
{
  memset (xts_Ptr_lwm, 0x00, sizeof (xts_Ptr_lwm));
}

/*
 * xts_reserve_location_in_stream () -
 *   return: if successful, return the offset of position
 *           where the given item is to be stored, otherwise ER_FAILED
 *           and error code is set to xasl_errcode
 *   size(in)   : # of bytes of the node
 *
 * Note: reserve size bytes in the stream
 */
static int
xts_reserve_location_in_stream (int size)
{
  int needed;
  int grow;

  size = xasl_stream_make_align (size);
  needed = size - (xts_Stream_size - xts_Free_offset_in_stream);

  if (needed >= 0)
    {
      /* expansion is needed */
      grow = needed;

      if (grow < (int) STREAM_EXPANSION_UNIT)
	{
	  grow = STREAM_EXPANSION_UNIT;
	}
      if (grow < (xts_Stream_size / 2))
	{
	  grow = xts_Stream_size / 2;
	}

      int old_size = xts_Stream_size;

      xts_Stream_size += grow;

#if !defined(NDEBUG)
      /* CBRD-29142: in a debug build the buffer always moves when it grows. The old buffer is poisoned before it is
       * freed and the bytes not used yet are poisoned, so a pointer kept into the buffer across a growth, or a
       * location reserved and never written, gives the same wrong stream on every run instead of only when realloc ()
       * happens to move the buffer. */
      char *new_buffer = (char *) malloc (xts_Stream_size);
      if (new_buffer == NULL)
	{
	  /* the old buffer is kept and freed by the caller */
	  xts_Xasl_errcode = ER_OUT_OF_VIRTUAL_MEMORY;
	  return ER_FAILED;
	}
      if (xts_Stream_buffer != NULL)
	{
	  memcpy (new_buffer, xts_Stream_buffer, xts_Free_offset_in_stream);
	  memset (xts_Stream_buffer, XTS_STREAM_POISON, old_size);
	  free_and_init (xts_Stream_buffer);
	}
      memset (new_buffer + xts_Free_offset_in_stream, XTS_STREAM_POISON, xts_Stream_size - xts_Free_offset_in_stream);
      xts_Stream_buffer = new_buffer;
#else /* NDEBUG */
      (void) old_size;

      if (xts_Stream_buffer == NULL)
	{
	  xts_Stream_buffer = (char *) malloc (xts_Stream_size);
	}
      else
	{
	  xts_Stream_buffer = (char *) realloc (xts_Stream_buffer, xts_Stream_size);
	}

      if (xts_Stream_buffer == NULL)
	{
	  xts_Xasl_errcode = ER_OUT_OF_VIRTUAL_MEMORY;
	  return ER_FAILED;
	}
#endif /* NDEBUG */
    }

  /* clear the reserved bytes. A stream can be stored, as the stream of a partition expression is, and the bytes that
   * no packer writes, such as the alignment padding, must not keep what malloc or realloc left in the buffer. */
  memset (xts_Stream_buffer + xts_Free_offset_in_stream, 0, size);

  xts_Free_offset_in_stream += size;
  assert ((xts_Free_offset_in_stream - size) % MAX_ALIGNMENT == 0);

  return (xts_Free_offset_in_stream - size);
}


/*
 * xts_process_regu_variable_list () -
 *   return:
 *   ptr(in):
 *   regu_value_list(in):
 */
static char *
xts_process_regu_variable_list (char *ptr, const REGU_VARIABLE_LIST regu_var_list)
{
  int offset = 0;

  assert (regu_var_list != NULL);

  /* save regu variable list */
  offset = xts_save_regu_variable_list (regu_var_list);
  if (offset == ER_FAILED)
    {
      return NULL;
    }
  ptr = or_pack_int (ptr, offset);

  return ptr;
}

// *INDENT-OFF*
//
// xts_save () - template function to pack structure into XASL stream buffer and save its offset
//
// template T - type having an overload of xts_sizeof and xts_process functions
//
// return : offset
// t (in) :
//
template <typename T>
int static
xts_save (const T &t)
{
  int packed_length;
  char *ptr;

  int offset = xts_get_offset_visited_ptr (&t);
  if (offset != ER_FAILED)
    {
      return offset;
    }

  packed_length = xts_reserve_location_in_stream (xts_sizeof (t));

  offset = xts_reserve_location_in_stream (packed_length);
  if (offset == ER_FAILED || xts_mark_ptr_visited (&t, offset) == ER_FAILED)
    {
      return ER_FAILED;
    }
  ptr = &xts_Stream_buffer[offset];
  ptr = xts_process (ptr, t);

  return offset;
}

template <typename T>
static void
xts_debug_check (const T &t, char *pack_start, const char *pack_end)
{
#if !defined (NDEBUG)

  // check for common mistakes:
  //
  //  1. size underestimation:
  //     buffer overflow may occur
  //
  //  2. pack_end does not match unpack_end
  //     if unpack_end is not same as pack_end, building next structure will start at the wrong offset
  //
  //  3. data consistency
  //     check original data is same as resulted data after pack/unpack
  //

  stx_init_xasl_unpack_info (NULL, xts_Stream_buffer, xts_Stream_size);

  // check sizeof is correct
  std::size_t buf_size = pack_end - pack_start;
  std::size_t estimate_size = xts_sizeof (t);
  assert (buf_size <= estimate_size);   // estimation should be accurate or pessimistic

  // build object from packed data
  T unpack_t;
  char * unpack_end = stx_build (NULL, pack_start, unpack_t);
  if (unpack_end != pack_end)
    {
      // this leads to build corruption
      assert (false);
    }

  if (!xasl_stream_compare (t, unpack_t))
    {
      // data is not consistent
      assert (false);
    }

  xts_debug_clear (unpack_t);

  xasl_unpack_info* unpack_info = get_xasl_unpack_info_ptr (NULL);
  db_private_free_and_init (NULL, unpack_info);
  set_xasl_unpack_info_ptr (NULL, NULL);
#endif // DEBUG
}

template <typename T>
static void
xts_debug_clear (T &t)
{
  t.clear_xasl ();
}

// *INDENT-ON*
