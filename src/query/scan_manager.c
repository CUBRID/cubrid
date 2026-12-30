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
 * scan_manager.c - scan management routines
 */

#ident "$Id$"

#include "config.h"
#include "qfile_tuple_layout.h"

#include <stdio.h>
#include <string.h>
#include <assert.h>
#include <climits>
#include <algorithm>
#include "json_builder.h"

#include "error_manager.h"
#include "memory_private_allocator.hpp"
#include "expr_batch.h"
#include "heap_file.h"
#include "ftab_set.hpp"
#include "fetch.h"
#include "list_file.h"
#include "set_scan.h"
#include "system_parameter.h"
#include "btree_load.h"
#include "perf_monitor.h"
#include "query_manager.h"
#include "query_evaluator.h"
#include "query_opfunc.h"
#include "query_reevaluation.hpp"
#include "regu_var.hpp"
#include "locator_sr.h"
#include "log_lsa.hpp"
#include "object_primitive.h"
#include "object_representation.h"
#include "dbtype.h"
#include "xasl_predicate.hpp"
#include "xasl.h"
#include "query_hash_join.h"
#include "query_hash_scan.h"
#include "runtime_memory.h"
#include "work_memory.h"
#include "statistics.h"
#include "px_scan.hpp"
#include "bit.h"		/* bit64_count_ones */
#include "heap_oos.hpp"

// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

#if !defined(SERVER_MODE)
#define pthread_mutex_init(a, b)
#define pthread_mutex_destroy(a)
#define pthread_mutex_lock(a)	0
#define pthread_mutex_unlock(a)
static int rv;
#endif

/* this macro is used to make sure that heap file identifier is initialized
 * properly that heap file scan routines will work properly.
 */
#define UT_CAST_TO_NULL_HEAP_OID(hfidp,oidp) \
  do \
    { \
      (oidp)->pageid = NULL_PAGEID; \
      (oidp)->volid = (hfidp)->vfid.volid; \
      (oidp)->slotid = NULL_SLOTID; \
    } \
  while (0)

#define GET_NTH_OID(oid_setp, n) ((OID *)((OID *)(oid_setp) + (n)))

/* ISS_RANGE_DETAILS stores information about the two ranges we use
 * interchangeably in Index Skip Scan mode: along with the real range, we
 * use a "fake" one to obtain the next value for the index's first column.
 *
 * ISS_RANGE_DETAILS tries to completely encapsulate one of these ranges, so
 * that whenever the need arises, we can "swap" them. */
typedef struct iss_range_details ISS_RANGE_DETAILS;
struct iss_range_details
{
  int key_cnt;
  KEY_RANGE *key_ranges;
  SCAN_PRED key_pred;
  RANGE_TYPE range_type;
  int part_key_desc;		/* last partial key domain is descending */
};

typedef int QPROC_KEY_VAL_FU (KEY_VAL_RANGE * key_vals, int key_cnt, const DOMAIN_KEY_RANGES * ranges);
typedef SCAN_CODE (*QP_SCAN_FUNC) (THREAD_ENTRY * thread_p, SCAN_ID * s_id);

typedef enum
{
  ROP_NA, ROP_EQ,
  ROP_GE, ROP_GT, ROP_GT_INF, ROP_GT_ADJ,
  ROP_LE, ROP_LT, ROP_LT_INF, ROP_LT_ADJ
} ROP_TYPE;

struct rop_range_struct
{
  ROP_TYPE left;
  ROP_TYPE right;
  RANGE range;
} rop_range_table[] =
{
  {
  ROP_NA, ROP_EQ, NA_NA},
  {
  ROP_GE, ROP_LE, GE_LE},
  {
  ROP_GE, ROP_LT, GE_LT},
  {
  ROP_GT, ROP_LE, GT_LE},
  {
  ROP_GT, ROP_LT, GT_LT},
  {
  ROP_GE, ROP_LT_INF, GE_INF},
  {
  ROP_GT, ROP_LT_INF, GT_INF},
  {
  ROP_GT_INF, ROP_LE, INF_LE},
  {
  ROP_GT_INF, ROP_LT, INF_LT},
  {
  ROP_GT_INF, ROP_LT_INF, INF_INF}
};

static const int rop_range_table_size = sizeof (rop_range_table) / sizeof (struct rop_range_struct);

#if defined(SERVER_MODE)
static pthread_mutex_t scan_Iscan_oid_buf_list_mutex = PTHREAD_MUTEX_INITIALIZER;
#endif

static BTREE_ISCAN_OID_LIST *scan_Iscan_oid_buf_list = NULL;
static int scan_Iscan_oid_buf_list_count = 0;

#define SCAN_ISCAN_OID_BUF_LIST_DEFAULT_SIZE 10

static void scan_init_scan_pred (SCAN_PRED * scan_pred_p, regu_variable_list_node * regu_list, PRED_EXPR * pred_expr,
				 PR_EVAL_FNC pr_eval_fnc);
static void scan_init_scan_attrs (SCAN_ATTRS * scan_attrs_p, int num_attrs, ATTR_ID * attr_ids,
				  HEAP_CACHE_ATTRINFO * attr_cache);
static int scan_empty_indx_cov_list (THREAD_ENTRY * thread_p, INDX_COV * indx_cov);
static int scan_get_index_root_info (THREAD_ENTRY * thread_p, INDX_INFO * indx_info, bool is_max_key_len_needed,
				     BTID_INT * btid_int);
#if !defined (NDEBUG)
static void scan_check_index_key_attrs (THREAD_ENTRY * thread_p, const INDX_INFO * indx_info, const OID * cls_oid);
#endif /* !NDEBUG */
static int scan_init_indx_coverage (THREAD_ENTRY * thread_p, int coverage_enabled, valptr_list_node * output_val_list,
				    regu_variable_list_node * regu_val_list, VAL_DESCR * vd, QUERY_ID query_id,
				    int max_key_len, int func_index_col_id, INDX_COV * indx_cov);
static int scan_alloc_oid_list (BTREE_ISCAN_OID_LIST ** oid_list_p);
static int scan_alloc_iscan_oid_buf_list (BTREE_ISCAN_OID_LIST ** oid_list);
static void scan_free_iscan_oid_buf_list (BTREE_ISCAN_OID_LIST * oid_list);
static void rop_to_range (RANGE * range, ROP_TYPE left, ROP_TYPE right);
static void range_to_rop (ROP_TYPE * left, ROP_TYPE * rightk, RANGE range);
static ROP_TYPE compare_val_op (DB_VALUE * val1, const DOMAIN_KEY_BOUND * bound1, ROP_TYPE op1, DB_VALUE * val2,
				const DOMAIN_KEY_BOUND * bound2, ROP_TYPE op2, int num_index_term,
				const DOMAIN_KEY_RANGES * ranges);
static int eliminate_duplicated_keys (KEY_VAL_RANGE * key_vals, int key_cnt, const DOMAIN_KEY_RANGES * ranges);
static int merge_key_ranges (KEY_VAL_RANGE * key_vals, int key_cnt, const DOMAIN_KEY_RANGES * ranges);
static int reverse_key_list (KEY_VAL_RANGE * key_vals, int key_cnt, const DOMAIN_KEY_RANGES * ranges);
static void scan_sort_keys_in_analytic_order (KEY_VAL_RANGE * key_vals, int key_cnt, const INDX_INFO * indx_info);
static int scan_key_compare_column (DB_VALUE * val1, const DOMAIN_KEY_BOUND * bound1, DB_VALUE * val2,
				    const DOMAIN_KEY_BOUND * bound2, int num_index_term,
				    const DOMAIN_KEY_RANGES * ranges, int *diff_column);
static int check_key_vals (KEY_VAL_RANGE * key_vals, int key_cnt, QPROC_KEY_VAL_FU * chk_fn,
			   const DOMAIN_KEY_RANGES * ranges);
static int scan_dbvals_to_midxkey (THREAD_ENTRY * thread_p, DB_VALUE * retval, bool * indexal,
				   TP_DOMAIN * btree_domainp, int num_term, REGU_VARIABLE * func, VAL_DESCR * vd,
				   int key_minmax, bool is_iss, TP_DOMAIN * key_domain);
/* scan_regu_key_to_index_key is declared in scan_manager.h (used by parallel index scan) */
static int scan_get_index_oidset (THREAD_ENTRY * thread_p, SCAN_ID * s_id, DB_BIGINT * key_limit_upper,
				  DB_BIGINT * key_limit_lower);
static void scan_clear_index_key_vals (INDX_SCAN_ID * isidp);
static void scan_init_scan_id (SCAN_ID * scan_id, bool force_select_lock, SCAN_OPERATION_TYPE scan_op_type, int fixed,
			       int grouped, QPROC_SINGLE_FETCH single_fetch, DB_VALUE * join_dbval,
			       val_list_node * val_list, VAL_DESCR * vd);
static int scan_init_index_key_limit (THREAD_ENTRY * thread_p, INDX_SCAN_ID * isidp, KEY_INFO * key_infop,
				      VAL_DESCR * vd);
static SCAN_CODE scan_next_scan_local (THREAD_ENTRY * thread_p, SCAN_ID * scan_id);
static SCAN_CODE scan_next_heap_scan_rows (THREAD_ENTRY * thread_p, SCAN_ID * scan_id);
static SCAN_CODE scan_heap_next_listed_page (THREAD_ENTRY * thread_p, HEAP_SCAN_ID * hsidp, VPID * vpid_out);
static SCAN_CODE scan_heap_next_listed_row (THREAD_ENTRY * thread_p, HEAP_SCAN_ID * hsidp, RECDES * recdes,
					    int is_peeking);
static int scan_batch_open_internal (THREAD_ENTRY * thread_p, SCAN_ID * scan_id, ACCESS_SPEC_TYPE * spec,
				     XASL_NODE * xasl, cubxasl::aggregate_list_node * agg_list, val_descr * vd,
				     const EXPR_BATCH_GBY_MAP * gby, const valptr_list_node * proj,
				     const EXPR_BATCH_HBUILD_MAP * hbuild, bool cached_ok);
static SCAN_CODE scan_batch_iter_next (THREAD_ENTRY * thread_p, SCAN_ID * scan_id);
static void scan_batch_rewind (THREAD_ENTRY * thread_p, SCAN_ID * scan_id);
static void scan_batch_release_page (THREAD_ENTRY * thread_p, HEAP_SCAN_ID * hsidp);
static int scan_batch_copy_kept (THREAD_ENTRY * thread_p, SCAN_ID * scan_id);
static int scan_batch_row_values (THREAD_ENTRY * thread_p, SCAN_ID * scan_id, EXPR_BATCH_ROW * row);
static void scan_batch_park (THREAD_ENTRY * thread_p, HEAP_SCAN_ID * hsidp);
static void scan_batch_keep_drop (THREAD_ENTRY * thread_p, SCAN_BATCH_KEEP * keep);
static SCAN_BATCH_KEEP *scan_batch_keep_for (THREAD_ENTRY * thread_p, ACCESS_SPEC_TYPE * spec, SCAN_BATCH_KEEP * keep);
static void scan_batch_keep_note (SCAN_BATCH_KEEP * keep, const HEAP_SCAN_ID * hsidp, const EXPR_BATCH_INPUTS * in,
				  bool for_consumer);
static bool scan_batch_keep_matches (const SCAN_BATCH_KEEP * keep, const HEAP_SCAN_ID * hsidp,
				     const EXPR_BATCH_INPUTS * in, bool for_consumer);
static SCAN_CODE scan_next_heap_scan (THREAD_ENTRY * thread_p, SCAN_ID * scan_id);
static SCAN_CODE scan_next_heap_page_scan (THREAD_ENTRY * thread_p, SCAN_ID * scan_id);
static SCAN_CODE scan_next_class_attr_scan (THREAD_ENTRY * thread_p, SCAN_ID * scan_id);
STATIC_INLINE SCAN_CODE scan_next_index_scan (THREAD_ENTRY * thread_p, SCAN_ID * scan_id)
  __attribute__ ((ALWAYS_INLINE));
static SCAN_CODE scan_next_index_key_info_scan (THREAD_ENTRY * thread_p, SCAN_ID * scan_id);
static SCAN_CODE scan_next_index_node_info_scan (THREAD_ENTRY * thread_p, SCAN_ID * scan_id);
static int scan_index_bitmap_start (THREAD_ENTRY * thread_p, SCAN_ID * scan_id);
static void scan_index_bitmap_free (THREAD_ENTRY * thread_p, INDX_SCAN_ID * isidp);
static SCAN_CODE scan_next_index_bitmap (THREAD_ENTRY * thread_p, SCAN_ID * scan_id, FILTER_INFO * data_filter,
					 TRAN_ISOLATION isolation);
STATIC_INLINE SCAN_CODE scan_next_index_lookup_heap (THREAD_ENTRY * thread_p, SCAN_ID * scan_id, INDX_SCAN_ID * isidp,
						     FILTER_INFO * data_filter, TRAN_ISOLATION isolation,
						     RECDES * copy_recdes) __attribute__ ((ALWAYS_INLINE));
static SCAN_CODE scan_next_list_scan (THREAD_ENTRY * thread_p, SCAN_ID * scan_id);
static SCAN_CODE scan_next_showstmt_scan (THREAD_ENTRY * thread_p, SCAN_ID * scan_id);
static SCAN_CODE scan_next_set_scan (THREAD_ENTRY * thread_p, SCAN_ID * scan_id);
static SCAN_CODE scan_next_json_table_scan (THREAD_ENTRY * thread_p, SCAN_ID * scan_id);
static SCAN_CODE scan_next_value_scan (THREAD_ENTRY * thread_p, SCAN_ID * scan_id);
static SCAN_CODE scan_next_method_scan (THREAD_ENTRY * thread_p, SCAN_ID * scan_id);
static SCAN_CODE scan_next_dblink_scan (THREAD_ENTRY * thread_p, SCAN_ID * scan_id);
static SCAN_CODE scan_handle_single_scan (THREAD_ENTRY * thread_p, SCAN_ID * s_id, QP_SCAN_FUNC next_scan);
static SCAN_CODE scan_prev_scan_local (THREAD_ENTRY * thread_p, SCAN_ID * scan_id);
static int scan_init_multi_range_optimization (THREAD_ENTRY * thread_p, MULTI_RANGE_OPT * multi_range_opt,
					       bool use_range_opt, int max_size);
static int scan_dump_key_into_tuple (THREAD_ENTRY * thread_p, INDX_SCAN_ID * iscan_id, DB_VALUE * key, OID * oid,
				     QFILE_TUPLE_RECORD * tplrec);
static int scan_save_range_details (INDX_SCAN_ID * isidp_src, ISS_RANGE_DETAILS * rdp_dest);
static int scan_restore_range_details (ISS_RANGE_DETAILS * rdp_src, INDX_SCAN_ID * isidp_dest);
static SCAN_CODE scan_get_next_iss_value (THREAD_ENTRY * thread_p, SCAN_ID * scan_id, INDX_SCAN_ID * isidp);
static SCAN_CODE call_get_next_index_oidset (THREAD_ENTRY * thread_p, SCAN_ID * scan_id, INDX_SCAN_ID * isidp,
					     bool should_go_to_next_value);
static int scan_key_compare (DB_VALUE * val1, const DOMAIN_KEY_BOUND * bound1, DB_VALUE * val2,
			     const DOMAIN_KEY_BOUND * bound2, int num_index_term, const DOMAIN_KEY_RANGES * ranges);

/* for hash list scan */
static SCAN_CODE scan_build_hash_list_scan (THREAD_ENTRY * thread_p, SCAN_ID * scan_id);
static SCAN_CODE scan_next_hash_list_scan (THREAD_ENTRY * thread_p, SCAN_ID * scan_id);
static SCAN_CODE scan_hash_probe_next (THREAD_ENTRY * thread_p, SCAN_ID * scan_id, QFILE_TUPLE * tuple);
static HASH_METHOD check_hash_list_scan (THREAD_ENTRY * thread_p, LLIST_SCAN_ID * llsidp, int *val_cnt,
					 int hash_list_scan_type);

/*
 * scan_init_iss () - initialize index skip scan structure
 *   return: error code
 *   isidp: pointer to index scan id structure that contains iss structure
 */
int
scan_init_iss (INDX_SCAN_ID * isidp)
{
  DB_VALUE *last_key = NULL;
  INDEX_SKIP_SCAN *iss = NULL;

  if (isidp == NULL)
    {
      assert_release (false);
      er_set (ER_FATAL_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);

      return ER_FAILED;
    }

  iss = &isidp->iss;

  /* initialize iss structure */
  iss->current_op = ISS_OP_NONE;
  iss->skipped_range = NULL;

  if (isidp->indx_info == NULL)
    {
      /* no index info specified so no iss needed */
      iss->use = false;
      return NO_ERROR;
    }

  iss->use = isidp->indx_info->use_iss != 0;

  if (!iss->use)
    {
      /* if not using iss, nothing more to do */
      return NO_ERROR;
    }

  /* assign range */
  iss->skipped_range = &isidp->indx_info->iss_range;

  if (iss->skipped_range->key1 == NULL || iss->skipped_range->key1->value.funcp == NULL
      || iss->skipped_range->key1->value.funcp->operand == NULL
      || iss->skipped_range->key1->value.funcp->operand->value.type != TYPE_DBVAL)
    {
      /* this should never happen */
      assert_release (false);
      er_set (ER_FATAL_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);

      return ER_FAILED;
    }

  /* reset key value */
  last_key = &iss->skipped_range->key1->value.funcp->operand->value.value.dbval;

  if (!DB_IS_NULL (last_key))
    {
      pr_clear_value (last_key);
      db_make_null (last_key);
    }

  return NO_ERROR;
}

/*
 * scan_init_index_scan () - initialize an index scan structure with the
 *			     specified OID buffer
 * return	     : void
 * isidp (in)	     : index scan
 * oid_list (in)     : OID list.
 * mvcc_snapshot(in) : MVCC snapshot
 */
void
scan_init_index_scan (INDX_SCAN_ID * isidp, struct btree_iscan_oid_list *oid_list, MVCC_SNAPSHOT * mvcc_snapshot)
{
  if (isidp == NULL)
    {
      assert (false);
      return;
    }

  isidp->oid_list = oid_list;
  isidp->copy_buf = NULL;
  isidp->copy_buf_len = 0;
  memset ((void *) (&(isidp->indx_cov)), 0, sizeof (INDX_COV));
  isidp->indx_info = NULL;
  memset ((void *) (&(isidp->multi_range_opt)), 0, sizeof (MULTI_RANGE_OPT));
  scan_init_iss (isidp);
  isidp->scan_cache.mvcc_snapshot = mvcc_snapshot;
  isidp->need_count_only = false;
  isidp->check_not_vacuumed = false;
  isidp->not_vacuumed_res = DISK_VALID;
  isidp->parallel_pending = NULL;
  isidp->gby_skip = NULL;
  isidp->bitmap_planned = false;
  isidp->bitmap_keep_page = false;
  isidp->bitmap = NULL;
}

/*
 * scan_save_range_details () - save range details from the index scan id to
 *                              a "backup" iss_range_details structure.
 *    return: error code
 *  rdp_dest: pointer to range details structure to be filled with data from isidp_src
 * isidp_src: pointer to index scan id
 */
static int
scan_save_range_details (INDX_SCAN_ID * isidp_src, ISS_RANGE_DETAILS * rdp_dest)
{
  if (rdp_dest == NULL || isidp_src == NULL || isidp_src->indx_info == NULL)
    {
      assert (false);
      return ER_FAILED;
    }

  rdp_dest->key_cnt = isidp_src->indx_info->key_info.key_cnt;
  rdp_dest->key_ranges = isidp_src->indx_info->key_info.key_ranges;
  rdp_dest->key_pred = isidp_src->key_pred;
  rdp_dest->range_type = isidp_src->indx_info->range_type;
  rdp_dest->part_key_desc = isidp_src->bt_scan.btid_int.part_key_desc;

  return NO_ERROR;
}

/*
 * scan_restore_range_details () - restore range details from the backup
 *                                 structure into the index scan id.
 *     return: error code
 *    rdp_src: pointer to range details structure to be restored
 * isidp_dest: pointer to index scan id to be filled
 *
 * Note:
 * The index scan is reset so that it is considered a brand new scan (for
 * instance, curr_keyno is set to -1 etc.)
 */
static int
scan_restore_range_details (ISS_RANGE_DETAILS * rdp_src, INDX_SCAN_ID * isidp_dest)
{
  if (isidp_dest == NULL || rdp_src == NULL || isidp_dest->indx_info == NULL)
    {
      return ER_FAILED;
    }

  isidp_dest->curr_keyno = -1;
  isidp_dest->indx_info->key_info.key_cnt = rdp_src->key_cnt;

  isidp_dest->indx_info->key_info.key_ranges = rdp_src->key_ranges;
  isidp_dest->key_pred = rdp_src->key_pred;
  isidp_dest->indx_info->range_type = rdp_src->range_type;
  isidp_dest->bt_scan.btid_int.part_key_desc = rdp_src->part_key_desc;

  return NO_ERROR;
}

/*
 * scan_get_next_iss_value () - retrieve the next value to be used in the
 *                              index skip scan: the next value from the
 *                              first column of the index.
 *   return: S_SUCCESS on successfully retrieving the next value
 *           S_ERROR on encountering an error
 *           S_END when the search does not find any "next value" (reached
 *           end of the btree).
 *   thread_p(in):
 *   scan_id (in): scan id
 *   isidp   (in): index scan id
 *
 * Note:
 * This function is called from call_get_next_index_oidset whenever the
 * current value for the first index column is exhausted and we need to go on
 * to the next possible value of C1. It is ONLY called within an index skip
 * scan optimization context (ONLY when isidp->iss.use is TRUE).
 * We call scan_get_index_oidset(), which in turn calls btree_range_search,
 * but first we set the stage: prepare a "fake" range to obtain the next value
 * for C1 (the first column), extract the value that btree_range_search returns
 * inside isidp->iss.dbval, fill in slot 0 of the real range ([C1=?]) with
 * that new value, and restore the real range as if it were ready to be used
 * for the first time.
 */
static SCAN_CODE
scan_get_next_iss_value (THREAD_ENTRY * thread_p, SCAN_ID * scan_id, INDX_SCAN_ID * isidp)
{
  /* we are being called either before any other btree range search, or after somebody finished a real range search and
   * wants to advance to the next value for the first column of the index. */

  INDEX_SKIP_SCAN *iss = NULL;
  DB_VALUE *last_key = NULL;
  ISS_RANGE_DETAILS scan_range_det, fetch_range_det;
  bool descending_skip_key = false;
  bool descending_scan = false;
  int i;

  if (isidp == NULL)
    {
      /* null pointer was passed to function */
      assert_release (false);
      er_set (ER_FATAL_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);

      return S_ERROR;
    }

  if (!isidp->iss.use)
    {
      /* not using iss but function was called; should not be here */
      assert_release (false);
      er_set (ER_FATAL_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);

      return S_ERROR;
    }

  if (isidp->iss.skipped_range == NULL || isidp->iss.skipped_range->key1 == NULL
      || isidp->iss.skipped_range->key1->value.funcp == NULL
      || isidp->iss.skipped_range->key1->value.funcp->operand == NULL
      || isidp->iss.skipped_range->key1->value.funcp->operand->value.type != TYPE_DBVAL)
    {
      /* the fetch range is corrupted; should not be here */
      assert_release (false);
      er_set (ER_FATAL_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);

      return S_ERROR;
    }

  if (isidp->bt_scan.btid_int.key_type == NULL || isidp->bt_scan.btid_int.key_type->setdomain == NULL
      || TP_DOMAIN_TYPE (isidp->bt_scan.btid_int.key_type) != DB_TYPE_MIDXKEY)
    {
      /* key type is not midxkey so this is not a multi-column index; should not be here */
      assert_release (false);
      er_set (ER_FATAL_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);

      return S_ERROR;
    }

  /* populate local variables iss and last_key */
  descending_skip_key = isidp->bt_scan.btid_int.key_type->setdomain->is_desc;
  iss = &isidp->iss;
  last_key = &iss->skipped_range->key1->value.funcp->operand->value.value.dbval;

  if (iss->current_op == ISS_OP_NONE)
    {
      /* first iteration of index skip scan; set up range for fetching first value. key1 might be set but will be
       * ignored for INF_INF range. */
      iss->current_op = ISS_OP_GET_FIRST_KEY;
      iss->skipped_range->range = INF_INF;
    }
  else if (iss->current_op == ISS_OP_DO_RANGE_SEARCH)
    {
      /* find out whether the first column of the index is asc or desc */
      descending_scan = (isidp->bt_scan.use_desc_index ? true : false);
      if (descending_skip_key)
	{
	  descending_scan = !descending_scan;
	}

      if (descending_scan)
	{
	  /* if we're doing a descending scan, we can stop before searching for first_column < NULL since it won't
	   * produce any results */
	  if (DB_IS_NULL (last_key))
	    {
	      pr_clear_value (last_key);
	      db_make_null (last_key);

	      return S_END;
	    }

	  /* set the upper bound to last used key value and lower bound to NULL (i.e. infinity) */
	  iss->skipped_range->key2 = iss->skipped_range->key1;
	  iss->skipped_range->key1 = NULL;
	}

      /* set up ISS state for searching next distinct key */
      iss->current_op = ISS_OP_SEARCH_NEXT_DISTINCT_KEY;
      iss->skipped_range->range = (descending_scan ? INF_LT : GT_INF);
    }
  else
    {
      /* operator is neither ISS_OP_NONE nor ISS_OP_DO_RANGE_SEARCH; we shouldn't be here */
      assert_release (false);
      er_set (ER_FATAL_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);

      return S_ERROR;
    }

  /* populate details structure for the fetch range so we can load it */
  fetch_range_det.key_cnt = 1;
  fetch_range_det.key_ranges = iss->skipped_range;
  fetch_range_det.key_pred.pred_expr = NULL;
  fetch_range_det.key_pred.pr_eval_fnc = NULL;
  fetch_range_det.key_pred.regu_list = NULL;
  fetch_range_det.range_type = R_RANGE;
  fetch_range_det.part_key_desc = descending_skip_key;

  /* save current range details */
  if (scan_save_range_details (isidp, &scan_range_det) != NO_ERROR)
    {
      if (descending_scan)
	{
	  /* return range to initial state before exit */
	  iss->skipped_range->key1 = iss->skipped_range->key2;
	  iss->skipped_range->key2 = NULL;
	}
      return S_ERROR;
    }

  /* load the range we set up for fetching the next key of the first column */
  scan_restore_range_details (&fetch_range_det, isidp);

  isidp->curr_keyno = -1;

  /* run a scan to get next key for first index column; value will be stored in the lower (or higher) bound of the
   * fetch range (i.e. in last_key) */
  if (scan_get_index_oidset (thread_p, scan_id, NULL, NULL) != NO_ERROR)
    {
      if (descending_scan)
	{
	  /* return range to initial state before exit */
	  iss->skipped_range->key1 = iss->skipped_range->key2;
	  iss->skipped_range->key2 = NULL;
	}
      scan_restore_range_details (&scan_range_det, isidp);
      return S_ERROR;
    }

  /* undo bounds swapping if scan is descending */
  if (descending_scan)
    {
      iss->skipped_range->key1 = iss->skipped_range->key2;
      iss->skipped_range->key2 = NULL;
    }

  /* as soon as the scan returned, convert the midxkey dbvalue to real db value (if necessary) */
  if (scan_id->s.isid.oids_count == 0)
    {
      /* no other keys exist; restore scan range and exit */
      scan_restore_range_details (&scan_range_det, isidp);
      return S_END;
    }
  else if (DB_VALUE_DOMAIN_TYPE (last_key) == DB_TYPE_MIDXKEY)
    {
      /* scan_get_index_oidset() returned a midxkey */
      DB_VALUE first_midxkey_val;
      DB_VALUE tmp;
      int ret;

      /* initialize temporary variables */
      db_make_null (&first_midxkey_val);
      db_make_null (&tmp);

      /* put pointer to first value of midxkey into first_midxkey_val */
      ret = pr_midxkey_get_element_nocopy (&last_key->data.midxkey, 0, &first_midxkey_val, NULL, NULL);
      if (ret != NO_ERROR)
	{
	  scan_restore_range_details (&scan_range_det, isidp);
	  return S_ERROR;
	}

      /* first_midxkey_val may hold pointer to first value from last_key, which we actually want to place in last_key.
       * steps: 1. clone first_midxkey_val to a temp variable so we have a DB_VALUE independent of last_key 2. clear
       * last_key (no longer holds important data) 3. clone temp variable to last_key (for later use) 4. clear tmp (we
       * no longer need it) */
      ret = pr_clone_value (&first_midxkey_val, &tmp);
      pr_clear_value (last_key);
      if (ret == NO_ERROR)
	{
	  ret = pr_clone_value (&tmp, last_key);
	}
      pr_clear_value (&tmp);
      pr_clear_value (&first_midxkey_val);
      if (ret != NO_ERROR)
	{
	  scan_restore_range_details (&scan_range_det, isidp);
	  return S_ERROR;
	}
    }

  /* use last_key in scan_range */
  for (i = 0; i < scan_range_det.key_cnt; i++)
    {
      KEY_RANGE *kr = &(scan_range_det.key_ranges[i]);

      if (kr == NULL)
	{
	  continue;
	}

      if (kr->key1 != NULL)
	{
	  assert_release (kr->key1->type == TYPE_FUNC && TP_DOMAIN_TYPE (kr->key1->domain) == DB_TYPE_MIDXKEY);
	  assert_release (kr->key1->value.funcp->operand);

	  if (kr->key1->value.funcp->operand != NULL)
	    {
	      REGU_VARIABLE *regu = &kr->key1->value.funcp->operand->value;

	      /* the skip value is the first index column's: the key writes it under that column's domain */
	      regu->type = TYPE_DBVAL;

	      pr_clear_value (&regu->value.dbval);
	      if (pr_clone_value (last_key, &regu->value.dbval) != NO_ERROR)
		{
		  scan_restore_range_details (&scan_range_det, isidp);
		  return S_ERROR;
		}
	    }
	}

      if (kr->key2 != NULL)
	{
	  assert_release (kr->key2->type == TYPE_FUNC && TP_DOMAIN_TYPE (kr->key2->domain) == DB_TYPE_MIDXKEY);
	  assert_release (kr->key2->value.funcp->operand);

	  if (kr->key2->value.funcp->operand != NULL)
	    {
	      REGU_VARIABLE *regu = &kr->key2->value.funcp->operand->value;

	      regu->type = TYPE_DBVAL;

	      pr_clear_value (&regu->value.dbval);
	      if (pr_clone_value (last_key, &regu->value.dbval) != NO_ERROR)
		{
		  scan_restore_range_details (&scan_range_det, isidp);
		  return S_ERROR;
		}
	    }
	}
    }

  /* restore the range used for normal scanning */
  scan_restore_range_details (&scan_range_det, isidp);

  /* prepare for range search */
  isidp->iss.current_op = ISS_OP_DO_RANGE_SEARCH;
  isidp->curr_keyno = -1;
  scan_id->scan_stats.iss_skips++;

  return S_SUCCESS;
}

/*
 * scan_init_scan_pred () - initialize SCAN_PRED structure
 *   return: none
 */
static void
scan_init_scan_pred (SCAN_PRED * scan_pred_p, regu_variable_list_node * regu_list, PRED_EXPR * pred_expr,
		     PR_EVAL_FNC pr_eval_fnc)
{
  assert (scan_pred_p != NULL);

  scan_pred_p->regu_list = regu_list;
  scan_pred_p->pred_expr = pred_expr;
  scan_pred_p->pr_eval_fnc = pr_eval_fnc;
}

/*
 * scan_init_scan_attrs () - initialize SCAN_ATTRS structure
 *   return: none
 */
static void
scan_init_scan_attrs (SCAN_ATTRS * scan_attrs_p, int num_attrs, ATTR_ID * attr_ids, HEAP_CACHE_ATTRINFO * attr_cache)
{
  assert (scan_attrs_p != NULL);

  scan_attrs_p->num_attrs = num_attrs;
  scan_attrs_p->attr_ids = attr_ids;
  scan_attrs_p->attr_cache = attr_cache;
}

/*
 * scan_empty_indx_cov_list () - empty the key list of a covered index scan for the next keys
 *   return: NO_ERROR, or ER_code
 *   indx_cov(in/out): index coverage data; no scan of the list is open
 *
 * Note: a list that outgrew its memory buffer by more than the temporary file cache keeps is replaced by a new one.
 *	 A list no key went to has no buffer yet (QFILE_FLAG_DEFER_FILE).
 */
static int
scan_empty_indx_cov_list (THREAD_ENTRY * thread_p, INDX_COV * indx_cov)
{
  static const int temp_cache_max_pages = prm_get_integer_value (PRM_ID_MAX_PAGES_IN_TEMP_FILE_CACHE);
  QFILE_LIST_ID *list_id = indx_cov->list_id;

  if (list_id->tfile_vfid == NULL || list_id->page_cnt - list_id->tfile_vfid->membuf_npages <= temp_cache_max_pages)
    {
      return qfile_truncate_list (thread_p, list_id);
    }

  qfile_destroy_list (thread_p, list_id);
  if (qfile_open_list (thread_p, indx_cov->type_list, NULL, indx_cov->query_id, 0, list_id) == NULL)
    {
      int error;

      ASSERT_ERROR_AND_SET (error);
      return error;
    }
  return NO_ERROR;
}

/*
 * scan_init_indx_coverage () - initialize INDX_COV structure
 *   return: error code
 *
 * coverage_enabled(in): true if coverage is enabled
 * output_val_list(in): output val list
 * regu_val_list(in): regu val list
 * vd(in): val descriptor
 * query_id(in): the query id
 * max_key_len(in): the maximum key length
 * indx_cov(in/out): index coverage data
 */
static int
scan_init_indx_coverage (THREAD_ENTRY * thread_p, int coverage_enabled, valptr_list_node * output_val_list,
			 regu_variable_list_node * regu_val_list, VAL_DESCR * vd, QUERY_ID query_id, int max_key_len,
			 int func_index_col_id, INDX_COV * indx_cov)
{
  int err = NO_ERROR;
  int num_membuf_pages = 0;

  if (indx_cov == NULL)
    {
      return ER_FAILED;
    }

  indx_cov->val_descr = vd;
  indx_cov->output_val_list = output_val_list;
  indx_cov->regu_val_list = regu_val_list;
  indx_cov->query_id = query_id;

  if (coverage_enabled == false)
    {
      indx_cov->type_list = NULL;
      indx_cov->list_id = NULL;
      indx_cov->tplrec = NULL;
      indx_cov->lsid = NULL;
      indx_cov->max_tuples = 0;
      indx_cov->func_index_col_id = -1;
      return NO_ERROR;
    }

  indx_cov->func_index_col_id = func_index_col_id;
  indx_cov->type_list =
    (QFILE_TUPLE_VALUE_TYPE_LIST *) db_private_alloc (thread_p, sizeof (QFILE_TUPLE_VALUE_TYPE_LIST));
  if (indx_cov->type_list == NULL)
    {
      err = ER_OUT_OF_VIRTUAL_MEMORY;
      goto exit_on_error;
    }

  if (qdata_get_valptr_type_list (thread_p, output_val_list, indx_cov->type_list) != NO_ERROR)
    {
      err = ER_FAILED;
      goto exit_on_error;
    }
  if (indx_cov->list_id != NULL && indx_cov->list_id->type_list.domp != NULL)
    {
      /* open already, with or without its file */
      qfile_truncate_list (thread_p, indx_cov->list_id);
    }
  else
    {

      /*
       * Covering index scan needs large-size memory buffer in order to decrease
       * the number of times doing stop-and-resume during btree_range_search.
       * To do it, QFILE_FLAG_USE_KEY_BUFFER is introduced. If the flag is set,
       * the list file allocates PRM_INDEX_SCAN_KEY_BUFFER_PAGES pages memory
       * for its memory buffer, which is generally larger than prm_get_integer_value (PRM_ID_TEMP_MEM_BUFFER_PAGES).
       *
       * The buffer is made with the first key that goes to the list (btree_dump_curr_key ()): a block that takes the
       * rows straight from the leaf (qexec_covered_visit ()) or only counts them puts none there.
       */
      indx_cov->list_id =
	qfile_open_list (thread_p, indx_cov->type_list, NULL, query_id, QFILE_FLAG_DEFER_FILE, indx_cov->list_id);
      if (indx_cov->list_id == NULL)
	{
	  err = ER_FAILED;
	  goto exit_on_error;
	}
    }

  num_membuf_pages = qmgr_get_key_buffer_pages ();
  assert (num_membuf_pages > 0);

  if (max_key_len > 0 && num_membuf_pages > 0)
    {
      indx_cov->max_tuples = num_membuf_pages * IO_PAGESIZE / max_key_len;
      indx_cov->max_tuples = MAX (indx_cov->max_tuples, 1);
    }
  else
    {
      indx_cov->max_tuples = IDX_COV_DEFAULT_TUPLES;
    }

  indx_cov->tplrec = (QFILE_TUPLE_RECORD *) db_private_alloc (thread_p, sizeof (QFILE_TUPLE_RECORD));
  if (indx_cov->tplrec == NULL)
    {
      err = ER_OUT_OF_VIRTUAL_MEMORY;
      goto exit_on_error;
    }
  *indx_cov->tplrec = QFILE_TUPLE_RECORD_INITIALIZER;
  qfile_slot_set_layout (indx_cov->tplrec, &indx_cov->list_id->type_list);

  indx_cov->lsid = (QFILE_LIST_SCAN_ID *) db_private_alloc (thread_p, sizeof (QFILE_LIST_SCAN_ID));
  if (indx_cov->lsid == NULL)
    {
      err = ER_OUT_OF_VIRTUAL_MEMORY;
      goto exit_on_error;
    }
  indx_cov->lsid->status = S_CLOSED;

  return NO_ERROR;

exit_on_error:

  if (indx_cov->type_list != NULL)
    {
      if (indx_cov->type_list->domp != NULL)
	{
	  db_private_free_and_init (thread_p, indx_cov->type_list->domp);
	}
      db_private_free_and_init (thread_p, indx_cov->type_list);
    }

  if (indx_cov->list_id != NULL)
    {
      QFILE_FREE_AND_INIT_LIST_ID (indx_cov->list_id);
    }

  if (indx_cov->tplrec != NULL)
    {
      if (indx_cov->tplrec->tpl != NULL)
	{
	  db_private_free_and_init (thread_p, indx_cov->tplrec->tpl);
	}
      db_private_free_and_init (thread_p, indx_cov->tplrec);
    }

  if (indx_cov->lsid != NULL)
    {
      db_private_free_and_init (thread_p, indx_cov->lsid);
    }

  return err;
}

/*
 * scan_init_index_key_limit () - initialize/reset index key limits
 *   return: error code
 */
static int
scan_init_index_key_limit (THREAD_ENTRY * thread_p, INDX_SCAN_ID * isidp, KEY_INFO * key_infop, VAL_DESCR * vd)
{
  bool is_lower_limit_negative = false;
  bool is_null = false;
  int error_code;

  isidp->key_limit_lower = -1;
  isidp->key_limit_upper = -1;

  if (key_infop->key_limit_l == NULL && key_infop->key_limit_u == NULL)
    {
      return NO_ERROR;
    }

  error_code = fetch_key_limits (thread_p, key_infop->key_limit_l, key_infop->key_limit_l_conv, key_infop->key_limit_u,
				 key_infop->key_limit_u_conv, vd, &isidp->key_limit_lower, &isidp->key_limit_upper,
				 &is_null);
  if (error_code != NO_ERROR)
    {
      return error_code;
    }

  if (is_null)
    {
      /* a NULL bound in the rownum predicate matches no row, as in the sequential scan */
      isidp->key_limit_lower = -1;
      isidp->key_limit_upper = 0;
      return NO_ERROR;
    }

  if (key_infop->key_limit_l != NULL && isidp->key_limit_lower < 0)
    {
      /* SELECT * from t where ROWNUM = 0 order by a: this would sometimes get optimized using keylimit, if the
       * circumstances are right. in this case, the lower limit would be "0-1", effectiveley -1. We cannot allow
       * that to happen, since -1 is a special value meaning "there is no lower limit", and certain critical
       * decisions (such as resetting the key limit for multiple ranges) depend on knowing whether or not there is
       * a lower key limit. We set a flag to remember, later on, to "adjust" the key limits such that, if the lower
       * limit is negative, to return no results.
       */
      is_lower_limit_negative = true;
    }

  if (key_infop->key_limit_u != NULL && isidp->key_limit_upper < 0)
    {
      /* Optimizer adopts keylimit optimization.
       * Try to sanitize the upper value — it might have been computed from operations on host variables,
       * which are unpredictable.
       */
      isidp->key_limit_upper = 0;
    }

  if (is_lower_limit_negative && isidp->key_limit_upper > 0)
    {
      /* decrease the upper limit: key_limit_lower is negative */
      isidp->key_limit_upper += isidp->key_limit_lower;
      if (isidp->key_limit_upper < 0)
	{
	  isidp->key_limit_upper = 0;
	}
      isidp->key_limit_lower = 0;	/* reset it to something usable */
    }

  return NO_ERROR;
}

/*
 * scan_alloc_oid_list () - Allocate an index scan OID list.
 *
 * return		  : Error code.
 * oid_buf_p (out)	  : Allocated buffer.
 * oid_buf_capacity (out) : Allocated buffer capacity.
 */
static int
scan_alloc_oid_list (BTREE_ISCAN_OID_LIST ** oid_list_p)
{
  /* Assert expected arguments. */
  assert (oid_list_p != NULL && *oid_list_p == NULL);

  /* Allocate OID list entry. */
  *oid_list_p = (BTREE_ISCAN_OID_LIST *) malloc (sizeof (BTREE_ISCAN_OID_LIST));
  if (*oid_list_p == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (BTREE_ISCAN_OID_LIST));
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }

  /* Allocate OID list buffer. */
  (*oid_list_p)->capacity = ISCAN_OID_BUFFER_CAPACITY / OR_OID_SIZE;
  (*oid_list_p)->oidp = (OID *) malloc ((*oid_list_p)->capacity * OR_OID_SIZE);
  if ((*oid_list_p)->oidp == NULL)
    {
      /* Could not allocate memory. */
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (*oid_list_p)->capacity * OR_OID_SIZE);

      /* Free already allocated. */
      free_and_init (*oid_list_p);
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  /* Allocation successful. */
  /* Initialize other fields. */
  (*oid_list_p)->next_list = NULL;
  (*oid_list_p)->max_oid_cnt = (*oid_list_p)->capacity;
  (*oid_list_p)->oid_cnt = 0;
  return NO_ERROR;
}

/*
 * scan_free_oid_list () - Free an index scan OID list.
 *
 * return		  : void
 */
static void
scan_free_oid_list (BTREE_ISCAN_OID_LIST * oid_list_p)
{
  assert (oid_list_p != NULL);

  if (oid_list_p->oidp != NULL)
    {
      free_and_init (oid_list_p->oidp);
    }
  free_and_init (oid_list_p);
}

/*
 * scan_alloc_iscan_oid_buf_list () - Allocate or use a preallocated buffer for index scan OID list.
 *
 * return	  : Error code.
 * oid_list (out) : Output OID list with allocated buffer, its OID count limit (max_oid_cnt) set and no OID in it.
 *
 * Note: a list kept for reuse has the capacity the parameter gave when it was allocated, and
 *	 index_scan_oid_buffer_size is a server-wide parameter any session may change, so the list may be smaller than
 *	 the parameter asks now: such a list is freed and a new one allocated.  The parameter is read once here, and the
 *	 limit is cut to the capacity, so that a session raising it meanwhile cannot make the limit pass the buffer.
 */
static int
scan_alloc_iscan_oid_buf_list (BTREE_ISCAN_OID_LIST ** oid_list)
{
#if defined (SERVER_MODE)
  int rv;
#endif /* SERVER_MODE */
  int error_code = NO_ERROR;
  int oid_count = ISCAN_OID_BUFFER_COUNT;
  int capacity_needed = MAX (ISCAN_OID_BUFFER_MIN_CAPACITY / OR_OID_SIZE, oid_count);

  /* Assert expected argument. */
  assert (oid_list != NULL && *oid_list == NULL);

  /* Is buffer empty? */
  if (scan_Iscan_oid_buf_list != NULL)
    {
      /* Not empty. */
      /* Protect by mutex and try to get from buffer. */
      rv = pthread_mutex_lock (&scan_Iscan_oid_buf_list_mutex);
      /* Was buffer emptied? */
      if (scan_Iscan_oid_buf_list != NULL)
	{
	  /* Not empty */
	  /* Pop first entry. */
	  *oid_list = scan_Iscan_oid_buf_list;

	  /* Update buffer. */
	  scan_Iscan_oid_buf_list = scan_Iscan_oid_buf_list->next_list;
	  scan_Iscan_oid_buf_list_count--;
	  pthread_mutex_unlock (&scan_Iscan_oid_buf_list_mutex);

	  /* Reset next_list link. */
	  (*oid_list)->next_list = NULL;
	  if ((*oid_list)->capacity >= capacity_needed)
	    {
	      goto set_limit;
	    }
	  /* Allocated before the parameter grew: too small for it now. */
	  scan_free_oid_list (*oid_list);
	  *oid_list = NULL;
	}
      else
	{
	  /* Empty. */
	  pthread_mutex_unlock (&scan_Iscan_oid_buf_list_mutex);
	}
    }

  /* Allocate a new OID list entry. */
  error_code = scan_alloc_oid_list (oid_list);
  if (error_code != NO_ERROR)
    {
      ASSERT_ERROR ();
      return error_code;
    }
  /* Safe guard. */
  assert (*oid_list != NULL);
  assert ((*oid_list)->oidp != NULL);
  assert ((*oid_list)->capacity > 0);

set_limit:
  /* The OID count limit of the scan: what the parameter asks, never past the buffer. */
  (*oid_list)->max_oid_cnt = MIN (oid_count, (*oid_list)->capacity);
  (*oid_list)->oid_cnt = 0;

  /* Success. */
  return NO_ERROR;
}

/*
 * scan_free_iscan_oid_buf_list () - Free OID buffer from OID list of index scan.
 *
 * return	 : Void.
 * oid_list (in) : OID list to free.
 */
static void
scan_free_iscan_oid_buf_list (BTREE_ISCAN_OID_LIST * oid_list)
{
#if defined (SERVER_MODE)
  int rv;
#endif /* SERVER_MODE */

  /* Free entry. */
  rv = pthread_mutex_lock (&scan_Iscan_oid_buf_list_mutex);
  /* Is buffer at its full capacity? */
  if (scan_Iscan_oid_buf_list_count < MAX_NTRANS)
    {
      /* Add oid_list to scan_Iscan_oid_buf_list */
      oid_list->next_list = scan_Iscan_oid_buf_list;
      scan_Iscan_oid_buf_list = oid_list;
      scan_Iscan_oid_buf_list_count++;
    }
  else
    {
      /* Too many buffers, just free it. */
      scan_free_oid_list (oid_list);
    }
  pthread_mutex_unlock (&scan_Iscan_oid_buf_list_mutex);
}

/*
 * rop_to_range () - map left/right to range operator
 *   return:
 *   range(out): full-RANGE operator
 *   left(in): left-side range operator
 *   right(in): right-side range operator
 */
static void
rop_to_range (RANGE * range, ROP_TYPE left, ROP_TYPE right)
{
  int i;

  *range = NA_NA;

  for (i = 0; i < rop_range_table_size; i++)
    {
      if (left == rop_range_table[i].left && right == rop_range_table[i].right)
	{
	  /* found match */
	  *range = rop_range_table[i].range;
	  break;
	}
    }
}

/*
 * range_to_rop () - map range to left/right operator
 *   return:
 *   left(out): left-side range operator
 *   right(out): right-side range operator
 *   range(in): full-RANGE operator
 */
static void
range_to_rop (ROP_TYPE * left, ROP_TYPE * right, RANGE range)
{
  int i;

  *left = ROP_NA;
  *right = ROP_NA;

  for (i = 0; i < rop_range_table_size; i++)
    {
      if (range == rop_range_table[i].range)
	{
	  /* found match */
	  *left = rop_range_table[i].left;
	  *right = rop_range_table[i].right;
	  break;
	}
    }
}

/*
 * scan_key_compare ()
 *   val1(in):
 *   val2(in):
 *   num_index_term(in):
 *   return:
 */
static int
scan_key_compare (DB_VALUE * val1, const DOMAIN_KEY_BOUND * bound1, DB_VALUE * val2, const DOMAIN_KEY_BOUND * bound2,
		  int num_index_term, const DOMAIN_KEY_RANGES * ranges)
{
  int diff_column;

  return scan_key_compare_column (val1, bound1, val2, bound2, num_index_term, ranges, &diff_column);
}

/*
 * scan_key_compare_column () - compare two search keys, as scan_key_compare (), and tell the first column they differ at
 *   return: DB_LT, DB_EQ, DB_GT or DB_UNK
 *   num_index_term(in):
 *   ranges(in):
 *   diff_column(out): the first column the keys differ at (0 for a single-column key)
 */
static int
scan_key_compare_column (DB_VALUE * val1, const DOMAIN_KEY_BOUND * bound1, DB_VALUE * val2,
			 const DOMAIN_KEY_BOUND * bound2, int num_index_term, const DOMAIN_KEY_RANGES * ranges,
			 int *diff_column)
{
  int rc = DB_UNK;

  *diff_column = 0;

  if (val1 == NULL || val2 == NULL)
    {
      assert_release (0);
      return rc;
    }

  if (DB_IS_NULL (val1))
    {
      if (DB_IS_NULL (val2))
	{
	  rc = DB_EQ;
	}
      else
	{
	  rc = DB_LT;
	}
    }
  else if (DB_IS_NULL (val2))
    {
      rc = DB_GT;
    }
  else
    {
      /* two search key bounds' values: the comparisons XASL generation decided for their columns' classes */
      assert (bound1 != NULL && bound2 != NULL && ranges != NULL);
      const DOMAIN_KEY_RANGES_PAIR pair = { ranges, {bound1->classes, bound2->classes} };
      const bool is_midxkey = (DB_VALUE_DOMAIN_TYPE (val1) == DB_TYPE_MIDXKEY);
      /* the sorts of the keys take the answer for an order. A compressed column is at most 255 times larger than in
       * the key; a single column takes memory only when it is converted. */
      cubmem::no_refusal scope (is_midxkey
				? ((size_t) db_get_midxkey (val1)->size + db_get_midxkey (val2)->size) * 256
				: (DB_VALUE_DOMAIN_TYPE (val1) != DB_VALUE_DOMAIN_TYPE (val2)) ? SIZE_MAX : 0);
      if (is_midxkey)
	{
	  rc =
	    pr_midxkey_compare_resolved (db_get_midxkey (val1), db_get_midxkey (val2), 1, 1, num_index_term, NULL,
					 diff_column, NULL, NULL, domain_key_ranges_element_compare, &pair);
	}
      else
	{
	  bool can_compare = true;
	  rc = domain_key_ranges_element_compare (&pair, 0, val1, val2, 1, 1, &can_compare);
	  if (!can_compare && rc != DB_UNK)
	    {
	      /* a conversion failed: tp_value_compare answers by the types' rank, without an error */
	      er_clear ();
	    }
	}
    }

  return rc;
}

/*
 * compare_val_op () - compare two values specified by range operator
 *   return:
 *   val1(in):
 *   op1(in):
 *   val2(in):
 *   op2(in):
 *   num_index_term(in):
 */
static ROP_TYPE
compare_val_op (DB_VALUE * val1, const DOMAIN_KEY_BOUND * bound1, ROP_TYPE op1, DB_VALUE * val2,
		const DOMAIN_KEY_BOUND * bound2, ROP_TYPE op2, int num_index_term, const DOMAIN_KEY_RANGES * ranges)
{
  int rc;

  if (op1 == ROP_GT_INF)	/* val1 is -INF */
    {
      return (op1 == op2) ? ROP_EQ : ROP_LT;
    }
  if (op1 == ROP_LT_INF)	/* val1 is +INF */
    {
      return (op1 == op2) ? ROP_EQ : ROP_GT;
    }
  if (op2 == ROP_GT_INF)	/* val2 is -INF */
    {
      return (op2 == op1) ? ROP_EQ : ROP_GT;
    }
  if (op2 == ROP_LT_INF)	/* val2 is +INF */
    {
      return (op2 == op1) ? ROP_EQ : ROP_LT;
    }

  rc = scan_key_compare (val1, bound1, val2, bound2, num_index_term, ranges);

  if (rc == DB_EQ)
    {
      /* (val1, op1) == (val2, op2) */
      if (op1 == op2)
	{
	  return ROP_EQ;
	}
      if (op1 == ROP_EQ || op1 == ROP_GE || op1 == ROP_LE)
	{
	  if (op2 == ROP_EQ || op2 == ROP_GE || op2 == ROP_LE)
	    {
	      return ROP_EQ;
	    }
	  return (op2 == ROP_GT) ? ROP_LT_ADJ : ROP_GT_ADJ;
	}
      if (op1 == ROP_GT)
	{
	  if (op2 == ROP_EQ || op2 == ROP_GE || op2 == ROP_LE)
	    {
	      return ROP_GT_ADJ;
	    }
	  return (op2 == ROP_LT) ? ROP_GT : ROP_EQ;
	}
      if (op1 == ROP_LT)
	{
	  if (op2 == ROP_EQ || op2 == ROP_GE || op2 == ROP_LE)
	    {
	      return ROP_LT_ADJ;
	    }
	  return (op2 == ROP_GT) ? ROP_LT : ROP_EQ;
	}
    }
  else if (rc == DB_LT)
    {
      /* (val1, op1) < (val2, op2) */
      return ROP_LT;
    }
  else if (rc == DB_GT)
    {
      /* (val1, op1) > (val2, op2) */
      return ROP_GT;
    }

  /* tp_value_compare() returned error? */
  return (rc == DB_EQ) ? ROP_EQ : ROP_NA;
}

/*
 * eliminate_duplicated_keys () - elimnate duplicated key values
 *   return: number of keys, -1 for error
 *   key_vals (in): pointer to array of KEY_VAL_RANGE structure
 *   key_cnt (in): number of keys; size of key_vals
 */
static int
eliminate_duplicated_keys (KEY_VAL_RANGE * key_vals, int key_cnt, const DOMAIN_KEY_RANGES * ranges)
{
  int n;
  KEY_VAL_RANGE *curp, *nextp;

  curp = key_vals;
  nextp = key_vals + 1;
  n = 0;
  while (key_cnt > 1 && n < key_cnt - 1)
    {
      /* tp_value_compare's: a multi-column key over every column (its columns of other domains as resolved) */
      if (scan_key_compare (&curp->key1, curp->key1_bound, &nextp->key1, nextp->key1_bound, -1, ranges) == DB_EQ)
	{
	  pr_clear_value (&nextp->key1);
	  pr_clear_value (&nextp->key2);
	  memmove (nextp, nextp + 1, sizeof (KEY_VAL_RANGE) * (key_cnt - n - 2));
	  key_cnt--;

	  /* the stale tail entry keeps a bitwise duplicate of the key moved down; it must not own the buffer */
	  db_make_null (&key_vals[key_cnt].key1);
	  db_make_null (&key_vals[key_cnt].key2);
	}
      else
	{
	  curp++;
	  nextp++;
	  n++;
	}
    }

  return key_cnt;
}

/*
 * merge_key_ranges () - merge search key ranges
 *   return: number of keys, -1 for error
 *   key_vals (in): pointer to array of KEY_VAL_RANGE structure
 *   key_cnt (in): number of keys; size of key_vals
 */
static int
merge_key_ranges (KEY_VAL_RANGE * key_vals, int key_cnt, const DOMAIN_KEY_RANGES * ranges)
{
  int cur_n, next_n;
  KEY_VAL_RANGE *curp, *nextp;
  ROP_TYPE cur_op1, cur_op2, next_op1, next_op2;
  ROP_TYPE cmp_1, cmp_2, cmp_3, cmp_4;
  bool is_mergeable;

  cmp_1 = cmp_2 = cmp_3 = cmp_4 = ROP_NA;

  /* remove empty key ranges (e.g. a NULL bound) first; they match no key, and merging one would swallow the other
   * range. Keep one if all are empty. */
  cur_n = 0;
  while (key_cnt > 1 && cur_n < key_cnt)
    {
      curp = key_vals + cur_n;
      if (curp->range == NA_NA)
	{
	  pr_clear_value (&curp->key1);
	  pr_clear_value (&curp->key2);
	  memmove (curp, curp + 1, sizeof (KEY_VAL_RANGE) * (key_cnt - cur_n - 1));
	  key_cnt--;

	  /* the stale tail entry keeps a bitwise duplicate of the key moved down; it must not own the buffer */
	  db_make_null (&key_vals[key_cnt].key1);
	  db_make_null (&key_vals[key_cnt].key2);
	}
      else
	{
	  cur_n++;
	}
    }

  curp = key_vals;
  cur_n = 0;
  while (key_cnt > 1 && cur_n < key_cnt - 1)
    {
      range_to_rop (&cur_op1, &cur_op2, curp->range);

      nextp = curp + 1;
      next_n = cur_n + 1;
      while (next_n < key_cnt)
	{
	  range_to_rop (&next_op1, &next_op2, nextp->range);

	  /* check if the two key ranges are mergable */
	  is_mergeable = true;	/* init */
	  cmp_1 = cmp_2 = cmp_3 = cmp_4 = ROP_NA;

	  if (is_mergeable == true)
	    {
	      cmp_1 = compare_val_op (&curp->key2, curp->key2_bound, cur_op2, &nextp->key1, nextp->key1_bound, next_op1,
				      curp->num_index_term, ranges);
	      if (cmp_1 == ROP_NA || cmp_1 == ROP_LT)
		{
		  is_mergeable = false;	/* error or disjoint */
		}
	    }

	  if (is_mergeable == true)
	    {
	      cmp_2 = compare_val_op (&curp->key1, curp->key1_bound, cur_op1, &nextp->key2, nextp->key2_bound, next_op2,
				      curp->num_index_term, ranges);
	      if (cmp_2 == ROP_NA || cmp_2 == ROP_GT)
		{
		  is_mergeable = false;	/* error or disjoint */
		}
	    }

	  if (is_mergeable == true)
	    {
	      /* determine the lower bound of the merged key range */
	      cmp_3 = compare_val_op (&curp->key1, curp->key1_bound, cur_op1, &nextp->key1, nextp->key1_bound, next_op1,
				      curp->num_index_term, ranges);
	      if (cmp_3 == ROP_NA)
		{
		  is_mergeable = false;
		}
	    }

	  if (is_mergeable == true)
	    {
	      /* determine the upper bound of the merged key range */
	      cmp_4 = compare_val_op (&curp->key2, curp->key2_bound, cur_op2, &nextp->key2, nextp->key2_bound, next_op2,
				      curp->num_index_term, ranges);
	      if (cmp_4 == ROP_NA)
		{
		  is_mergeable = false;
		}
	    }

	  if (is_mergeable == false)
	    {
	      /* they are disjoint */
	      nextp++;
	      next_n++;
	      continue;		/* skip and go ahead */
	    }

	  /* determine the lower bound of the merged key range */
	  if (cmp_3 == ROP_GT_ADJ || cmp_3 == ROP_GT)
	    {
	      pr_clear_value (&curp->key1);
	      curp->key1 = nextp->key1;	/* bitwise copy */
	      curp->key1_bound = nextp->key1_bound;
	      db_make_null (&nextp->key1);
	      cur_op1 = next_op1;
	    }
	  else
	    {
	      pr_clear_value (&nextp->key1);
	    }

	  /* determine the upper bound of the merged key range */
	  if (cmp_4 == ROP_LT || cmp_4 == ROP_LT_ADJ)
	    {
	      pr_clear_value (&curp->key2);
	      curp->key2 = nextp->key2;	/* bitwise copy */
	      curp->key2_bound = nextp->key2_bound;
	      db_make_null (&nextp->key2);
	      cur_op2 = next_op2;
	    }
	  else
	    {
	      pr_clear_value (&nextp->key2);
	    }

	  /* determine the new range type */
	  rop_to_range (&curp->range, cur_op1, cur_op2);
	  /* remove merged one(nextp) */
	  memmove (nextp, nextp + 1, sizeof (KEY_VAL_RANGE) * (key_cnt - next_n - 1));
	  key_cnt--;

	  /* the stale tail entry keeps a bitwise duplicate of the key moved down; it must not own the buffer */
	  db_make_null (&key_vals[key_cnt].key1);
	  db_make_null (&key_vals[key_cnt].key2);

	  /* the merged range may now overlap one skipped as disjoint before it (e.g. k > 7 sorted ahead of
	   * k between 7 and 59 when k < 7 is the current one); check them again */
	  nextp = curp + 1;
	  next_n = cur_n + 1;
	}

      curp++;
      cur_n++;
    }

  return key_cnt;
}

/*
 * check_key_vals () - check key values
 *   return: number of keys, -1 for error
 *   key_vals (in): pointer to array of KEY_VAL_RANGE structure
 *   key_cnt (in): number of keys; size of key_vals
 *   chk_fn (in): check function for key_vals
 */
static int
check_key_vals (KEY_VAL_RANGE * key_vals, int key_cnt, QPROC_KEY_VAL_FU * key_val_fn, const DOMAIN_KEY_RANGES * ranges)
{
  if (key_cnt <= 1)
    {
      return key_cnt;
    }

  /* the comparator carries the bounds' comparisons itself, not a thread-local the sort reads at every comparison;
   * a stable sort keeps the order glibc's merge sort gave equal key values */
  /* *INDENT-OFF* */
  std::stable_sort (key_vals, key_vals + key_cnt,
		    [ranges] (const KEY_VAL_RANGE & a, const KEY_VAL_RANGE & b)
  {
    assert_release (a.num_index_term == b.num_index_term);
    return scan_key_compare (const_cast < DB_VALUE * >(&a.key1), a.key1_bound, const_cast < DB_VALUE * >(&b.key1),
			     b.key1_bound, a.num_index_term, ranges) < 0;
  });
  /* *INDENT-ON* */

  return ((*key_val_fn) (key_vals, key_cnt, ranges));
}

/* shared with parallel index scan: same dedup/merge serial path runs in scan_open_index_scan. */
int
scan_dedup_or_merge_key_ranges (RANGE_TYPE range_type, KEY_VAL_RANGE * key_vals, int key_cnt,
				const DOMAIN_KEY_RANGES * ranges)
{
  if (range_type == R_KEYLIST)
    {
      return check_key_vals (key_vals, key_cnt, eliminate_duplicated_keys, ranges);
    }
  if (range_type == R_RANGELIST)
    {
      return check_key_vals (key_vals, key_cnt, merge_key_ranges, ranges);
    }
  return key_cnt;
}

/*
 * scan_dbvals_to_midxkey () - a multi-column search key from its bound's values
 *   return: NO_ERROR or ER_code
 *
 *   retval (out):
 *   indexable (out):
 *   btree_domainp (in): the B-tree's key domain
 *   num_term (in):
 *   func (in): the bound's F_MIDXKEY
 *   vd (in):
 *   key_minmax (in):
 *   is_iss (in)
 *   key_domain (in): the domain the key is written with: the index's, or the one XASL generation made for a bound
 *		      with a column that keeps its value's own domain (KEY_RANGE.key1_domain / key2_domain)
 *
 * XASL generation decided how each column takes its values (CBRD-27583): a converted column's regu converts them,
 * a kept or as-is column's arrive in its own domain. The range writes them under the key domain's columns, up to a
 * NULL that ends the key (an index skip scan's first column may be NULL) or a maximum string, after which
 * btree_coerce_key fills the index's columns.
 */
static int
scan_dbvals_to_midxkey (THREAD_ENTRY * thread_p, DB_VALUE * retval, bool * indexable, TP_DOMAIN * btree_domainp,
			int num_term, REGU_VARIABLE * func, VAL_DESCR * vd, int key_minmax, bool is_iss,
			TP_DOMAIN * key_domain)
{
  int ret = NO_ERROR;
  DB_MIDXKEY midxkey;
  int idx_ncols = 0, written, i;
  int buf_size;
  regu_variable_list_node *operand;
  const TP_DOMAIN *column;
  const TP_DOMAIN *index_column;	/* the index's column at column's position */
  char *nullmap_ptr;		/* ponter to boundbits */
  OR_BUF buf;
  /* the columns' values, peeked once: most keys have few columns */
  const DB_VALUE *values_buf[16];
  const DB_VALUE **values = values_buf;

  *indexable = false;

  if (TP_DOMAIN_TYPE (func->domain) != DB_TYPE_MIDXKEY || TP_DOMAIN_TYPE (key_domain) != DB_TYPE_MIDXKEY)
    {
      assert (false);
      return ER_FAILED;
    }

  idx_ncols = btree_domainp->precision;
  if (idx_ncols <= 0 || idx_ncols != key_domain->precision)
    {
      assert (false);
      return ER_FAILED;
    }
  if (idx_ncols > (int) (sizeof (values_buf) / sizeof (values_buf[0])))
    {
      values = (const DB_VALUE **) db_private_alloc (thread_p, idx_ncols * sizeof (*values));
      if (values == NULL)
	{
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
    }

  buf_size = 0;
  midxkey.buf = NULL;
  midxkey.min_max_val.position = -1;

  /* each column's value, checked in this order: a NULL ends the key (an index skip scan's first column may be NULL),
   * then the index key type, then a maximum string */
  written = 0;
  for (operand = func->value.funcp->operand, column = key_domain->setdomain, index_column = btree_domainp->setdomain;
       operand != NULL && column != NULL;
       operand = operand->next, column = column->next, index_column = index_column != NULL ? index_column->next : NULL)
    {
      DB_VALUE *val = NULL;
      ret = fetch_peek_dbval (thread_p, &(operand->value), vd, NULL, NULL, NULL, &val);
      if (ret != NO_ERROR)
	{
	  goto err_exit;
	}

      if (DB_IS_NULL (val))
	{
	  if (is_iss && written == 0)
	    {
	      /* If this is INDEX SKIP SCAN we allow the first column to be NULL; it is not written */
	      values[written++] = val;
	      continue;
	    }
	  else
	    {
	      /* to fix multi-column index NULL problem */
	      goto end;
	    }
	}

      const DB_TYPE type = DB_VALUE_DOMAIN_TYPE (val);
      if (!tp_valid_indextype (type))
	{
	  /* named with the index column's type: a kept value's column has the value's own type */
	  assert (index_column != NULL);
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_TP_CANT_COERCE, 2,
		  pr_type_name (TP_DOMAIN_TYPE (index_column != NULL ? index_column : column)), pr_type_name (type));
	  goto err_exit;
	}

      if (TP_IS_STRING_TYPE (type) && val->data.ch.medium.is_max_string)
	{
	  /* oops, we found max: the columns from here are the index's, NULL-filled by btree_coerce_key */
	  midxkey.min_max_val.position = written;
	  midxkey.min_max_val.type = MAX_COLUMN;
	  break;
	}

      /* the value has the type its column is written with: a value of another one would be written as garbage */
      if (type != TP_DOMAIN_TYPE (column) && !(TP_IS_CHAR_TYPE (type) && TP_IS_CHAR_TYPE (TP_DOMAIN_TYPE (column)))
	  && !(type == DB_TYPE_OID && TP_DOMAIN_TYPE (column) == DB_TYPE_OBJECT))
	{
	  ret = domain_unresolved_error (-1, TP_DOMAIN_TYPE (column));
	  goto err_exit;
	}
      /* CBRD-27583: XASL generation planned the column's type for the value; a string of the other kind would
       * be written by the column's writer (a CHAR's pads to the value's precision) */
      assert (type == TP_DOMAIN_TYPE (column) || (type == DB_TYPE_OID && TP_DOMAIN_TYPE (column) == DB_TYPE_OBJECT));

      buf_size += column->type->get_index_size_of_value (val);
      values[written++] = val;
    }

  buf_size += or_multi_header_size (idx_ncols);

  midxkey.buf = (char *) db_private_alloc (thread_p, buf_size);
  if (midxkey.buf == NULL)
    {
      retval->need_clear = false;
      goto err_exit;
    }

  or_init (&buf, midxkey.buf, buf_size);

  nullmap_ptr = midxkey.buf;
  or_multi_clear_header (nullmap_ptr, idx_ncols);

  or_advance (&buf, or_multi_header_size (idx_ncols));

  /* generate multi columns key (values -> midxkey.buf) */
  for (i = 0, column = key_domain->setdomain; i < written; i++, column = column->next)
    {
      const DB_VALUE *val = values[i];

      or_multi_put_element_offset (nullmap_ptr, idx_ncols, CAST_BUFLEN (buf.ptr - buf.buffer), i);

      if (DB_IS_NULL (val))
	{
	  /* There is nothing to write for NULL (an index skip scan's first column). Just make sure the bit is not
	   * set */
	  assert (is_iss && i == 0);
	  assert (or_multi_is_null (nullmap_ptr, i));
	  continue;
	}

      column->type->index_writeval (&buf, (DB_VALUE *) val);
      or_multi_set_not_null (nullmap_ptr, i);
    }

  assert (buf_size == CAST_BUFLEN (buf.ptr - buf.buffer));

  for (i = written; i < idx_ncols; i++)
    {
      assert (or_multi_is_null (nullmap_ptr, i));
      or_multi_put_element_offset (nullmap_ptr, idx_ncols, buf_size, i);
    }

  or_multi_put_size_offset (nullmap_ptr, idx_ncols, buf_size);

  /* Make midxkey DB_VALUE */
  midxkey.size = buf_size;
  midxkey.ncolumns = written;
  midxkey.domain = key_domain;

  ret = db_make_midxkey (retval, &midxkey);
  if (ret != NO_ERROR)
    {
      goto err_exit;
    }

  retval->need_clear = true;

  *indexable = true;

  ret = btree_coerce_key (retval, num_term, btree_domainp, key_minmax);

  if (values != values_buf)
    {
      db_private_free (thread_p, values);
    }

  return ret;

end:
  if (midxkey.buf)
    {
      db_private_free_and_init (thread_p, midxkey.buf);
    }

  if (values != values_buf)
    {
      db_private_free (thread_p, values);
    }

  return ret;

err_exit:

  if (ret == NO_ERROR && (ret = er_errid ()) == NO_ERROR)
    {
      ret = ER_FAILED;
    }

  goto end;
}

/*
 * scan_regu_key_to_index_key:
 */
int
scan_regu_key_to_index_key (THREAD_ENTRY * thread_p, KEY_RANGE * key_ranges, KEY_VAL_RANGE * key_val_range,
			    INDX_SCAN_ID * iscan_id, TP_DOMAIN * btree_domainp, VAL_DESCR * vd, int key_range_idx)
{
  bool indexable = true;
  int key_minmax;
  int curr_key_prefix_length = iscan_id->indx_info->key_prefix_length;
  int count;
  int ret = NO_ERROR;
  DB_TYPE db_type;
  int key_len;
  regu_variable_list_node *requ_list;

  assert ((key_ranges->range >= GE_LE && key_ranges->range <= INF_LT) || (key_ranges->range == EQ_NA));
  assert (!(key_ranges->key1 == NULL && key_ranges->key2 == NULL));

  /* CBRD-27583: how the bounds' values compare */
  key_val_range->key1_bound = key_ranges->key1_bound;
  key_val_range->key2_bound = key_ranges->key2_bound;

  /* TO_DO : fix to move this to XASL generator */
  if (key_ranges->key1)
    {
      if (key_ranges->key1->type == TYPE_FUNC && key_ranges->key1->value.funcp->ftype == F_MIDXKEY)
	{
	  for (requ_list = key_ranges->key1->value.funcp->operand, count = 0; requ_list; requ_list = requ_list->next)
	    {
	      count++;
	    }
	}
      else
	{
	  count = 1;
	}
      key_val_range->num_index_term = count;
    }

  if (key_ranges->key2)
    {
      if (key_ranges->key2->type == TYPE_FUNC && key_ranges->key2->value.funcp->ftype == F_MIDXKEY)
	{
	  for (requ_list = key_ranges->key2->value.funcp->operand, count = 0; requ_list; requ_list = requ_list->next)
	    {
	      count++;
	    }
	}
      else
	{
	  assert_release (key_val_range->num_index_term <= 1);
	  count = 1;
	}
      key_val_range->num_index_term = MAX (key_val_range->num_index_term, count);
    }

  if (key_ranges->key1)
    {
      if (key_ranges->key1->type == TYPE_FUNC && key_ranges->key1->value.funcp->ftype == F_MIDXKEY)
	{
	  if (key_val_range->range == GT_INF || key_val_range->range == GT_LE || key_val_range->range == GT_LT)
	    {
	      key_minmax = BTREE_COERCE_KEY_WITH_MAX_VALUE;
	    }
	  else
	    {
	      key_minmax = BTREE_COERCE_KEY_WITH_MIN_VALUE;
	    }

	  ret =
	    scan_dbvals_to_midxkey (thread_p, &key_val_range->key1, &indexable, btree_domainp,
				    key_val_range->num_index_term, key_ranges->key1, vd, key_minmax, iscan_id->iss.use,
				    key_ranges->key1_domain != NULL ? key_ranges->key1_domain : btree_domainp);
	}
      else
	{
	  ret = fetch_copy_dbval (thread_p, key_ranges->key1, vd, NULL, NULL, NULL, &key_val_range->key1);
	  db_type = DB_VALUE_DOMAIN_TYPE (&key_val_range->key1);
	  /* at scan start, an unindexable value fails whatever the rows, named value first as the B-tree compare does
	   * (a multi-column key's: scan_dbvals_to_midxkey) */
	  if (ret == NO_ERROR && !DB_IS_NULL (&key_val_range->key1) && !tp_valid_indextype (db_type))
	    {
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_TP_CANT_COERCE, 2, pr_type_name (db_type),
		      pr_type_name (TP_DOMAIN_TYPE (btree_domainp)));
	      ret = ER_TP_CANT_COERCE;
	    }

	  if (ret == NO_ERROR && curr_key_prefix_length > 0)
	    {
	      if (TP_IS_CHAR_TYPE (db_type) || TP_IS_BIT_TYPE (db_type))
		{
		  key_len = db_get_string_length (&key_val_range->key1);

		  if (key_len > curr_key_prefix_length)
		    {
		      ret = db_string_truncate (&key_val_range->key1, curr_key_prefix_length);
		      key_val_range->is_truncated = true;
		    }
		}
	    }

	  assert (DB_VALUE_TYPE (&key_val_range->key1) != DB_TYPE_MIDXKEY);
	}

      if (ret != NO_ERROR || indexable == false)
	{
	  key_val_range->range = NA_NA;

	  return ret;
	}
    }

  if (key_ranges->key2)
    {
      if (key_ranges->key2->type == TYPE_FUNC && key_ranges->key2->value.funcp->ftype == F_MIDXKEY)
	{
	  if (key_val_range->range == INF_LT || key_val_range->range == GE_LT || key_val_range->range == GT_LT)
	    {
	      key_minmax = BTREE_COERCE_KEY_WITH_MIN_VALUE;
	    }
	  else
	    {
	      key_minmax = BTREE_COERCE_KEY_WITH_MAX_VALUE;
	    }

	  ret =
	    scan_dbvals_to_midxkey (thread_p, &key_val_range->key2, &indexable, btree_domainp,
				    key_val_range->num_index_term, key_ranges->key2, vd, key_minmax, iscan_id->iss.use,
				    key_ranges->key2_domain != NULL ? key_ranges->key2_domain : btree_domainp);
	}
      else
	{
	  ret = fetch_copy_dbval (thread_p, key_ranges->key2, vd, NULL, NULL, NULL, &key_val_range->key2);

	  db_type = DB_VALUE_DOMAIN_TYPE (&key_val_range->key2);
	  /* as key1's */
	  if (ret == NO_ERROR && !DB_IS_NULL (&key_val_range->key2) && !tp_valid_indextype (db_type))
	    {
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_TP_CANT_COERCE, 2, pr_type_name (db_type),
		      pr_type_name (TP_DOMAIN_TYPE (btree_domainp)));
	      ret = ER_TP_CANT_COERCE;
	    }

	  if (ret == NO_ERROR && curr_key_prefix_length > 0)
	    {
	      if (TP_IS_CHAR_TYPE (db_type) || TP_IS_BIT_TYPE (db_type))
		{
		  key_len = db_get_string_length (&key_val_range->key2);

		  if (key_len > curr_key_prefix_length)
		    {
		      ret = db_string_truncate (&key_val_range->key2, curr_key_prefix_length);
		      key_val_range->is_truncated = true;
		    }
		}
	    }

	  assert (DB_VALUE_TYPE (&key_val_range->key2) != DB_TYPE_MIDXKEY);
	}

      if (ret != NO_ERROR || indexable == false)
	{
	  key_val_range->range = NA_NA;

	  return ret;
	}
    }
  else
    {
      if (key_ranges->key1 == NULL)
	{
	  /* impossible case */
	  assert (false);

	  key_val_range->range = NA_NA;

	  return ER_FAILED;
	}

      if ((iscan_id->indx_info->range_type == R_KEY || iscan_id->indx_info->range_type == R_KEYLIST)
	  && key_ranges->key1->type == TYPE_FUNC && key_ranges->key1->value.funcp->ftype == F_MIDXKEY)
	{
	  assert (key_val_range->range == EQ_NA);
	  ret = pr_clone_value (&key_val_range->key1, &key_val_range->key2);
	  if (ret != NO_ERROR)
	    {
	      key_val_range->range = NA_NA;

	      return ret;
	    }

	  /* Set minmax type opposite to key1 */
	  if (key_val_range->key2.data.midxkey.min_max_val.type == MIN_COLUMN)
	    {
	      key_val_range->key2.data.midxkey.min_max_val.type = MAX_COLUMN;
	    }
	  else
	    {
	      key_val_range->key2.data.midxkey.min_max_val.type = MIN_COLUMN;
	    }
	}
      else
	{
	  ret = pr_clone_value (&key_val_range->key1, &key_val_range->key2);
	  if (ret != NO_ERROR)
	    {
	      key_val_range->range = NA_NA;

	      return ret;
	    }
	}
    }

  if (key_val_range->range == EQ_NA)
    {
      key_val_range->range = GE_LE;
    }

  switch (iscan_id->indx_info->range_type)
    {
    case R_KEY:
    case R_KEYLIST:
      /* When key received as NULL, currently this is assumed an UNBOUND value and no object value in the index is
       * equal to NULL value in the index scan context. They can be equal to NULL only in the "is NULL" context. */

      /* to fix multi-column index NULL problem */
      if (DB_IS_NULL (&key_val_range->key1))
	{
	  key_val_range->range = NA_NA;

	  return ret;
	}
      break;

    case R_RANGE:
    case R_RANGELIST:
      /* When key received as NULL, currently this is assumed an UNBOUND value and no object value in the index is
       * equal to NULL value in the index scan context. They can be equal to NULL only in the "is NULL" context. */
      if (key_val_range->range >= GE_LE && key_val_range->range <= GT_LT)
	{
	  /* to fix multi-column index NULL problem */
	  if (DB_IS_NULL (&key_val_range->key1) || DB_IS_NULL (&key_val_range->key2))
	    {
	      key_val_range->range = NA_NA;

	      return ret;
	    }
	  else
	    {
	      int c = DB_UNK;

	      c = scan_key_compare (&key_val_range->key1, key_val_range->key1_bound, &key_val_range->key2,
				    key_val_range->key2_bound, key_val_range->num_index_term,
				    iscan_id->indx_info->key_ranges_compares);

	      if (c == DB_UNK)
		{
		  /* impossible case */
		  assert_release (false);

		  key_val_range->range = NA_NA;

		  return ER_FAILED;
		}
	      else if (c > 0)
		{
		  key_val_range->range = NA_NA;

		  return ret;
		}
	    }
	}
      else if (key_val_range->range >= GE_INF && key_val_range->range <= GT_INF)
	{
	  /* to fix multi-column index NULL problem */
	  if (DB_IS_NULL (&key_val_range->key1))
	    {
	      key_val_range->range = NA_NA;

	      return ret;
	    }
	}
      else if (key_val_range->range >= INF_LE && key_val_range->range <= INF_LT)
	{
	  /* to fix multi-column index NULL problem */
	  if (DB_IS_NULL (&key_val_range->key2))
	    {
	      key_val_range->range = NA_NA;

	      return ret;
	    }
	}
      break;

    default:
      assert_release (false);
      break;			/* impossible case */
    }

  return ret;
}

/*
 * scan_get_index_oidset () - Fetch the next group of set of object identifiers
 * from the index associated with the scan identifier.
 *   return: NO_ERROR, or ER_code
 *   s_id(in): Scan identifier
 *
 * Note: If you feel the need
 */
/* move the keys the B-tree read and filtered since its last range start into the scan's trace */
static inline void
scan_add_index_key_stats (SCAN_ID * s_id, INDX_SCAN_ID * iscan_id)
{
  s_id->scan_stats.read_keys += iscan_id->bt_scan.read_keys;
  iscan_id->bt_scan.read_keys = 0;
  s_id->scan_stats.qualified_keys += iscan_id->bt_scan.qualified_keys;
  iscan_id->bt_scan.qualified_keys = 0;
}

static int
scan_get_index_oidset (THREAD_ENTRY * thread_p, SCAN_ID * s_id, DB_BIGINT * key_limit_upper,
		       DB_BIGINT * key_limit_lower)
{
  INDX_SCAN_ID *iscan_id;
  FILTER_INFO key_filter;
  indx_info *indx_infop;
  BTREE_SCAN *bts;
  int key_cnt, i;
  KEY_VAL_RANGE *key_vals;
  KEY_RANGE *key_ranges;
  RANGE range, saved_range;
  int ret = NO_ERROR;
  int curr_key_prefix_length;

  /* pointer to INDX_SCAN_ID structure */
  iscan_id = &s_id->s.isid;

  /* pointer to indx_info in INDX_SCAN_ID structure */
  indx_infop = iscan_id->indx_info;
  curr_key_prefix_length = indx_infop->key_prefix_length;

  /* pointer to index scan info. structure */
  bts = &iscan_id->bt_scan;

  /* number of keys */
  if (iscan_id->curr_keyno == -1)	/* very first time */
    {
      key_cnt = indx_infop->key_info.key_cnt;
    }
  else
    {
      if (iscan_id->nl_keep_index)
	{
	  /* the place in the index is kept for a held outer row of a batched join, and the rows joined before it
	   * read no index */
	  assert (false);
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
	  return ER_FAILED;
	}
      key_cnt = iscan_id->key_cnt;
    }

  /* key values */
  key_vals = iscan_id->key_vals;

  /* key ranges */
  key_ranges = indx_infop->key_info.key_ranges;

  if (key_cnt < 1 || !key_vals || !key_ranges)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_INVALID_XASLNODE, 0);
      return ER_FAILED;
    }

  /* if it is the first time of this scan */
  if (iscan_id->curr_keyno == -1 && indx_infop->key_info.key_cnt == key_cnt)
    {
      /* make DB_VALUE key values from KEY_VALS key ranges */
      for (i = 0; i < key_cnt; i++)
	{
	  /* a pass that stopped before its last key's end still holds the keys, and a multi-column key owns a buffer */
	  pr_clear_value (&key_vals[i].key1);
	  pr_clear_value (&key_vals[i].key2);
	  /* initialize DB_VALUE first for error case */
	  key_vals[i].range = NA_NA;
	  db_make_null (&key_vals[i].key1);
	  db_make_null (&key_vals[i].key2);
	  key_vals[i].is_truncated = false;
	  key_vals[i].num_index_term = 0;
	  key_vals[i].key1_bound = key_ranges[i].key1_bound;
	  key_vals[i].key2_bound = key_ranges[i].key2_bound;

	  key_vals[i].range = key_ranges[i].range;
	  if (key_vals[i].range == INF_INF)
	    {
	      continue;
	    }

	  ret =
	    scan_regu_key_to_index_key (thread_p, &key_ranges[i], &key_vals[i], iscan_id, bts->btid_int.key_type,
					s_id->vd, i);

	  if (ret != NO_ERROR)
	    {
	      goto exit_on_error;
	    }

	  assert_release (key_vals[i].num_index_term > 0);
	}

      /* eliminating duplicated keys and merging ranges are required even though the query optimizer does them because
       * the search keys or ranges could be unbound values at optimization step such as join attribute */
      if (indx_infop->range_type == R_KEYLIST)
	{
	  /* eliminate duplicated keys in the search key list */
	  key_cnt = iscan_id->key_cnt = check_key_vals (key_vals, key_cnt, eliminate_duplicated_keys,
							indx_infop->key_ranges_compares);
	}
      else if (indx_infop->range_type == R_RANGELIST)
	{
	  /* merge search key ranges */
	  key_cnt = iscan_id->key_cnt = check_key_vals (key_vals, key_cnt, merge_key_ranges,
							indx_infop->key_ranges_compares);
	}

      /* if is order by skip and first column is descending, the order will be reversed so reverse the key ranges to be
       * desc. */
      if ((indx_infop->range_type == R_KEYLIST || indx_infop->range_type == R_RANGELIST)
	  && ((indx_infop->orderby_desc && indx_infop->orderby_skip)
	      || (indx_infop->groupby_desc && indx_infop->groupby_skip) || iscan_id->min_max_only_desc_pass))
	{
	  /* reverse the key lists if we have a reverse order by or group by which is skipped, or a pass of a min/max only
	   * scan that takes MAX */
	  check_key_vals (key_vals, key_cnt, reverse_key_list, indx_infop->key_ranges_compares);
	}
      else if ((indx_infop->range_type == R_KEYLIST || indx_infop->range_type == R_RANGELIST)
	       && indx_infop->analytic_desc_cols != 0 && key_cnt > 1)
	{
	  /* an analytic sort skipped by this scan is descending on some columns: read the keys in its order */
	  scan_sort_keys_in_analytic_order (key_vals, key_cnt, indx_infop);
	}

      if (key_cnt < 0)
	{
	  goto exit_on_error;
	}

      iscan_id->curr_keyno = 0;
    }

  /*
   * init vars to execute B+tree key range search
   */

  ret = NO_ERROR;
  key_filter =
  {
  &iscan_id->key_pred,
      &iscan_id->key_attrs,
      NULL,
      NULL,
      s_id->val_list,
      s_id->vd,
      &iscan_id->cls_oid, iscan_id->bt_attr_ids, &iscan_id->num_vstr, iscan_id->vstr_ids, iscan_id->bt_num_attrs, -1};

  iscan_id->oids_count = 0;
  key_filter.func_idx_col_id = iscan_id->indx_info->func_idx_col_id;

  if (iscan_id->multi_range_opt.use && iscan_id->multi_range_opt.cnt > 0)
    {
      /* reset any previous results for multiple range optimization */
      int i;

      for (i = 0; i < iscan_id->multi_range_opt.cnt; i++)
	{
	  if (iscan_id->multi_range_opt.top_n_items[i] != NULL)
	    {
	      pr_clear_value (&(iscan_id->multi_range_opt.top_n_items[i]->index_value));
	      db_private_free_and_init (thread_p, iscan_id->multi_range_opt.top_n_items[i]);
	    }
	}

      iscan_id->multi_range_opt.cnt = 0;
    }

  /* if the end of this scan */
  if (iscan_id->curr_keyno > key_cnt)
    {
      return NO_ERROR;
    }
  else
    {
      /* Clear output val list to avoid memory leak. */
      regu_variable_list_node *p;
      for (p = iscan_id->indx_cov.regu_val_list; p; p = p->next)
	{
	  pr_clear_value (p->value.vfetch_to);
	}
    }

  switch (indx_infop->range_type)
    {
    case R_KEY:
      /* key value search */

      /* check prerequisite condition */
      range = key_vals[0].range;

      if (range == NA_NA)
	{
	  /* skip this key value */
	  iscan_id->curr_keyno++;
	  break;
	}

      if (key_cnt != 1)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_INVALID_XASLNODE, 0);
	  goto exit_on_error;
	}

      ret =
	btree_prepare_bts (thread_p, bts, &indx_infop->btid, iscan_id, &key_vals[0], &key_filter,
			   &iscan_id->cls_oid, key_limit_upper, key_limit_lower, true, NULL);
      if (ret != NO_ERROR)
	{
	  assert (er_errid () != NO_ERROR);
	  goto exit_on_error;
	}
      ret = btree_range_scan (thread_p, bts, btree_range_scan_select_visible_oids);
      if (ret != NO_ERROR)
	{
	  assert (er_errid () != NO_ERROR);
	  goto exit_on_error;
	}
      iscan_id->oids_count = bts->n_oids_read_last_iteration;
      assert (iscan_id->oids_count >= 0);

      /* We only want to advance the key ptr if we've exhausted the current crop of oids on the current key. */
      if (BTREE_END_OF_SCAN (bts))
	{
	  iscan_id->curr_keyno++;
	}

      if (iscan_id->multi_range_opt.use)
	{
	  /* with multiple range optimization, we store the only the top N OIDS or index keys: the only valid exit
	   * condition from 'btree_range_search' is when the index scan has reached the end for this key */
	  assert (BTREE_END_OF_SCAN (bts));
	}

      break;

    case R_RANGE:
      /* range search */

      /* check prerequisite condition */
      saved_range = range = key_vals[0].range;

      if (range == NA_NA)
	{
	  /* skip this key value */
	  iscan_id->curr_keyno++;
	  break;
	}

      if (key_cnt != 1 || range < GE_LE || range > INF_INF)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_INVALID_XASLNODE, 0);
	  goto exit_on_error;
	}

      if (range >= GE_INF && range <= GT_INF)
	{
	  pr_clear_value (&key_vals[0].key2);
	  PRIM_SET_NULL (&key_vals[0].key2);
	}

      if (range >= INF_LE && range <= INF_LT)
	{
	  pr_clear_value (&key_vals[0].key1);
	  PRIM_SET_NULL (&key_vals[0].key1);
	}

      if (key_vals[0].is_truncated == true)
	{			/* specially, key value search */
	  range = GE_LE;
	}

      if (range == INF_INF)
	{
	  /* if we reached the key count limit, break */
	  if (iscan_id->curr_keyno >= key_cnt)
	    {
	      iscan_id->curr_keyno++;
	      break;
	    }

	  pr_clear_value (&key_vals[0].key1);
	  pr_clear_value (&key_vals[0].key2);
	  PRIM_SET_NULL (&key_vals[0].key1);
	  PRIM_SET_NULL (&key_vals[0].key2);

	  assert_release (key_vals[0].num_index_term == 0);
	}

      key_vals[0].range = range;
      ret =
	btree_prepare_bts (thread_p, bts, &indx_infop->btid, iscan_id, &key_vals[0], &key_filter,
			   &iscan_id->cls_oid, key_limit_upper, key_limit_lower, true, NULL);
      if (ret != NO_ERROR)
	{
	  assert (er_errid () != NO_ERROR);
	  goto exit_on_error;
	}
      ret = btree_range_scan (thread_p, bts, btree_range_scan_select_visible_oids);
      key_vals[0].range = saved_range;
      if (ret != NO_ERROR)
	{
	  assert (er_errid () != NO_ERROR);
	  goto exit_on_error;
	}
      iscan_id->oids_count = bts->n_oids_read_last_iteration;
      assert (iscan_id->oids_count >= 0);

      /* We only want to advance the key ptr if we've exhausted the current crop of oids on the current key. */
      if (BTREE_END_OF_SCAN (bts))
	{
	  iscan_id->curr_keyno++;
	}

      if (iscan_id->multi_range_opt.use)
	{
	  /* with multiple range optimization, we store the only the top N OIDS or index keys: the only valid exit
	   * condition from 'btree_range_search' is when the index scan has reached the end for this key */
	  assert (BTREE_END_OF_SCAN (bts));
	}
      break;

    case R_KEYLIST:
      /* multiple key value search */

      /* for each key value */
      while (iscan_id->curr_keyno < key_cnt)
	{
	  /* check prerequisite condition */
	  range = key_vals[iscan_id->curr_keyno].range;

	  if (range == NA_NA)
	    {
	      /* skip this key value and continue to the next */
	      iscan_id->curr_keyno++;
	      if (key_limit_upper && !key_limit_lower && indx_infop->key_info.key_limit_reset)
		{
		  if (scan_init_index_key_limit (thread_p, iscan_id, &indx_infop->key_info, s_id->vd) != NO_ERROR)
		    {
		      goto exit_on_error;
		    }
		  *key_limit_upper = iscan_id->key_limit_upper;
		}
	      continue;
	    }

	  ret =
	    btree_prepare_bts (thread_p, bts, &indx_infop->btid, iscan_id, &key_vals[iscan_id->curr_keyno],
			       &key_filter, &iscan_id->cls_oid, key_limit_upper, key_limit_lower, true, NULL);
	  if (ret != NO_ERROR)
	    {
	      assert (er_errid () != NO_ERROR);
	      goto exit_on_error;
	    }
	  ret = btree_range_scan (thread_p, bts, btree_range_scan_select_visible_oids);
	  if (ret != NO_ERROR)
	    {
	      assert (er_errid () != NO_ERROR);
	      goto exit_on_error;
	    }
	  iscan_id->oids_count = bts->n_oids_read_last_iteration;
	  assert (iscan_id->oids_count >= 0);
	  if (iscan_id->gby_skip != NULL && iscan_id->gby_skip->visit != NULL && thread_is_on_trace (thread_p))
	    {
	      /* S1 leaves no OIDs, so every range runs in this call: count its keys before the next range resets them */
	      scan_add_index_key_stats (s_id, iscan_id);
	    }

	  /* We only want to advance the key ptr if we've exhausted the current crop of oids on the current key. */
	  if (BTREE_END_OF_SCAN (bts))
	    {
	      iscan_id->curr_keyno++;
	      /* reset upper key limit, if flag is set */
	      if (key_limit_upper && !key_limit_lower && indx_infop->key_info.key_limit_reset)
		{
		  if (scan_init_index_key_limit (thread_p, iscan_id, &indx_infop->key_info, s_id->vd) != NO_ERROR)
		    {
		      goto exit_on_error;
		    }
		  *key_limit_upper = iscan_id->key_limit_upper;
		}
	    }

	  if (iscan_id->multi_range_opt.use)
	    {
	      /* with multiple range optimization, we store the only the top N OIDS or index keys: the only valid exit
	       * condition from 'btree_range_search' is when the index scan has reached the end for this key */
	      assert (BTREE_END_OF_SCAN (bts));
	      /* continue loop : exhaust all keys in one shot when in multiple range search optimization mode */
	      continue;
	    }
	  if (iscan_id->oids_count > 0)
	    {
	      /* we've got some result */
	      break;
	    }
	}

      break;

    case R_RANGELIST:
      /* multiple range search */

      /* for each key value */
      while (iscan_id->curr_keyno < key_cnt)
	{
	  /* check prerequisite condition */
	  saved_range = range = key_vals[iscan_id->curr_keyno].range;

	  if (range == NA_NA)
	    {
	      /* skip this key value and continue to the next */
	      iscan_id->curr_keyno++;
	      if (key_limit_upper && !key_limit_lower && indx_infop->key_info.key_limit_reset)
		{
		  if (scan_init_index_key_limit (thread_p, iscan_id, &indx_infop->key_info, s_id->vd) != NO_ERROR)
		    {
		      goto exit_on_error;
		    }
		  *key_limit_upper = iscan_id->key_limit_upper;
		}
	      continue;
	    }

	  if (range < GE_LE || range > INF_INF)
	    {
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_INVALID_XASLNODE, 0);
	      goto exit_on_error;
	    }

	  if (range >= GE_INF && range <= GT_INF)
	    {
	      pr_clear_value (&key_vals[iscan_id->curr_keyno].key2);
	      PRIM_SET_NULL (&key_vals[iscan_id->curr_keyno].key2);
	    }

	  if (key_vals[iscan_id->curr_keyno].is_truncated == true)
	    {			/* specially, key value search */
	      range = GE_LE;
	    }

	  if (range >= INF_LE && range <= INF_LT)
	    {
	      pr_clear_value (&key_vals[iscan_id->curr_keyno].key1);
	      PRIM_SET_NULL (&key_vals[iscan_id->curr_keyno].key1);
	    }

	  if (range == INF_INF)
	    {
	      if (key_cnt != 1)
		{
		  assert_release (0);
		  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_INVALID_XASLNODE, 0);
		  goto exit_on_error;
		}

	      /* if we reached the key count limit, break */
	      if (iscan_id->curr_keyno >= key_cnt)
		{
		  iscan_id->curr_keyno++;
		  break;
		}

	      pr_clear_value (&key_vals[0].key1);
	      pr_clear_value (&key_vals[0].key2);
	      PRIM_SET_NULL (&key_vals[0].key1);
	      PRIM_SET_NULL (&key_vals[0].key2);
	    }

	  key_vals[iscan_id->curr_keyno].range = range;
	  ret =
	    btree_prepare_bts (thread_p, bts, &indx_infop->btid, iscan_id, &key_vals[iscan_id->curr_keyno],
			       &key_filter, &iscan_id->cls_oid, key_limit_upper, key_limit_lower, true, NULL);
	  if (ret != NO_ERROR)
	    {
	      assert (er_errid () != NO_ERROR);
	      goto exit_on_error;
	    }
	  ret = btree_range_scan (thread_p, bts, btree_range_scan_select_visible_oids);
	  key_vals[iscan_id->curr_keyno].range = saved_range;
	  if (ret != NO_ERROR)
	    {
	      assert (er_errid () != NO_ERROR);
	      goto exit_on_error;
	    }
	  iscan_id->oids_count = bts->n_oids_read_last_iteration;
	  assert (iscan_id->oids_count >= 0);
	  if (iscan_id->gby_skip != NULL && iscan_id->gby_skip->visit != NULL && thread_is_on_trace (thread_p))
	    {
	      /* S1 leaves no OIDs, so every range runs in this call: count its keys before the next range resets them */
	      scan_add_index_key_stats (s_id, iscan_id);
	    }

	  /* We only want to advance the key ptr if we've exhausted the current crop of oids on the current key. */
	  if (BTREE_END_OF_SCAN (bts))
	    {
	      iscan_id->curr_keyno++;
	      /* reset upper key limit, if flag is set */
	      if (key_limit_upper && !key_limit_lower && indx_infop->key_info.key_limit_reset)
		{
		  if (scan_init_index_key_limit (thread_p, iscan_id, &indx_infop->key_info, s_id->vd) != NO_ERROR)
		    {
		      goto exit_on_error;
		    }
		  *key_limit_upper = iscan_id->key_limit_upper;
		}
	    }

	  if (iscan_id->multi_range_opt.use)
	    {
	      /* with multiple range optimization, we store the only the top N OIDS or index keys: the only valid exit
	       * condition from 'btree_range_search' is when the index scan has reached the end for this key */
	      assert (BTREE_END_OF_SCAN (bts));
	      /* continue loop : exhaust all keys in one shot when in multiple range search optimization mode */
	      continue;
	    }
	  if (iscan_id->oids_count > 0)
	    {
	      /* we've got some result */
	      break;
	    }
	}

      break;

    default:
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_INVALID_XASLNODE, 0);
      goto exit_on_error;

    }

  /* When covering index is used, 'index_scan_in_oid_order' parameter is ignored. */
  if (iscan_id->oid_list != NULL && iscan_id->oid_list->oidp != NULL && iscan_id->oids_count > 1
      && iscan_id->iscan_oid_order == true && iscan_id->need_count_only == false)
    {
      qsort (iscan_id->oid_list->oidp, iscan_id->oids_count, sizeof (OID), oid_compare);
    }

end:

  if (key_limit_upper != NULL && *key_limit_upper == 0)
    {
      /* End scan here! */
      iscan_id->curr_keyno = key_cnt;
    }

  /* if the end of this scan */
  if (iscan_id->curr_keyno == key_cnt)
    {
      for (i = 0; i < key_cnt; i++)
	{
	  pr_clear_value (&key_vals[i].key1);
	  pr_clear_value (&key_vals[i].key2);
	}
      iscan_id->curr_keyno++;	/* to prevent duplicate frees */
    }

  if (thread_is_on_trace (thread_p))
    {
      scan_add_index_key_stats (s_id, iscan_id);
    }

  return ret;

exit_on_error:
  iscan_id->curr_keyno = key_cnt;	/* set as end of this scan */

  ret = (ret == NO_ERROR && (ret = er_errid ()) == NO_ERROR) ? ER_FAILED : ret;
  goto end;
}

/*
 * scan_clear_index_key_vals () - release the search keys a pass of the index scan left on it
 *   isidp (in/out): index scan
 *
 * The pass that reads the last key's end clears them (scan_get_index_oidset ()); a pass that stopped before its last
 * key's end still holds the keys, and a multi-column key owns a buffer. The next pass releases them when it makes the
 * keys afresh, and the end of the scan, which no pass follows, releases them here. Clearing a cleared key does nothing.
 */
static void
scan_clear_index_key_vals (INDX_SCAN_ID * isidp)
{
  KEY_VAL_RANGE *key_vals;
  int i;

  key_vals = isidp->key_vals;
  for (i = 0; i < isidp->key_cnt; i++)
    {
      pr_clear_value (&key_vals[i].key1);
      pr_clear_value (&key_vals[i].key2);
    }
}

/*
 *
 *                    SCAN MANAGEMENT ROUTINES
 *
 */

/*
 * scan_init_scan_id () -
 *   return:
 *   scan_id(out): Scan identifier
 *   mvcc_select_lock_needed(in):
 *   scan_op_type(in): scan operation type
 *   fixed(in):
 *   grouped(in):
 *   single_fetch(in):
 *   join_dbval(in):
 *   val_list(in):
 *   vd(in):
 *
 * Note: If you feel the need
 */
static void
scan_init_scan_id (SCAN_ID * scan_id, bool mvcc_select_lock_needed, SCAN_OPERATION_TYPE scan_op_type, int fixed,
		   int grouped, QPROC_SINGLE_FETCH single_fetch, DB_VALUE * join_dbval, val_list_node * val_list,
		   VAL_DESCR * vd)
{
  scan_id->status = S_OPENED;
  scan_id->position = S_BEFORE;
  scan_id->direction = S_FORWARD;

  scan_id->mvcc_select_lock_needed = mvcc_select_lock_needed;
  /* set by the two openers that reach a row-lock site; every other scan type leaves them off */
  scan_id->upddel_target_scan = false;
  scan_id->lock_ends_with_statement = false;
  scan_id->click_counter_scan = false;
  scan_id->scan_op_type = scan_op_type;
  scan_id->fixed = fixed;

  scan_id->grouped = grouped;	/* is it grouped or single scan? */
  scan_id->qualified_block = false;
  scan_id->single_fetch = single_fetch;
  scan_id->single_fetched = false;
  scan_id->null_fetched = false;
  scan_id->qualification = QPROC_QUALIFIED;

  /* join term */
  scan_id->join_dbval = join_dbval;

  /* value list and descriptor */
  scan_id->val_list = val_list;	/* points to the XASL tree */
  scan_id->vd = vd;		/* set value descriptor pointer */
  scan_id->scan_immediately_stop = false;
}

/*
 * scan_set_upddel_target () - Say whether the row locks this scan takes end with the statement
 *   return: void
 *   thread_p(in): thread entry
 *   scan_id(in/out): the scan being opened
 *   upddel_target_scan(in): the row locks are the statement's (a DELETE/UPDATE target, or a click counter's scan of
 *			   a table FOR UPDATE does not name); kept across a partition switch
 *   click_counter_scan(in): a click counter's scan, which changes no row: its increments decide at the statement end;
 *			   kept across a partition switch
 *   cls_oid(in): the class this scan is on -- the pruned partition, on a partition switch
 *
 * Note: decided per class, since a partition can differ from its root.
 */
static void
scan_set_upddel_target (THREAD_ENTRY * thread_p, SCAN_ID * scan_id, bool upddel_target_scan, bool click_counter_scan,
			const OID * cls_oid)
{
  scan_id->upddel_target_scan = upddel_target_scan;
  scan_id->click_counter_scan = click_counter_scan;
  scan_id->lock_ends_with_statement =
    (upddel_target_scan && cls_oid != NULL && !OID_ISNULL (cls_oid)
     && locator_can_release_row_lock_at_statement_end (thread_p, cls_oid,
						       click_counter_scan ? STMT_ROW_NOT_CHANGED :
						       STMT_ROW_CHANGE_UNCOMMITTED));
}

/*
 * scan_open_heap_scan () -
 *   return: NO_ERROR
 *   scan_id(out): Scan identifier
 *   mvcc_select_lock_needed(in):
 *   scan_op_type(in): scan operation type
 *   fixed(in):
 *   grouped(in):
 *   single_fetch(in):
 *   join_dbval(in):
 *   val_list(in):
 *   vd(in):
 *   cls_oid(in):
 *   hfid(in):
 *   regu_list_pred(in):
 *   pr(in):
 *   regu_list_rest(in):
 *   num_attrs_pred(in):
 *   attrids_pred(in):
 *   cache_pred(in):
 *   num_attrs_rest(in):
 *   attrids_rest(in):
 *   cache_rest(in):
 *   cache_recordinfo(in):
 *   regu_list_recordinfo(in):
 *
 * Note: If you feel the need
 */
int
scan_open_heap_scan (THREAD_ENTRY * thread_p, SCAN_ID * scan_id,
		     /* fields of SCAN_ID */
		     bool mvcc_select_lock_needed, bool upddel_target_scan, bool click_counter_scan,
		     SCAN_OPERATION_TYPE scan_op_type, int fixed, int grouped,
		     QPROC_SINGLE_FETCH single_fetch, DB_VALUE * join_dbval, val_list_node * val_list, VAL_DESCR * vd,
		     /* fields of HEAP_SCAN_ID */
		     OID * cls_oid, HFID * hfid, regu_variable_list_node * regu_list_pred, PRED_EXPR * pr,
		     regu_variable_list_node * regu_list_rest, int num_attrs_pred, ATTR_ID * attrids_pred,
		     HEAP_CACHE_ATTRINFO * cache_pred, int num_attrs_rest, ATTR_ID * attrids_rest,
		     HEAP_CACHE_ATTRINFO * cache_rest, SCAN_TYPE scan_type, DB_VALUE ** cache_recordinfo,
		     regu_variable_list_node * regu_list_recordinfo, bool cached_scan)
{
  /* Guard: this function is shared by S_HEAP_SCAN and S_HEAP_SCAN_RECORD_INFO.
   * Only plain heap scans may activate the cached scan; record-info scans never do,
   * defense-in-depth on top of the caller-side eligibility predicate.
   * Nor does a scan of an MVCC-disabled class (_db_serial, ...): NEXT_VALUE rewrites its row in place, and the same
   * statement must read that row as it is now, not from a copy of the page made before (CBRD-28684). Every heap scan
   * open, a parallel worker's inner scan included, passes here. */
  scan_id->cached_scan = cached_scan && (scan_type == S_HEAP_SCAN) && !mvcc_is_mvcc_disabled_class (cls_oid);

  HEAP_SCAN_ID *hsidp;
  DB_TYPE single_node_type = DB_TYPE_NULL;

  /* scan type is HEAP SCAN or HEAP SCAN RECORD INFO */
  assert (scan_type == S_HEAP_SCAN || scan_type == S_HEAP_SCAN_RECORD_INFO);
  scan_id->type = scan_type;

  /* initialize SCAN_ID structure */
  scan_init_scan_id (scan_id, mvcc_select_lock_needed, scan_op_type, fixed, grouped, single_fetch, join_dbval, val_list,
		     vd);
  scan_set_upddel_target (thread_p, scan_id, upddel_target_scan, click_counter_scan, cls_oid);

  /* initialize HEAP_SCAN_ID structure */
  hsidp = &scan_id->s.hsid;

  /* class object OID */
  COPY_OID (&hsidp->cls_oid, cls_oid);

  /* heap file identifier */
  hsidp->hfid = *hfid;		/* bitwise copy */

  /* OID within the heap */
  UT_CAST_TO_NULL_HEAP_OID (&hsidp->hfid, &hsidp->curr_oid);

  /* scan predicates */
  scan_init_scan_pred (&hsidp->scan_pred, regu_list_pred, pr,
		       ((pr) ? eval_fnc (thread_p, pr, &single_node_type) : NULL));
  /* attribute information from predicates */
  scan_init_scan_attrs (&hsidp->pred_attrs, num_attrs_pred, attrids_pred, cache_pred);

  /* regulator variable list for other than predicates */
  hsidp->rest_regu_list = regu_list_rest;

  /* attribute information from other than predicates */
  scan_init_scan_attrs (&hsidp->rest_attrs, num_attrs_rest, attrids_rest, cache_rest);

  /* flags */
  /* do not reset hsidp->caches_inited here */
  hsidp->scancache_inited = false;
  hsidp->scanrange_inited = false;

  hsidp->cache_recordinfo = cache_recordinfo;
  hsidp->recordinfo_regu_list = regu_list_recordinfo;

  hsidp->batch_plan = NULL;
  hsidp->batch = NULL;
  hsidp->batch_state = 0;
  VPID_SET_NULL (&hsidp->batch_vpid);
  hsidp->batch_started = false;
  hsidp->batch_rowmode = false;
  hsidp->batch_why_not = NULL;
  memset (&hsidp->batch_shape, 0, sizeof (hsidp->batch_shape));
  hsidp->batch_iter = false;
  hsidp->batch_page_more = false;
  hsidp->batch_off_page = false;
  hsidp->batch_pos = 0;
  hsidp->batch_slot = 0;
  hsidp->batch_last_slot = 0;
  hsidp->batch_copy = NULL;
  hsidp->batch_copy_cap = 0;
  hsidp->batch_spec = NULL;
  hsidp->batch_rtf_xasl = NULL;

  hsidp->sector_order = false;	/* the caller hands the page bitmap after the open (scan_heap_scan_set_page_list ()) */
  hsidp->page_list = NULL;
  hsidp->page_list_sect = 0;
  hsidp->page_list_pgoffset = 0;
  VPID_SET_NULL (&hsidp->page_list_vpid);
  hsidp->page_list_build = 0;
  hsidp->ahead_single = false;
  memset (&hsidp->oos_ra, 0, sizeof (hsidp->oos_ra));

  /* sampling pick owned by qexec_prepare_table_sampling (gated by prepared); no re-pick here */

  return NO_ERROR;
}

/*
 * scan_open_heap_page_scan () - Opens a page by page heap scan.
 *
 * return		    : Error code.
 * thread_p (in)	    :
 * scan_id (in)		    :
 * val_list (in)	    :
 * vd (in)		    :
 * cls_oid (in)		    :
 * hfid (in)		    :
 * pr (in)		    :
 * scan_type (in)	    :
 * cache_page_info (in)	    :
 * regu_list_page_info (in) :
 */
int
scan_open_heap_page_scan (THREAD_ENTRY * thread_p, SCAN_ID * scan_id,
			  /* fields of SCAN_ID */
			  val_list_node * val_list, VAL_DESCR * vd,
			  /* fields of HEAP_SCAN_ID */
			  OID * cls_oid, HFID * hfid, PRED_EXPR * pr, SCAN_TYPE scan_type, DB_VALUE ** cache_page_info,
			  regu_variable_list_node * regu_list_page_info)
{
  HEAP_PAGE_SCAN_ID *hpsidp = NULL;
  DB_TYPE single_node_type = DB_TYPE_NULL;

  scan_id->type = scan_type;

  scan_init_scan_id (scan_id, true, S_SELECT, true, false, QPROC_NO_SINGLE_INNER, NULL, val_list, vd);

  hpsidp = &scan_id->s.hpsid;

  COPY_OID (&hpsidp->cls_oid, cls_oid);
  hpsidp->hfid = *hfid;
  hpsidp->cache_page_info = cache_page_info;
  hpsidp->page_info_regu_list = regu_list_page_info;
  scan_init_scan_pred (&hpsidp->scan_pred, NULL, pr, (pr == NULL) ? NULL : eval_fnc (thread_p, pr, &single_node_type));
  VPID_SET_NULL (&hpsidp->curr_vpid);
  return NO_ERROR;
}

/*
 * scan_open_class_attr_scan () -
 *   return: NO_ERROR
 *   scan_id(out): Scan identifier
 *   grouped(in):
 *   single_fetch(in):
 *   join_dbval(in):
 *   val_list(in):
 *   vd(in):
 *   cls_oid(in):
 *   hfid(in):
 *   regu_list_pred(in):
 *   pr(in):
 *   regu_list_rest(in):
 *   num_attrs_pred(in):
 *   attrids_pred(in):
 *   cache_pred(in):
 *   num_attrs_rest(in):
 *   attrids_rest(in):
 *   cache_rest(in):
 *
 * Note: If you feel the need
 */
int
scan_open_class_attr_scan (THREAD_ENTRY * thread_p, SCAN_ID * scan_id,
			   /* fields of SCAN_ID */
			   int grouped, QPROC_SINGLE_FETCH single_fetch, DB_VALUE * join_dbval,
			   val_list_node * val_list, VAL_DESCR * vd,
			   /* fields of HEAP_SCAN_ID */
			   OID * cls_oid, HFID * hfid, regu_variable_list_node * regu_list_pred, PRED_EXPR * pr,
			   regu_variable_list_node * regu_list_rest, int num_attrs_pred, ATTR_ID * attrids_pred,
			   HEAP_CACHE_ATTRINFO * cache_pred, int num_attrs_rest, ATTR_ID * attrids_rest,
			   HEAP_CACHE_ATTRINFO * cache_rest)
{
  HEAP_SCAN_ID *hsidp;
  DB_TYPE single_node_type = DB_TYPE_NULL;

  /* scan type is CLASS ATTR SCAN */
  scan_id->type = S_CLASS_ATTR_SCAN;

  /* initialize SCAN_ID structure */
  /* mvcc_select_lock_needed = false, fixed = true */
  scan_init_scan_id (scan_id, false, S_SELECT, true, grouped, single_fetch, join_dbval, val_list, vd);

  /* initialize HEAP_SCAN_ID structure */
  hsidp = &scan_id->s.hsid;

  /* class object OID */
  COPY_OID (&hsidp->cls_oid, cls_oid);
  /* heap file identifier */
  hsidp->hfid = *hfid;		/* bitwise copy */
  /* OID within the heap */
  UT_CAST_TO_NULL_HEAP_OID (&hsidp->hfid, &hsidp->curr_oid);

  /* scan predicates */
  scan_init_scan_pred (&hsidp->scan_pred, regu_list_pred, pr,
		       ((pr) ? eval_fnc (thread_p, pr, &single_node_type) : NULL));
  /* attribute information from predicates */
  scan_init_scan_attrs (&hsidp->pred_attrs, num_attrs_pred, attrids_pred, cache_pred);
  /* regulator vairable list for other than predicates */
  hsidp->rest_regu_list = regu_list_rest;
  /* attribute information from other than predicates */
  scan_init_scan_attrs (&hsidp->rest_attrs, num_attrs_rest, attrids_rest, cache_rest);

  /* flags */
  /* do not reset hsidp->caches_inited here */
  hsidp->scancache_inited = false;
  hsidp->scanrange_inited = false;

  return NO_ERROR;
}

/*
 * scan_init_closed_index_scan () - set what an index scan is opened with later, on one partition after another
 *   return: void
 *   scan_id(out): Scan identifier, left closed
 *   others(in): see scan_open_index_scan ()
 *
 * Note: qexec_init_next_partition () reads them from the scan of the partition before.
 */
void
scan_init_closed_index_scan (SCAN_ID * scan_id, bool mvcc_select_lock_needed, bool upddel_target_scan,
			     bool click_counter_scan, SCAN_OPERATION_TYPE scan_op_type, int fixed, int grouped,
			     QPROC_SINGLE_FETCH single_fetch, DB_VALUE * join_dbval, val_list_node * val_list,
			     VAL_DESCR * vd, bool iscan_oid_order)
{
  scan_id->type = S_INDX_SCAN;
  scan_init_scan_id (scan_id, mvcc_select_lock_needed, scan_op_type, fixed, grouped, single_fetch, join_dbval, val_list,
		     vd);
  scan_id->upddel_target_scan = upddel_target_scan;
  scan_id->click_counter_scan = click_counter_scan;
  scan_id->status = S_CLOSED;
  scan_id->s.isid.iscan_oid_order = iscan_oid_order;
}

/*
 * scan_get_index_root_info () - B-tree data of an index, read from its root page unless the plan keeps it
 *   return: NO_ERROR, or error code
 *   thread_p(in):
 *   indx_info(in/out): root_info is set for its btid
 *   is_max_key_len_needed(in): root_info.max_key_len is used
 *   btid_int(out):
 *
 * Note: the B+tree descent fixes the root page again, so a scan that is opened with what the plan keeps saves a fix of a
 *	 page that every scan of the index goes through.
 */
static int
scan_get_index_root_info (THREAD_ENTRY * thread_p, INDX_INFO * indx_info, bool is_max_key_len_needed,
			  BTID_INT * btid_int)
{
  INDX_ROOT_INFO *info = &indx_info->root_info;
  VPID root_vpid;
  PAGE_PTR root;
  BTREE_ROOT_HEADER *root_header;
  int error;

  btid_int->sys_btid = &indx_info->btid;

  if (BTID_IS_EQUAL (&info->btid, &indx_info->btid) && (info->is_max_key_len_fixed || !is_max_key_len_needed))
    {
      btid_int->unique_pk = info->unique_pk;
      btid_int->part_key_desc = 0;
      btid_int->key_type = info->key_type;
      btid_int->nonleaf_key_type = info->nonleaf_key_type;
      /* only a writer of keys uses it, and an insert may create it at any time */
      VFID_SET_NULL (&btid_int->ovfid);
      btid_int->copy_buf = NULL;
      btid_int->copy_buf_len = 0;
      btid_int->rev_level = info->rev_level;
      COPY_OID (&btid_int->topclass_oid, &info->topclass_oid);
      return NO_ERROR;
    }

  root_vpid.pageid = indx_info->btid.root_pageid;
  root_vpid.volid = indx_info->btid.vfid.volid;
  root = pgbuf_fix (thread_p, &root_vpid, OLD_PAGE, PGBUF_LATCH_READ, PGBUF_UNCONDITIONAL_LATCH);
  if (root == NULL)
    {
      ASSERT_ERROR_AND_SET (error);
      return error;
    }

#if !defined (NDEBUG)
  (void) pgbuf_check_page_ptype (thread_p, root, PAGE_BTREE);
#endif /* !NDEBUG */

  root_header = btree_get_root_header (thread_p, root);
  if (root_header == NULL)
    {
      pgbuf_unfix_and_init (thread_p, root);
      return ER_FAILED;
    }

  error = btree_glean_root_header_info (thread_p, root, root_header, btid_int, true);
  info->max_key_len = root_header->node.max_key_len;
  pgbuf_unfix_and_init (thread_p, root);
  if (error != NO_ERROR)
    {
      return error;
    }

  /* XASL generation decided the search keys against the key domain it read for this index: a tree with another one
   * fails the unresolved-domain check (execution) */
  if (indx_info->key_type == NULL || !tp_domain_match (indx_info->key_type, btid_int->key_type, TP_EXACT_MATCH))
    {
      BTID_SET_NULL (&info->btid);
      return domain_unresolved_error (-1, TP_DOMAIN_TYPE (btid_int->key_type));
    }

  /* an empty tree has no key length yet */
  info->is_max_key_len_fixed = info->max_key_len > 0;
  if (TP_DOMAIN_TYPE (btid_int->key_type) != DB_TYPE_MIDXKEY)
    {
      info->is_max_key_len_fixed = (info->is_max_key_len_fixed
				    && !pr_is_variable_type (TP_DOMAIN_TYPE (btid_int->key_type)));
    }
  else
    {
      TP_DOMAIN *dom;

      for (dom = btid_int->key_type->setdomain; dom != NULL; dom = dom->next)
	{
	  if (pr_is_variable_type (TP_DOMAIN_TYPE (dom)))
	    {
	      info->is_max_key_len_fixed = false;
	      break;
	    }
	}
      if (info->is_max_key_len_fixed)
	{
	  /* A NULL takes no room in the key: as long as no key without a NULL was inserted, a longer one may come. An
	   * index with a column of variable length comes here at each open of a covered scan and does not need this. */
	  int full_key_len = or_multi_header_size (btid_int->key_type->precision);

	  for (dom = btid_int->key_type->setdomain; dom != NULL; dom = dom->next)
	    {
	      const int len = tp_domain_disk_size (dom);

	      if (len < 0)
		{
		  /* BIT without a precision */
		  info->is_max_key_len_fixed = false;
		  break;
		}
	      full_key_len += len;
	    }
	  info->is_max_key_len_fixed = info->is_max_key_len_fixed && info->max_key_len >= full_key_len;
	}
    }

  info->key_type = btid_int->key_type;
  info->nonleaf_key_type = btid_int->nonleaf_key_type;
  COPY_OID (&info->topclass_oid, &btid_int->topclass_oid);
  info->unique_pk = btid_int->unique_pk;
  info->rev_level = btid_int->rev_level;
  BTID_COPY (&info->btid, &indx_info->btid);

  return NO_ERROR;
}

#if !defined (NDEBUG)
/*
 * scan_check_index_key_attrs () - assert that the plan has the key attributes of the index as the class has them now
 *   return:
 *   thread_p(in):
 *   indx_info(in):
 *   cls_oid(in): the class or partition
 */
static void
scan_check_index_key_attrs (THREAD_ENTRY * thread_p, const INDX_INFO * indx_info, const OID * cls_oid)
{
  BTREE_TYPE type;
  int num_attrs, func_index_col_id;
  ATTR_ID *attr_ids = NULL;
  int *prefix_lengths = NULL;

  er_stack_push ();
  int error = heap_get_indexinfo_of_btid (thread_p, cls_oid, &indx_info->btid, &type, &num_attrs, &attr_ids,
					  &prefix_lengths, NULL, &func_index_col_id);
  er_stack_pop ();
  if (error != NO_ERROR)
    {
      /* out of memory or an interrupt, which the scan reports itself */
      return;
    }
  assert (num_attrs == indx_info->num_key_attrs);
  assert (memcmp (attr_ids, indx_info->key_attr_ids, num_attrs * sizeof (ATTR_ID)) == 0);
  assert (func_index_col_id == indx_info->func_idx_col_id);
  assert ((num_attrs == 1 && prefix_lengths != NULL && prefix_lengths[0] > 0 ? prefix_lengths[0] : 0)
	  == indx_info->key_prefix_length);
  db_private_free_and_init (thread_p, attr_ids);
  if (prefix_lengths != NULL)
    {
      db_private_free_and_init (thread_p, prefix_lengths);
    }
}
#endif /* !NDEBUG */

/*
 * scan_open_index_scan () -
 *   return: NO_ERROR, or ER_code
 *   scan_id(out): Scan identifier
 *   mvcc_select_lock_needed(in):
 *   fixed(in):
 *   grouped(in):
 *   single_fetch(in):
 *   join_dbval(in):
 *   val_list(in):
 *   vd(in):
 *   indx_info(in):
 *   cls_oid(in):
 *   hfid(in):
 *   regu_list_key(in):
 *   pr_key(in):
 *   regu_list_pred(in):
 *   pr(in):
 *   regu_list_rest(in):
 *   pr_range(in):
 *   regu_list_range(in):
 *   num_attrs_key(in):
 *   attrids_key(in):
 *   num_attrs_pred(in):
 *   attrids_pred(in):
 *   cache_pred(in):
 *   num_attrs_rest(in):
 *   attrids_rest(in):
 *   cache_rest(in):
 *   num_attrs_range(in):
 *   attrids_range(in):
 *   cache_range(in):
 *   iscan_oid_order(in):
 *   query_id(in):
 *
 * Note: If you feel the need
 */
int
scan_open_index_scan (THREAD_ENTRY * thread_p, SCAN_ID * scan_id,
		      /* fields of SCAN_ID */
		      bool mvcc_select_lock_needed, bool upddel_target_scan, bool click_counter_scan,
		      SCAN_OPERATION_TYPE scan_op_type, int fixed, int grouped,
		      QPROC_SINGLE_FETCH single_fetch, DB_VALUE * join_dbval, val_list_node * val_list, VAL_DESCR * vd,
		      /* fields of INDX_SCAN_ID */
		      indx_info * indx_info, OID * cls_oid, HFID * hfid, regu_variable_list_node * regu_list_key,
		      PRED_EXPR * pr_key, regu_variable_list_node * regu_list_pred, PRED_EXPR * pr,
		      regu_variable_list_node * regu_list_rest, PRED_EXPR * pr_range,
		      regu_variable_list_node * regu_list_range, valptr_list_node * output_val_list,
		      regu_variable_list_node * regu_val_list, int num_attrs_key, ATTR_ID * attrids_key,
		      HEAP_CACHE_ATTRINFO * cache_key, int num_attrs_pred, ATTR_ID * attrids_pred,
		      HEAP_CACHE_ATTRINFO * cache_pred, int num_attrs_rest, ATTR_ID * attrids_rest,
		      HEAP_CACHE_ATTRINFO * cache_rest, int num_attrs_range, ATTR_ID * attrids_range,
		      HEAP_CACHE_ATTRINFO * cache_range, bool iscan_oid_order, QUERY_ID query_id,
		      bool min_max_optimzied_scan)
{
  int ret = NO_ERROR;
  INDX_SCAN_ID *isidp;
  DB_TYPE single_node_type = DB_TYPE_NULL;
  BTREE_SCAN *BTS;
  int coverage_enabled;
  static bool oracle_style_empty_string = prm_get_bool_value (PRM_ID_ORACLE_STYLE_EMPTY_STRING);

  /* scan type is INDEX SCAN */
  scan_id->type = S_INDX_SCAN;

  /* initialize SCAN_ID structure */
  scan_init_scan_id (scan_id, mvcc_select_lock_needed, scan_op_type, fixed, grouped, single_fetch, join_dbval, val_list,
		     vd);
  scan_set_upddel_target (thread_p, scan_id, upddel_target_scan, click_counter_scan, cls_oid);

  /* initialize INDEX_SCAN_ID structure */
  isidp = &scan_id->s.isid;

  /* index information */
  isidp->indx_info = indx_info;

  /* init allocated fields */
  isidp->bt_num_attrs = indx_info->num_key_attrs;
  isidp->bt_attr_ids = indx_info->key_attr_ids;
  isidp->vstr_ids = NULL;
  isidp->oid_list = NULL;
  isidp->curr_oidp = NULL;
  isidp->copy_buf = NULL;
  isidp->copy_buf_len = 0;
  isidp->key_vals = NULL;

  isidp->indx_cov.type_list = NULL;
  isidp->indx_cov.list_id = indx_info->cov_list_id;
  isidp->indx_cov.tplrec = NULL;
  isidp->indx_cov.lsid = NULL;
  isidp->gby_skip = NULL;

  /* index scan info */
  BTS = &isidp->bt_scan;
  BTREE_INIT_SCAN (BTS);

  /* indicator whether covering index is used or not */
  coverage_enabled = (indx_info->coverage != 0) && (scan_op_type == S_SELECT) && !mvcc_select_lock_needed;

  /* construct BTID_INT structure */
  if (scan_get_index_root_info (thread_p, indx_info, coverage_enabled, &BTS->btid_int) != NO_ERROR)
    {
      goto exit_on_error;
    }
  BTS->is_btid_int_valid = true;

  /* initialize key limits */
  if (scan_init_index_key_limit (thread_p, isidp, &indx_info->key_info, vd) != NO_ERROR)
    {
      goto exit_on_error;
    }

#if !defined (NDEBUG)
  scan_check_index_key_attrs (thread_p, indx_info, cls_oid);
#endif /* !NDEBUG */

  /* attribute information of the variable string attrs in index key */
  isidp->num_vstr = 0;
  isidp->vstr_ids = NULL;

  if (oracle_style_empty_string)
    {
      isidp->num_vstr = isidp->bt_num_attrs;	/* init to maximum */
      isidp->vstr_ids = (ATTR_ID *) db_private_alloc (thread_p, isidp->num_vstr * sizeof (ATTR_ID));
      if (isidp->vstr_ids == NULL)
	{
	  goto exit_on_error;
	}
    }

  scan_id->scan_stats.loose_index_scan = indx_info->ils_prefix_len > 0;
  scan_id->scan_stats.index_skip_scan = indx_info->use_iss != 0;

  /* is a single range? */
  isidp->one_range = false;

  /* initial values */
  isidp->curr_keyno = -1;
  isidp->curr_oidno = -1;

  /* OID buffer */
  if (coverage_enabled)
    {
      /* Covering index do not use an oid buffer. */
      scan_id->scan_stats.covered_index = true;
    }
  else
    {
      ret = scan_alloc_iscan_oid_buf_list (&isidp->oid_list);
      if (ret != NO_ERROR)
	{
	  goto exit_on_error;
	}
      /* Safe guard. */
      assert (isidp->oid_list->oidp != NULL);
      assert (isidp->oid_list->capacity > 0);
      assert (isidp->oid_list->next_list == NULL);

      /* The OID list comes with its limit set and no OID (scan_alloc_iscan_oid_buf_list ()). */
      /* Initialize current OID pointer to start of buffer. */
      isidp->curr_oidp = isidp->oid_list->oidp;

      /* Safe guard */
      /* OID count limit should not exceed buffer capacity. */
      assert (isidp->oid_list->max_oid_cnt <= isidp->oid_list->capacity);
    }

  /* class object OID */
  COPY_OID (&isidp->cls_oid, cls_oid);

  /* heap file identifier */
  isidp->hfid = *hfid;		/* bitwise copy */

  /* key filter */
  scan_init_scan_pred (&isidp->key_pred, regu_list_key, pr_key,
		       ((pr_key) ? eval_fnc (thread_p, pr_key, &single_node_type) : NULL));

  /* attribute information from key filter */
  scan_init_scan_attrs (&isidp->key_attrs, num_attrs_key, attrids_key, cache_key);

  /* scan predicates */
  scan_init_scan_pred (&isidp->scan_pred, regu_list_pred, pr,
		       ((pr) ? eval_fnc (thread_p, pr, &single_node_type) : NULL));

  /* attribute information from predicates */
  scan_init_scan_attrs (&isidp->pred_attrs, num_attrs_pred, attrids_pred, cache_pred);

  /* scan range filter */
  scan_init_scan_pred (&isidp->range_pred, regu_list_range, pr_range,
		       ((pr_range) ? eval_fnc (thread_p, pr_range, &single_node_type) : NULL));

  /* attribute information from range filter */
  scan_init_scan_attrs (&isidp->range_attrs, num_attrs_range, attrids_range, cache_range);

  /* regulator variable list for other than predicates */
  isidp->rest_regu_list = regu_list_rest;

  /* attribute information from other than predicates */
  scan_init_scan_attrs (&isidp->rest_attrs, num_attrs_rest, attrids_rest, cache_rest);

  /* flags */
  /* do not reset hsidp->caches_inited here */
  isidp->scancache_inited = false;

  /* convert key values in the form of REGU_VARIABLE to the form of DB_VALUE */
  isidp->key_cnt = indx_info->key_info.key_cnt;
  if (isidp->key_cnt > 0)
    {
      bool need_copy_buf;

      isidp->key_vals = indx_info->key_info.key_vals;
      if (isidp->key_vals == NULL)
	{
	  goto exit_on_error;
	}

      need_copy_buf = false;	/* init */

      if (BTS->btid_int.key_type == NULL || BTS->btid_int.key_type->type == NULL)
	{
	  goto exit_on_error;
	}

      /* check for the need of index key copy_buf */
      if (TP_DOMAIN_TYPE (BTS->btid_int.key_type) == DB_TYPE_MIDXKEY)
	{
	  /* found multi-column key-val */
	  need_copy_buf = true;
	}
      else
	{			/* single-column index */
	  if (indx_info->key_info.key_ranges[0].range != EQ_NA)
	    {
	      /* found single-column key-range, not key-val */
	      if (QSTR_IS_ANY_CHAR_OR_BIT (TP_DOMAIN_TYPE (BTS->btid_int.key_type)))
		{
		  /* this type needs index key copy_buf */
		  need_copy_buf = true;
		}
	    }
	}

      if (need_copy_buf)
	{
	  /* alloc index key copy_buf */
	  isidp->copy_buf = (char *) db_private_alloc (thread_p, DBVAL_BUFSIZE);
	  if (isidp->copy_buf == NULL)
	    {
	      goto exit_on_error;
	    }
	  isidp->copy_buf_len = DBVAL_BUFSIZE;
	}
    }
  else
    {
      isidp->key_cnt = 0;
      isidp->key_vals = NULL;
    }

  /* a min/max only scan takes MIN or MAX from the first row of a pass, so it keeps the index order: the OID order
   * sorts the rows that one scan_get_index_oidset () call reads by OID */
  isidp->iscan_oid_order = iscan_oid_order && !min_max_optimzied_scan;
  isidp->min_max_only_desc_pass = false;
  /* the key limit of one a pass is the executor's to set, which sees the conditions above the index scan */
  isidp->min_max_one_key = false;
  isidp->ahead_next = INT_MAX;
  isidp->ahead_distance = 0;
  isidp->ahead_limit = SCAN_INDEX_READ_AHEAD_DISTANCE;
  isidp->ahead_single = false;
  isidp->nl_slice_cnt = -1;
  isidp->nl_slice = NULL;
  isidp->nl_slice_ahead = 0;
  isidp->nl_keep_index = false;
  isidp->nl_defer_on_miss = false;
  isidp->nl_defer_first_only = false;
  isidp->nl_deferred = false;
  isidp->nl_miss_notify = NULL;
  isidp->nl_miss_arg = NULL;

  if (scan_init_indx_coverage (thread_p, coverage_enabled, output_val_list, regu_val_list, vd, query_id,
			       indx_info->root_info.max_key_len, indx_info->func_idx_col_id,
			       &(isidp->indx_cov)) != NO_ERROR)
    {
      goto exit_on_error;
    }

  if (scan_init_iss (isidp) != NO_ERROR)
    {
      goto exit_on_error;
    }

  /* initialize multiple range search optimization structure */
  {
    bool use_multi_range_opt = (isidp->bt_num_attrs > 1 && isidp->indx_info->key_info.key_limit_reset == true
				&& isidp->key_limit_upper > 0 && isidp->key_limit_upper < DB_INT32_MAX
				&& isidp->key_limit_lower == -1) ? true : false;

    if (scan_init_multi_range_optimization (thread_p, &(isidp->multi_range_opt), use_multi_range_opt,
					    (int) isidp->key_limit_upper) != NO_ERROR)
      {
	goto exit_on_error;
      }

    scan_id->scan_stats.multi_range_opt = isidp->multi_range_opt.use;
  }

  return ret;

exit_on_error:

  if (isidp->key_vals)
    {
      isidp->key_vals = NULL;
    }
  isidp->key_cnt = 0;

  isidp->bt_attr_ids = NULL;
  if (isidp->vstr_ids)
    {
      db_private_free_and_init (thread_p, isidp->vstr_ids);
    }
  if (isidp->oid_list != NULL)
    {
      scan_free_iscan_oid_buf_list (isidp->oid_list);
      isidp->oid_list = NULL;
    }
  if (isidp->copy_buf)
    {
      db_private_free_and_init (thread_p, isidp->copy_buf);
    }
  if (isidp->indx_cov.type_list != NULL)
    {
      if (isidp->indx_cov.type_list->domp != NULL)
	{
	  db_private_free_and_init (thread_p, isidp->indx_cov.type_list->domp);
	}
      db_private_free_and_init (thread_p, isidp->indx_cov.type_list);
    }
  if (isidp->indx_cov.tplrec != NULL)
    {
      if (isidp->indx_cov.tplrec->tpl != NULL)
	{
	  db_private_free_and_init (thread_p, isidp->indx_cov.tplrec->tpl);
	}
      db_private_free_and_init (thread_p, isidp->indx_cov.tplrec);
    }
  if (isidp->indx_cov.lsid != NULL)
    {
      db_private_free_and_init (thread_p, isidp->indx_cov.lsid);
    }

  return (ret == NO_ERROR && (ret = er_errid ()) == NO_ERROR) ? ER_FAILED : ret;
}

/*
 * scan_switch_index_attr_caches () - bind the attribute caches of a started index scan to another partition
 *   return: NO_ERROR, or error code
 *   thread_p(in):
 *   isidp(in/out): the index scan
 *   cls_oid(in): the partition the scan moves to
 *
 * Note: the partitions have the same attributes, so each cache keeps its attribute ids and its value array and takes
 *	 the class representation of the partition from the server-wide cache (heap_attrinfo_switch_class ()). Only the
 *	 partition the scan reads holds an entry of that cache, as when the scan is opened on each partition, and the
 *	 entries of the partitions a walk comes back to stay cached (CBRD-27866). The query execution also keeps the
 *	 entries of the first classes it asks for until it ends (heap_classrepr_pin_begin ()). regu variables point at
 *	 the caches themselves and the partition switch resets the value pointers they cache.
 */
static int
scan_switch_index_attr_caches (THREAD_ENTRY * thread_p, INDX_SCAN_ID * isidp, OID * cls_oid)
{
  /* the range, key, pred and rest caches */
  HEAP_CACHE_ATTRINFO *caches[4];
  int k, error = NO_ERROR;

  caches[0] = (isidp->range_pred.regu_list != NULL) ? isidp->range_attrs.attr_cache : NULL;
  caches[1] = (isidp->key_pred.regu_list != NULL) ? isidp->key_attrs.attr_cache : NULL;
  caches[2] = isidp->pred_attrs.attr_cache;
  caches[3] = isidp->rest_attrs.attr_cache;

  for (k = 0; k < 4 && error == NO_ERROR; k++)
    {
      if (caches[k] != NULL)
	{
	  error = heap_attrinfo_switch_class (thread_p, cls_oid, caches[k]);
	}
    }
  if (error != NO_ERROR)
    {
      return error;
    }

  /* as scan_start_scan () arms the predicate cache */
  eval_mark_first_term_attrs (isidp->scan_pred.pred_expr, isidp->pred_attrs.attr_cache);
  eval_disable_lazy_read (isidp->pred_attrs.attr_cache);

  return NO_ERROR;
}

/*
 * scan_switch_index_partition () - move an index scan of a partitioned class to another partition
 *   return: NO_ERROR, or error code
 *   thread_p(in):
 *   scan_id(in/out): an index scan opened by scan_open_index_scan ()
 *   cls_oid(in): the partition
 *   hfid(in): its heap
 *   btid_int(in/out): the header of the partition's B+tree, which indx_info->btid already holds; read from its root
 *		       page on the first switch to the partition and kept for the next ones
 *   btid_int_cached(in/out): whether btid_int is read
 *   lock_held(in): the scan already holds the IS_LOCK of the partition (it was started on it before)
 *   started(out): the scan is started on the partition; otherwise the caller starts it (scan_start_scan ())
 *
 * Note: the partitions of a class have the same index columns and attributes, so what scan_open_index_scan () set up
 *	 for the index (the key attributes, the OID buffer, the key copy buffer, the covering list) stays as it is, and
 *	 a started scan keeps its heap scan cache, which only takes the partition's heap, and its attribute caches, which
 *	 only take the partition's class representation (scan_switch_index_attr_caches ()). A scan walked per outer
 *	 row switches partitions for every outer key, and closing and opening it again costs more than the B+tree probe
 *	 itself (CBRD-27866). The caller resets its block as for a new key.
 */
int
scan_switch_index_partition (THREAD_ENTRY * thread_p, SCAN_ID * scan_id, OID * cls_oid, HFID * hfid,
			     BTID_INT * btid_int, bool * btid_int_cached, bool lock_held, bool * started)
{
  INDX_SCAN_ID *isidp = &scan_id->s.isid;
  BTREE_SCAN *BTS = &isidp->bt_scan;
  struct bts_attid_idx_info attid_idxs;
  bool upddel_target_scan, click_counter_scan;
  int error;

  assert (scan_id->type == S_INDX_SCAN);

  *started = (scan_id->status == S_STARTED && isidp->scancache_inited && isidp->caches_inited);

  if (!*btid_int_cached)
    {
      BTID *btid = &isidp->indx_info->btid;
      VPID root_vpid;
      PAGE_PTR root;
      BTREE_ROOT_HEADER *root_header;

      root_vpid.pageid = btid->root_pageid;
      root_vpid.volid = btid->vfid.volid;
      root = pgbuf_fix (thread_p, &root_vpid, OLD_PAGE, PGBUF_LATCH_READ, PGBUF_UNCONDITIONAL_LATCH);
      if (root == NULL)
	{
	  ASSERT_ERROR ();
	  return ER_FAILED;
	}

      root_header = btree_get_root_header (thread_p, root);
      if (root_header == NULL)
	{
	  pgbuf_unfix_and_init (thread_p, root);
	  return ER_FAILED;
	}

      btid_int->sys_btid = btid;
      btid_int->key_type = NULL;
      if (btree_glean_root_header_info (thread_p, root, root_header, btid_int, true) != NO_ERROR)
	{
	  pgbuf_unfix_and_init (thread_p, root);
	  return ER_FAILED;
	}
      pgbuf_unfix_and_init (thread_p, root);

      /* the search keys were decided against the key domain of the index, as scan_open_index_scan () checks */
      if (isidp->indx_info->key_type == NULL
	  || !tp_domain_match (isidp->indx_info->key_type, btid_int->key_type, TP_EXACT_MATCH))
	{
	  (void) domain_unresolved_error (-1, TP_DOMAIN_TYPE (btid_int->key_type));
	  return ER_FAILED;
	}

      *btid_int_cached = true;
    }

  if (*started)
    {
      /* scan_end_scan () without ending the caches, which move to the partition below, and without releasing the keys,
       * which the next pass releases when it makes the keys afresh */
      btree_scan_clear_key (BTS);
      (void) scan_init_iss (isidp);

      error = heap_scancache_switch_class (thread_p, &isidp->scan_cache, hfid, cls_oid, lock_held);
      if (error == NO_ERROR)
	{
	  error = scan_switch_index_attr_caches (thread_p, isidp, cls_oid);
	}
      if (error != NO_ERROR)
	{
	  return error;
	}
    }
  else
    {
      scan_end_scan (thread_p, scan_id);
      if (isidp->caches_inited)
	{
	  if (isidp->range_pred.regu_list != NULL)
	    {
	      heap_attrinfo_end (thread_p, isidp->range_attrs.attr_cache);
	    }
	  if (isidp->key_pred.regu_list != NULL)
	    {
	      heap_attrinfo_end (thread_p, isidp->key_attrs.attr_cache);
	    }
	  heap_attrinfo_end (thread_p, isidp->pred_attrs.attr_cache);
	  heap_attrinfo_end (thread_p, isidp->rest_attrs.attr_cache);
	  isidp->caches_inited = false;
	}
      isidp->scancache_inited = false;
    }

  /* the attribute id mappings of the key filter map an attribute to its place in the attribute caches, which every
   * partition builds from the same attribute ids: they go on to the next partition, built once per scan and freed by
   * scan_close_scan (), instead of being dropped by BTREE_INIT_SCAN () (CBRD-27866) */
  attid_idxs = BTS->attid_idxs;
  BTREE_INIT_SCAN (BTS);
  BTS->attid_idxs = attid_idxs;
  BTS->btid_int = *btid_int;
  BTS->btid_int.sys_btid = &isidp->indx_info->btid;
  BTS->is_btid_int_valid = true;

  upddel_target_scan = scan_id->upddel_target_scan;
  click_counter_scan = scan_id->click_counter_scan;
  scan_init_scan_id (scan_id, scan_id->mvcc_select_lock_needed, scan_id->scan_op_type, scan_id->fixed,
		     scan_id->grouped, scan_id->single_fetch, scan_id->join_dbval, scan_id->val_list, scan_id->vd);
  /* whether the row locks end with the statement is decided per class, as scan_open_index_scan () does */
  scan_set_upddel_target (thread_p, scan_id, upddel_target_scan, click_counter_scan, cls_oid);

  COPY_OID (&isidp->cls_oid, cls_oid);
  isidp->hfid = *hfid;		/* bitwise copy */
  isidp->oids_count = 0;
  isidp->curr_keyno = -1;
  isidp->curr_oidno = -1;
  isidp->one_range = false;
  if (isidp->oid_list != NULL)
    {
      isidp->oid_list->oid_cnt = 0;
      isidp->curr_oidp = isidp->oid_list->oidp;
    }

  if (*started)
    {
      /* as scan_start_scan () leaves a started scan */
      scan_id->status = S_STARTED;
    }

  return scan_init_index_key_limit (thread_p, isidp, &isidp->indx_info->key_info, scan_id->vd);
}

/*
 * scan_open_index_key_info_scan () - Opens a scan for index key info
 *
 * return		   : Error code.
 * thread_p (in)	   : Thread entry.
 * scan_id (out)	   : Pointer where scan data is saved.
 * val_list (in)	   : XASL values list.
 * vd (in)		   : XASL values descriptors.
 * indx_info (in)	   : Index info.
 * cls_oid (in)		   : Class object identifier.
 * hfid (in)		   : Heap file identifier.
 * pr (in)		   : Scan predicate.
 * output_val_list (in)	   : Output value pointers list.
 * iscan_oid_order (in)	   : Index scan OID order.
 * query_id (in)	   : Query identifier.
 * key_info_values (in)	   : Array of value pointers to store key info.
 * key_info_regu_list (in) : Regulator variable list for key info.
 */
int
scan_open_index_key_info_scan (THREAD_ENTRY * thread_p, SCAN_ID * scan_id,
			       /* fields of SCAN_ID */
			       val_list_node * val_list, VAL_DESCR * vd,
			       /* fields of INDX_SCAN_ID */
			       indx_info * indx_info, OID * cls_oid, HFID * hfid, PRED_EXPR * pr,
			       valptr_list_node * output_val_list, bool iscan_oid_order, QUERY_ID query_id,
			       DB_VALUE ** key_info_values, regu_variable_list_node * key_info_regu_list)
{
  int ret = NO_ERROR;
  INDX_SCAN_ID *isidp = NULL;
  BTID *btid = NULL;
  VPID root_vpid;
  PAGE_PTR root_page = NULL;
  BTREE_ROOT_HEADER *root_header = NULL;
  int max_key_len;
  BTREE_SCAN *bts = NULL;
  int func_index_col_id;
  DB_TYPE single_node_type = DB_TYPE_NULL;
  static bool oracle_style_empty_string = prm_get_bool_value (PRM_ID_ORACLE_STYLE_EMPTY_STRING);

  scan_id->type = S_INDX_KEY_INFO_SCAN;

  /* initialize SCAN_ID structure */
  scan_init_scan_id (scan_id, 1, S_SELECT, false, false, QPROC_NO_SINGLE_INNER, NULL, val_list, vd);

  /* read root_page page header info */
  btid = &indx_info->btid;

  root_vpid.pageid = btid->root_pageid;
  root_vpid.volid = btid->vfid.volid;

  root_page = pgbuf_fix (thread_p, &root_vpid, OLD_PAGE, PGBUF_LATCH_READ, PGBUF_UNCONDITIONAL_LATCH);
  if (root_page == NULL)
    {
      return ER_FAILED;
    }
  root_header = btree_get_root_header (thread_p, root_page);
  if (root_header == NULL)
    {
      pgbuf_unfix_and_init (thread_p, root_page);
      return ER_FAILED;
    }

  /* initialize INDEX_SCAN_ID structure */
  isidp = &scan_id->s.isid;

  /* index scan info */
  bts = &isidp->bt_scan;
  BTREE_INIT_SCAN (bts);

  /* construct BTID_INT structure */
  bts->btid_int.sys_btid = btid;
  if (btree_glean_root_header_info
      (thread_p, root_page, root_header, &bts->btid_int, bts->btid_int.key_type == NULL ? true : false) != NO_ERROR)
    {
      pgbuf_unfix_and_init (thread_p, root_page);
      return ER_FAILED;
    }
  bts->is_btid_int_valid = true;
  max_key_len = root_header->node.max_key_len;

  pgbuf_unfix_and_init (thread_p, root_page);

  /* index information */
  isidp->indx_info = indx_info;

  /* init allocated fields */
  isidp->bt_num_attrs = 0;
  isidp->bt_attr_ids = NULL;
  isidp->vstr_ids = NULL;
  isidp->oid_list = NULL;
  isidp->curr_oidp = NULL;
  isidp->copy_buf = NULL;
  isidp->copy_buf_len = 0;
  isidp->key_vals = NULL;

  isidp->indx_cov.type_list = NULL;
  isidp->indx_cov.list_id = NULL;
  isidp->indx_cov.tplrec = NULL;
  isidp->indx_cov.lsid = NULL;

  /* initialize key limits */
  if (scan_init_index_key_limit (thread_p, isidp, &indx_info->key_info, vd) != NO_ERROR)
    {
      goto exit_on_error;
    }

  /* attribute information of the index key */
  if (heap_get_indexinfo_of_btid (thread_p, cls_oid, &indx_info->btid, NULL, &isidp->bt_num_attrs, NULL, NULL, NULL,
				  &func_index_col_id) != NO_ERROR)
    {
      goto exit_on_error;
    }

  /* attribute information of the variable string attrs in index key */
  isidp->num_vstr = 0;
  isidp->vstr_ids = NULL;

  if (oracle_style_empty_string)
    {
      isidp->num_vstr = isidp->bt_num_attrs;	/* init to maximum */
      isidp->vstr_ids = (ATTR_ID *) db_private_alloc (thread_p, isidp->num_vstr * sizeof (ATTR_ID));
      if (isidp->vstr_ids == NULL)
	{
	  goto exit_on_error;
	}
    }

  /* is a single range? */
  isidp->one_range = true;

  /* initial values */
  isidp->curr_keyno = -1;
  isidp->curr_oidno = -1;

  /* class object OID */
  COPY_OID (&isidp->cls_oid, cls_oid);

  /* heap file identifier */
  isidp->hfid = *hfid;		/* bitwise copy */

  /* flags */
  /* do not reset hsidp->caches_inited here */
  isidp->scancache_inited = false;

  /* convert key values in the form of REGU_VARIABLE to the form of DB_VALUE */
  isidp->key_cnt = 0;
  isidp->key_vals = NULL;

  /* scan predicate */
  scan_init_scan_pred (&isidp->scan_pred, NULL, pr, ((pr) ? eval_fnc (thread_p, pr, &single_node_type) : NULL));

  isidp->iscan_oid_order = iscan_oid_order;
  isidp->ahead_next = INT_MAX;
  isidp->ahead_distance = 0;
  isidp->ahead_limit = SCAN_INDEX_READ_AHEAD_DISTANCE;
  isidp->ahead_single = false;
  isidp->nl_slice_cnt = -1;
  isidp->nl_slice = NULL;
  isidp->nl_slice_ahead = 0;
  isidp->nl_keep_index = false;
  isidp->nl_defer_on_miss = false;
  isidp->nl_defer_first_only = false;
  isidp->nl_deferred = false;
  isidp->nl_miss_notify = NULL;
  isidp->nl_miss_arg = NULL;

  if (scan_init_indx_coverage (thread_p, false, NULL, NULL, vd, query_id, max_key_len,
			       func_index_col_id, &(isidp->indx_cov)) != NO_ERROR)
    {
      goto exit_on_error;
    }

  if (scan_init_iss (isidp) != NO_ERROR)
    {
      goto exit_on_error;
    }

  /* initialize multiple range search optimization structure */
  isidp->multi_range_opt.use = false;

  isidp->key_info_values = key_info_values;
  isidp->key_info_regu_list = key_info_regu_list;

  return ret;

exit_on_error:

  if (isidp->key_vals)
    {
      isidp->key_vals = NULL;
    }
  isidp->bt_attr_ids = NULL;
  if (isidp->vstr_ids)
    {
      db_private_free_and_init (thread_p, isidp->vstr_ids);
    }
  assert (isidp->oid_list == NULL);
  if (isidp->copy_buf)
    {
      db_private_free_and_init (thread_p, isidp->copy_buf);
    }
  if (isidp->indx_cov.type_list != NULL)
    {
      if (isidp->indx_cov.type_list->domp != NULL)
	{
	  db_private_free_and_init (thread_p, isidp->indx_cov.type_list->domp);
	}
      db_private_free_and_init (thread_p, isidp->indx_cov.type_list);
    }
  if (isidp->indx_cov.list_id != NULL)
    {
      QFILE_FREE_AND_INIT_LIST_ID (isidp->indx_cov.list_id);
    }
  if (isidp->indx_cov.tplrec != NULL)
    {
      if (isidp->indx_cov.tplrec->tpl != NULL)
	{
	  db_private_free_and_init (thread_p, isidp->indx_cov.tplrec->tpl);
	}
      db_private_free_and_init (thread_p, isidp->indx_cov.tplrec);
    }
  if (isidp->indx_cov.lsid != NULL)
    {
      db_private_free_and_init (thread_p, isidp->indx_cov.lsid);
    }

  return (ret == NO_ERROR && (ret = er_errid ()) == NO_ERROR) ? ER_FAILED : ret;
}

/*
 * scan_open_index_node_info_scan () - Opens a scan on b-tree nodes.
 *
 * return		    : Error code.
 * thread_p (in)	    : Thread entry.
 * scan_id (out)	    : Scan data.
 * val_list (in)	    : XASL value list.
 * vd (in)		    : XASL value descriptors.
 * indx_info (in)	    : Index info.
 * pr (in)		    : Scan predicate.
 * node_info_values (in)    : Array of value pointers to store b-tree node
 *			      information.
 * node_info_regu_list (in) : Regulator variable list.
 */
int
scan_open_index_node_info_scan (THREAD_ENTRY * thread_p, SCAN_ID * scan_id,
				/* fields of SCAN_ID */
				val_list_node * val_list, VAL_DESCR * vd,
				/* fields of INDX_SCAN_ID */
				indx_info * indx_info, PRED_EXPR * pr, DB_VALUE ** node_info_values,
				regu_variable_list_node * node_info_regu_list)
{
  INDEX_NODE_SCAN_ID *idx_nsid_p = NULL;
  VPID root_vpid;
  PAGE_PTR root_page = NULL;
  BTREE_ROOT_HEADER *root_header = NULL;
  DB_TYPE single_node_type = DB_TYPE_NULL;
  BTID *btid = NULL;

  assert (scan_id != NULL);

  scan_id->type = S_INDX_NODE_INFO_SCAN;

  /* initialize SCAN_ID structure */
  scan_init_scan_id (scan_id, 1, S_SELECT, false, false, QPROC_NO_SINGLE_INNER, NULL, val_list, vd);

  idx_nsid_p = &scan_id->s.insid;
  idx_nsid_p->indx_info = indx_info;

  /* scan predicate */
  scan_init_scan_pred (&idx_nsid_p->scan_pred, NULL, pr, ((pr) ? eval_fnc (thread_p, pr, &single_node_type) : NULL));

  BTREE_NODE_SCAN_INIT (&idx_nsid_p->btns);

  /* read root_page page header info */
  btid = &indx_info->btid;

  root_vpid.pageid = btid->root_pageid;
  root_vpid.volid = btid->vfid.volid;

  root_page = pgbuf_fix (thread_p, &root_vpid, OLD_PAGE, PGBUF_LATCH_READ, PGBUF_UNCONDITIONAL_LATCH);
  if (root_page == NULL)
    {
      return ER_FAILED;
    }
  root_header = btree_get_root_header (thread_p, root_page);
  if (root_header == NULL)
    {
      pgbuf_unfix_and_init (thread_p, root_page);
      return ER_FAILED;
    }

  /* construct BTID_INT structure */
  idx_nsid_p->btns.btid_int.sys_btid = btid;
  if (btree_glean_root_header_info (thread_p, root_page, root_header, &idx_nsid_p->btns.btid_int, true) != NO_ERROR)
    {
      pgbuf_unfix_and_init (thread_p, root_page);
      return ER_FAILED;
    }

  pgbuf_unfix_and_init (thread_p, root_page);

  idx_nsid_p->node_info_values = node_info_values;
  idx_nsid_p->node_info_regu_list = node_info_regu_list;
  idx_nsid_p->caches_inited = false;

  return NO_ERROR;
}

/*
 * scan_open_list_scan () -
 *   return: NO_ERROR
 *   scan_id(out): Scan identifier
 *   grouped(in):
 *   single_fetch(in):
 *   join_dbval(in):
 *   val_list(in):
 *   vd(in):
 *   list_id(in):
 *   regu_list_pred(in):
 *   pr(in):
 *   regu_list_rest(in):
 */
int
scan_open_list_scan (THREAD_ENTRY * thread_p, SCAN_ID * scan_id,
		     /* fields of SCAN_ID */
		     int grouped, QPROC_SINGLE_FETCH single_fetch, DB_VALUE * join_dbval, val_list_node * val_list,
		     VAL_DESCR * vd,
		     /* fields of LLIST_SCAN_ID */
		     QFILE_LIST_ID * list_id, regu_variable_list_node * regu_list_pred, PRED_EXPR * pr,
		     regu_variable_list_node * regu_list_rest, regu_variable_list_node * regu_list_build,
		     regu_variable_list_node * regu_list_probe, int hash_list_scan_yn)
{
  LLIST_SCAN_ID *llsidp;
  int val_cnt;
  DB_TYPE single_node_type = DB_TYPE_NULL;

  /* scan type is LIST SCAN */
  scan_id->type = S_LIST_SCAN;

  /* initialize SCAN_ID structure */
  /* mvcc_select_lock_needed = false, fixed = true */
  scan_init_scan_id (scan_id, false, S_SELECT, true, grouped, single_fetch, join_dbval, val_list, vd);

  /* initialize LLIST_SCAN_ID structure */
  llsidp = &scan_id->s.llsid;

  /* list file ID */
  llsidp->list_id = list_id;	/* points to XASL tree */

  /* scan predicates */
  scan_init_scan_pred (&llsidp->scan_pred, regu_list_pred, pr,
		       ((pr) ? eval_fnc (thread_p, pr, &single_node_type) : NULL));

  /* regulator variable list for other than predicates */
  llsidp->rest_regu_list = regu_list_rest;

  /* init for hash list scan */
  /* regulator variable list for build, probe */
  llsidp->hlsid.build_regu_list = regu_list_build;
  llsidp->hlsid.probe_regu_list = regu_list_probe;
  memset (&llsidp->hlsid.wm_area, 0, sizeof (llsidp->hlsid.wm_area));

  /* check if hash list scan is possible? */
  llsidp->hlsid.hash_list_scan_type = check_hash_list_scan (thread_p, llsidp, &val_cnt, hash_list_scan_yn);
  if (llsidp->hlsid.hash_list_scan_type != HASH_METH_NOT_USE)
    {
      bool on_trace;
      TSC_TICKS start_tick, end_tick;
      TSCTIMEVAL tv_diff;

      on_trace = thread_is_on_trace (thread_p);
      if (on_trace)
	{
	  tsc_getticks (&start_tick);
	}

      /* create hash table */
      if (llsidp->hlsid.hash_list_scan_type == HASH_METH_HASH_FILE)
	{
	  llsidp->hlsid.file.hash_table = (FHSID *) db_private_alloc (thread_p, sizeof (FHSID));
	  if (llsidp->hlsid.file.hash_table == NULL)
	    {
	      return S_ERROR;
	    }
	  if (fhs_create (thread_p, llsidp->hlsid.file.hash_table, llsidp->list_id->tuple_cnt) == NULL)
	    {
	      /* the FHSID has no valid files; free it so that closing the scan does not destroy them */
	      db_private_free_and_init (thread_p, llsidp->hlsid.file.hash_table);
	      return S_ERROR;
	    }
	}
      else
	{
	  llsidp->hlsid.memory.hash_table = mht_create_hls ("Hash List Scan", llsidp->list_id->tuple_cnt, NULL, NULL);
	  if (llsidp->hlsid.memory.hash_table == NULL)
	    {
	      workmem_area_release (&llsidp->hlsid.wm_area);
	      return S_ERROR;
	    }
	  if (llsidp->hlsid.wm_area.registered)
	    {
	      size_t est_bytes =
		(size_t) qdata_hash_scan_heap_bytes (llsidp->list_id, llsidp->hlsid.hash_list_scan_type);
	      (void) workmem_area_set_used (&llsidp->hlsid.wm_area, est_bytes);
	    }
	}
      /* alloc temp key */
      llsidp->hlsid.temp_key = qdata_alloc_hscan_key (thread_p, val_cnt, false);
      if (llsidp->hlsid.temp_key == NULL)
	{
	  return S_ERROR;
	}
      if (scan_start_scan (thread_p, scan_id) != NO_ERROR)
	{
	  return S_ERROR;
	}
      if (scan_build_hash_list_scan (thread_p, scan_id) == S_ERROR)
	{
	  /* the scan holds a page of the list; a worker does not end a scan that did not open */
	  scan_end_scan (thread_p, scan_id);
	  return S_ERROR;
	}
      workmem_area_finish_growth (&llsidp->hlsid.wm_area);

#if HASH_LIST_SCAN_DUMP_HASH_TABLE
      if (llsidp->hlsid.hash_list_scan_type != HASH_METH_HASH_FILE)
	{
	  if (llsidp->list_id->tuple_cnt <= DUMP_HASH_TABLE_LIMIT)
	    {
	      mht_dump_hls (thread_p, stdout, llsidp->hlsid.memory.hash_table, 1, qdata_print_hash_scan_entry,
			    (void *) &(llsidp->list_id->type_list), (void *) &(llsidp->hlsid.hash_list_scan_type));
	      printf ("temp file : tuple count = %ld, file_size = %dK\n", llsidp->list_id->tuple_cnt,
		      llsidp->list_id->page_cnt * 16);
	    }
	}
#endif

      scan_end_scan (thread_p, scan_id);

      if (on_trace)
	{
	  tsc_getticks (&end_tick);
	  tsc_elapsed_time_usec (&tv_diff, end_tick, start_tick);
	  TSC_ADD_TIMEVAL (scan_id->scan_stats.elapsed_hash_build, tv_diff);
	}
    }
  else
    {
      llsidp->hlsid.memory.hash_table = NULL;
      llsidp->hlsid.memory.curr_hash_entry = NULL;
      llsidp->hlsid.temp_key = NULL;
      llsidp->hlsid.temp_new_key = NULL;
    }

  return NO_ERROR;
}

/*
 * scan_open_showstmt_scan () -
 *   return: NO_ERROR
 *   scan_id(out): Scan identifier
 *   grouped(in):
 *   single_fetch(in):
 *   join_dbval(in):
 *   val_list(in):
 *   vd(in):
 *   show_type(in):
 *   arg_list(in):
 */
int
scan_open_showstmt_scan (THREAD_ENTRY * thread_p, SCAN_ID * scan_id,
			 /* fields of SCAN_ID */
			 int grouped, QPROC_SINGLE_FETCH single_fetch, DB_VALUE * join_dbval, val_list_node * val_list,
			 VAL_DESCR * vd,
			 /* fields of SHOWSTMT_SCAN_ID */
			 PRED_EXPR * pr, SHOWSTMT_TYPE show_type, regu_variable_list_node * arg_list)
{
  SHOWSTMT_SCAN_ID *stsidp;
  int i, arg_cnt, out_cnt;
  regu_variable_list_node *regu_var_p;
  REGU_VARIABLE *regu;
  QPROC_DB_VALUE_LIST valp;
  DB_VALUE **arg_values = NULL, **out_values = NULL;
  DB_TYPE single_node_type = DB_TYPE_NULL;
  int error;

  /* scan type is S_SHOWSTMT_SCAN */
  scan_id->type = S_SHOWSTMT_SCAN;

  /* initialize SCAN_ID structure */
  /* readonly_scan = true, fixed = true */
  scan_init_scan_id (scan_id, true, S_SELECT, true, grouped, single_fetch, join_dbval, val_list, vd);

  /* initialize SHOWSTMT_SCAN_ID structure */
  stsidp = &scan_id->s.stsid;

  for (regu_var_p = arg_list, i = 0; regu_var_p; regu_var_p = regu_var_p->next)
    {
      i++;
    }

  arg_cnt = i;
  if (arg_cnt > 0)
    {
      arg_values = (DB_VALUE **) db_private_alloc (thread_p, arg_cnt * sizeof (DB_VALUE *));
      if (arg_values == NULL)
	{
	  error = ER_OUT_OF_VIRTUAL_MEMORY;
	  goto exit_on_error;
	}

      for (regu_var_p = arg_list, i = 0; regu_var_p; regu_var_p = regu_var_p->next, i++)
	{
	  regu = &regu_var_p->value;
	  assert (regu != NULL && regu->type == TYPE_POS_VALUE);
	  error = fetch_peek_dbval (thread_p, regu, vd, NULL, NULL, NULL, &arg_values[i]);
	  if (error != NO_ERROR)
	    {
	      goto exit_on_error;
	    }
	}
      assert (i == arg_cnt);
    }

  /* prepare out_values */
  out_cnt = val_list->val_cnt;
  out_values = (DB_VALUE **) db_private_alloc (thread_p, out_cnt * sizeof (DB_VALUE *));
  if (out_values == NULL)
    {
      error = ER_OUT_OF_VIRTUAL_MEMORY;
      goto exit_on_error;
    }

  for (valp = val_list->valp, i = 0; valp; valp = valp->next, i++)
    {
      out_values[i] = valp->val;
    }
  assert (i == out_cnt);

  stsidp->show_type = show_type;
  stsidp->arg_values = arg_values;
  stsidp->arg_cnt = arg_cnt;
  stsidp->out_values = out_values;
  stsidp->out_cnt = out_cnt;
  stsidp->cursor = 0;
  stsidp->ctx = NULL;

  /* scan predicates */
  scan_init_scan_pred (&stsidp->scan_pred, NULL, pr, ((pr) ? eval_fnc (thread_p, pr, &single_node_type) : NULL));

  return NO_ERROR;

exit_on_error:
  if (arg_values != NULL)
    {
      db_private_free_and_init (thread_p, arg_values);
    }

  if (out_values != NULL)
    {
      db_private_free_and_init (thread_p, out_values);
    }
  return error;
}



/*
 * scan_open_values_scan () -
 *   return: NO_ERROR
 *   scan_id(out): Scan identifier
 *   grouped(in):
 *   single_fetch(in):
 *   join_dbval(in):
 *   val_list(in):
 *   vd(in):
 *   valptr_list(in):
 */
int
scan_open_values_scan (THREAD_ENTRY * thread_p, SCAN_ID * scan_id,
		       /* fields of SCAN_ID */
		       int grouped, QPROC_SINGLE_FETCH single_fetch, DB_VALUE * join_dbval, val_list_node * val_list,
		       VAL_DESCR * vd,
		       /* fields of REGU_VALUES_SCAN_ID */
		       valptr_list_node * valptr_list)
{
  REGU_VALUES_SCAN_ID *rvsidp;

  assert (valptr_list != NULL);

  scan_id->type = S_VALUES_SCAN;

  /* initialize SCAN_ID structure */
  /* mvcc_select_lock_needed = false, fixed = true */
  scan_init_scan_id (scan_id, false, S_SELECT, true, grouped, single_fetch, join_dbval, val_list, vd);

  rvsidp = &scan_id->s.rvsid;
  rvsidp->regu_list = valptr_list->valptrp;
  rvsidp->value_cnt = valptr_list->valptr_cnt;

  return NO_ERROR;
}

/*
 * scan_open_set_scan () -
 *   return: NO_ERROR
 *   scan_id(out): Scan identifier
 *   grouped(in):
 *   single_fetch(in):
 *   join_dbval(in):
 *   val_list(in):
 *   vd(in):
 *   set_ptr(in):
 *   regu_list_pred(in):
 *   pr(in):
 */
int
scan_open_set_scan (THREAD_ENTRY * thread_p, SCAN_ID * scan_id,
		    /* fields of SCAN_ID */
		    int grouped, QPROC_SINGLE_FETCH single_fetch, DB_VALUE * join_dbval, val_list_node * val_list,
		    VAL_DESCR * vd,
		    /* fields of SET_SCAN_ID */
		    REGU_VARIABLE * set_ptr, regu_variable_list_node * regu_list_pred, PRED_EXPR * pr)
{
  SET_SCAN_ID *ssidp;
  DB_TYPE single_node_type = DB_TYPE_NULL;

  /* scan type is SET SCAN */
  scan_id->type = S_SET_SCAN;

  /* initialize SCAN_ID structure */
  /* mvcc_select_lock_needed = false, fixed = true */
  scan_init_scan_id (scan_id, false, S_SELECT, true, grouped, single_fetch, join_dbval, val_list, vd);

  /* initialize SET_SCAN_ID structure */
  ssidp = &scan_id->s.ssid;

  ssidp->set_ptr = set_ptr;	/* points to XASL tree */

  /* scan predicates */
  scan_init_scan_pred (&ssidp->scan_pred, regu_list_pred, pr,
		       ((pr) ? eval_fnc (thread_p, pr, &single_node_type) : NULL));

  return NO_ERROR;
}

/*
 * scan_open_json_table_scan () -
 *   return: NO_ERROR
 *   scan_id(out): Scan identifier
 *   grouped(in):
 *   single_fetch(in):
 *   join_dbval(in):
 *   val_list(in):
 *   vd(in):
 */
int
scan_open_json_table_scan (THREAD_ENTRY * thread_p, SCAN_ID * scan_id, int grouped, QPROC_SINGLE_FETCH single_fetch,
			   DB_VALUE * join_dbval, val_list_node * val_list, VAL_DESCR * vd, PRED_EXPR * pr)
{
  DB_TYPE single_node_type = DB_TYPE_NULL;

  /* scan type is JSON_TABLE SCAN */
  assert (scan_id->type == S_JSON_TABLE_SCAN);

  /* initialize SCAN_ID structure */
  /* mvcc_select_lock_needed = false, fixed = true */
  scan_init_scan_id (scan_id, false, S_SELECT, true, grouped, single_fetch, join_dbval, val_list, vd);

  // scan_init_scan_pred
  scan_init_scan_pred (&scan_id->s.jtid.get_predicate (), NULL, pr,
		       ((pr) ? eval_fnc (thread_p, pr, &single_node_type) : NULL));
  scan_id->s.jtid.set_value_descriptor (vd);

  return NO_ERROR;
}

/*
 * scan_open_method_scan () -
 *   return: NO_ERROR, or ER_code
 *   scan_id(out): Scan identifier
 *   grouped(in):
 *   single_fetch(in):
 *   join_dbval(in):
 *   val_list(in):
 *   vd(in):
 *   list_id(in):
 *   meth_sig_list(in):
 *
 * Note: If you feel the need
 */
int
scan_open_method_scan (THREAD_ENTRY * thread_p, SCAN_ID * scan_id,
		       /* fields of SCAN_ID */
		       int grouped, QPROC_SINGLE_FETCH single_fetch, DB_VALUE * join_dbval, val_list_node * val_list,
		       VAL_DESCR * vd,
		       /* */
		       QFILE_LIST_ID * list_id, PL_SIGNATURE_ARRAY_TYPE * sig_array)
{
  /* scan type is METHOD SCAN */
  scan_id->type = S_METHOD_SCAN;

  /* initialize SCAN_ID structure */
  /* mvcc_select_lock_needed = false, fixed = true */
  scan_init_scan_id (scan_id, false, S_SELECT, true, grouped, single_fetch, join_dbval, val_list, vd);

  int error = scan_id->s.msid.init (thread_p, sig_array, list_id);
  if (error == NO_ERROR)
    {
      error = scan_id->s.msid.open ();
      if (error != NO_ERROR)
	{
	  /* it needs to clear the related resources */
	  scan_id->s.msid.clear (false);
	}
    }
  return error;
}

/*
 * scan_open_dblink_scan () -
 *   return: NO_ERROR, or ER_code
 *   scan_id(out): Scan identifier
 *   conn_url(in):
 *   conn_user(in):
 *   conn_password(in):
 *   sql_text(in):
 *
 */
int
scan_open_dblink_scan (THREAD_ENTRY * thread_p, SCAN_ID * scan_id,
		       struct access_spec_node *spec, VAL_DESCR * vd, VAL_LIST * val_list, DBLINK_HOST_VARS * host_vars)
{
  DBLINK_SCAN_ID *dblid = &scan_id->s.dblid;
  DB_TYPE single_node_type = DB_TYPE_NULL;
  int error;

  /* scan type is DBLINK SCAN */
  scan_id->type = S_DBLINK_SCAN;

  /* initialize SCAN_ID structure */
  scan_init_scan_id (scan_id, false, S_SELECT, true, 0, spec->single_fetch, NULL, val_list, vd);

  /* scan predicates */
  scan_init_scan_pred (&dblid->scan_pred, NULL, spec->where_pred,
		       ((spec->where_pred) ? eval_fnc (thread_p, spec->where_pred, &single_node_type) : NULL));

  error = dblink_open_scan (thread_p, &scan_id->s.dblid.scan_info, spec, vd, host_vars);
  if (error != NO_ERROR)
    {
      return error;
    }
  return dblink_plan_columns (&scan_id->s.dblid.scan_info, val_list);
}

static bool
scan_attr_cache_has_oos_candidate (const HEAP_CACHE_ATTRINFO * ac, bool eager_only)
{
  if (ac == NULL || ac->num_values <= 0)
    {
      return false;
    }

  for (int i = 0; i < ac->num_values; i++)
    {
      if (heap_oos_is_read_ahead_attr (ac->values[i], eager_only))
	{
	  return true;
	}
    }
  return false;
}

static bool
scan_heap_has_oos_attr_candidate (const HEAP_SCAN_ID * hsidp, bool * target_pred_out, bool * eager_only_out)
{
  if (hsidp->scan_pred.pred_expr != NULL)
    {
      *target_pred_out = true;
      *eager_only_out = true;
      return scan_attr_cache_has_oos_candidate (hsidp->pred_attrs.attr_cache, true);
    }
  if (hsidp->rest_regu_list != NULL)
    {
      *target_pred_out = false;
      *eager_only_out = false;
      return scan_attr_cache_has_oos_candidate (hsidp->rest_attrs.attr_cache, false);
    }
  return false;
}

static bool
scan_heap_can_use_oos_read_ahead (const SCAN_ID * scan_id, const HEAP_SCAN_ID * hsidp, int ra_max_pages)
{
  return (ra_max_pages > 0 && scan_id->type == S_HEAP_SCAN && scan_id->scan_op_type == S_SELECT && !scan_id->grouped
	  && scan_id->direction == S_FORWARD && hsidp->sector_order && hsidp->page_list != NULL
	  && hsidp->page_list->npages > 1 && hsidp->recordinfo_regu_list == NULL);
}

static int
scan_heap_init_oos_read_ahead (THREAD_ENTRY * thread_p, SCAN_ID * scan_id)
{
  HEAP_SCAN_ID *hsidp = &scan_id->s.hsid;
  int ra_max_pages = prm_get_integer_value (PRM_ID_OOS_READ_AHEAD_PAGES);

  memset (&hsidp->oos_ra, 0, sizeof (hsidp->oos_ra));

  if (!scan_heap_can_use_oos_read_ahead (scan_id, hsidp, ra_max_pages))
    {
      return NO_ERROR;
    }

  bool target_pred = false;
  bool eager_only = false;
  if (!scan_heap_has_oos_attr_candidate (hsidp, &target_pred, &eager_only) || pgbuf_has_perm_pages_fixed (thread_p))
    {
      return NO_ERROR;
    }

  /* Arm only: the first OOS value the scan resolves for a target column enables the read-ahead
   * (scan_heap_oos_try_enable ()).  Asking the heap header for the OOS file here would fix that page on every scan, and
   * looking for OOS records on the pages would walk their slots once more, OOS or not. */
  hsidp->oos_ra.armed = true;
  hsidp->oos_ra.target_pred = target_pred;
  hsidp->oos_ra.eager_only = eager_only;
  hsidp->oos_ra.skip_first_page = (scan_id->single_fetch == QPROC_SINGLE_INNER || hsidp->ahead_single);
  hsidp->oos_ra.max_pages = ra_max_pages;

  return NO_ERROR;
}

/*
 * scan_mark_written_only () - tell the attribute cache of a scan which columns the block only writes to its list file
 *   regu_list(in): the columns read for a row that qualifies (REGU_VARIABLE_WRITTEN_ONLY)
 *   attr_cache(in/out): their attribute cache, just started
 */
static void
scan_mark_written_only (regu_variable_list_node * regu_list, HEAP_CACHE_ATTRINFO * attr_cache)
{
  for (; regu_list != NULL; regu_list = regu_list->next)
    {
      if (REGU_VARIABLE_IS_FLAGED (&regu_list->value, REGU_VARIABLE_WRITTEN_ONLY))
	{
	  HEAP_ATTRVALUE *value = heap_attrvalue_locate (regu_list->value.value.attr_descr.id, attr_cache);

	  if (value != NULL)
	    {
	      value->written_only = true;
	    }
	}
    }
}

/*
 * scan_start_scan () - Start the scan process on the given scan identifier.
 *   return: NO_ERROR, or ER_code
 *   scan_id(out): Scan identifier
 *
 * Note: If you feel the need
 */
int
scan_start_scan (THREAD_ENTRY * thread_p, SCAN_ID * scan_id)
{
  int ret = NO_ERROR;
  int i;
  HEAP_SCAN_ID *hsidp = NULL;
  INDX_SCAN_ID *isidp = NULL;
  INDEX_NODE_SCAN_ID *insidp = NULL;
  LLIST_SCAN_ID *llsidp = NULL;
  SET_SCAN_ID *ssidp = NULL;
  REGU_VALUES_SCAN_ID *rvsidp = NULL;
  REGU_VALUE_LIST *regu_value_list = NULL;
  regu_variable_list_node *list_node = NULL;
  MVCC_SNAPSHOT *mvcc_snapshot = NULL;
  JSON_TABLE_SCAN_ID *jtidp = NULL;

#if SERVER_MODE && !WINDOWS
  /* attempt parallel-index promotion now that need_count_only is resolved; may rewrite scan_id->type to S_PARALLEL_INDEX_SCAN. */
  if (scan_id->type == S_INDX_SCAN && scan_id->s.isid.parallel_pending != NULL)
    {
      ret = scan_try_promote_parallel_index_scan (thread_p, scan_id);
      if (ret != NO_ERROR)
	{
	  goto exit_on_error;
	}
    }
#endif /* SERVER_MODE && !WINDOWS */

  switch (scan_id->type)
    {
    case S_HEAP_SCAN:
    case S_HEAP_SCAN_RECORD_INFO:
      hsidp = &scan_id->s.hsid;
      UT_CAST_TO_NULL_HEAP_OID (&hsidp->hfid, &hsidp->curr_oid);
      if (!OID_IS_ROOTOID (&hsidp->cls_oid))
	{
	  mvcc_snapshot = logtb_get_mvcc_snapshot (thread_p);
	  if (mvcc_snapshot == NULL)
	    {
	      goto exit_on_error;
	    }
	}
      if (scan_id->grouped)
	{
	  ret = heap_scanrange_start (thread_p, &hsidp->scan_range, &hsidp->hfid, &hsidp->cls_oid, mvcc_snapshot);
	  if (ret != NO_ERROR)
	    {
	      goto exit_on_error;
	    }
	  hsidp->scanrange_inited = true;
	}
      else
	{
	  /* A new argument(is_indexscan = false) is appended */
	  ret =
	    heap_scancache_start (thread_p, &hsidp->scan_cache, &hsidp->hfid, &hsidp->cls_oid, scan_id->fixed,
				  mvcc_snapshot, scan_id->cached_scan);
	  if (ret != NO_ERROR)
	    {
	      goto exit_on_error;
	    }
	  hsidp->scancache_inited = true;

	  if (hsidp->sector_order && mvcc_snapshot != NULL && mvcc_snapshot->build_serial != hsidp->page_list_build)
	    {
	      /* a nested statement rebuilt the READ COMMITTED snapshot after the bitmap: pages allocated since may
	       * hold rows it sees, so the rest of this open follows the page links (the next open collects again) */
	      hsidp->sector_order = false;
	      hsidp->page_list = NULL;
	    }
	  /* the walk starts at the bitmap's first page */
	  hsidp->page_list_sect = 0;
	  hsidp->page_list_pgoffset = 0;
	  VPID_SET_NULL (&hsidp->page_list_vpid);
	}
      if (hsidp->caches_inited != true)
	{
	  hsidp->pred_attrs.attr_cache->num_values = -1;
	  ret =
	    heap_attrinfo_start (thread_p, &hsidp->cls_oid, hsidp->pred_attrs.num_attrs, hsidp->pred_attrs.attr_ids,
				 hsidp->pred_attrs.attr_cache);
	  if (ret != NO_ERROR)
	    {
	      goto exit_on_error;
	    }
	  hsidp->rest_attrs.attr_cache->num_values = -1;
	  ret =
	    heap_attrinfo_start (thread_p, &hsidp->cls_oid, hsidp->rest_attrs.num_attrs, hsidp->rest_attrs.attr_ids,
				 hsidp->rest_attrs.attr_cache);
	  if (ret != NO_ERROR)
	    {
	      heap_attrinfo_end (thread_p, hsidp->pred_attrs.attr_cache);
	      goto exit_on_error;
	    }
	  scan_mark_written_only (hsidp->rest_regu_list, hsidp->rest_attrs.attr_cache);
	  if (hsidp->cache_recordinfo != NULL)
	    {
	      /* initialize cache_recordinfo values */
	      for (i = 0; i < HEAP_RECORD_INFO_COUNT; i++)
		{
		  db_make_null (hsidp->cache_recordinfo[i]);
		}
	    }
	  hsidp->caches_inited = true;
	  /* flag the leftmost predicate term's column(s) to stay eager; once per (re)arm with the cache init */
	  eval_mark_first_term_attrs (hsidp->scan_pred.pred_expr, hsidp->pred_attrs.attr_cache);
	  /* nothing left to defer -> skip lazy mode for this scan */
	  eval_disable_lazy_read (hsidp->pred_attrs.attr_cache);
	}
      ret = scan_heap_init_oos_read_ahead (thread_p, scan_id);
      if (ret != NO_ERROR)
	{
	  goto exit_on_error;
	}
      break;
    case S_PARALLEL_HEAP_SCAN:
#if SERVER_MODE && !WINDOWS
      scan_start_parallel_heap_scan (thread_p, scan_id);
#endif /* SERVER_MODE && !WINDOWS */
      break;
    case S_PARALLEL_LIST_SCAN:
#if SERVER_MODE && !WINDOWS
      scan_start_parallel_list_scan (thread_p, scan_id);
#endif /* SERVER_MODE && !WINDOWS */
      break;
    case S_PARALLEL_INDEX_SCAN:
#if SERVER_MODE && !WINDOWS
      scan_start_parallel_index_scan (thread_p, scan_id);
#endif /* SERVER_MODE && !WINDOWS */
      break;
    case S_HEAP_PAGE_SCAN:
      VPID_SET_NULL (&scan_id->s.hpsid.curr_vpid);
      break;

    case S_CLASS_ATTR_SCAN:
      hsidp = &scan_id->s.hsid;
      hsidp->pred_attrs.attr_cache->num_values = -1;
      if (hsidp->caches_inited != true)
	{
	  ret =
	    heap_attrinfo_start (thread_p, &hsidp->cls_oid, hsidp->pred_attrs.num_attrs, hsidp->pred_attrs.attr_ids,
				 hsidp->pred_attrs.attr_cache);
	  if (ret != NO_ERROR)
	    {
	      goto exit_on_error;
	    }
	  hsidp->rest_attrs.attr_cache->num_values = -1;
	  ret =
	    heap_attrinfo_start (thread_p, &hsidp->cls_oid, hsidp->rest_attrs.num_attrs, hsidp->rest_attrs.attr_ids,
				 hsidp->rest_attrs.attr_cache);
	  if (ret != NO_ERROR)
	    {
	      heap_attrinfo_end (thread_p, hsidp->pred_attrs.attr_cache);
	      goto exit_on_error;
	    }
	  scan_mark_written_only (hsidp->rest_regu_list, hsidp->rest_attrs.attr_cache);
	  hsidp->caches_inited = true;
	}
      break;
    case S_INDX_SCAN:
      isidp = &scan_id->s.isid;
      if (!OID_IS_ROOTOID (&isidp->cls_oid))
	{
	  mvcc_snapshot = logtb_get_mvcc_snapshot (thread_p);
	  if (mvcc_snapshot == NULL)
	    {
	      goto exit_on_error;
	    }
	}

      /* A new argument(is_indexscan = true) is appended */
      ret =
	heap_scancache_start (thread_p, &isidp->scan_cache, &isidp->hfid, &isidp->cls_oid, scan_id->fixed,
			      mvcc_snapshot);
      if (ret != NO_ERROR)
	{
	  goto exit_on_error;
	}
      isidp->scancache_inited = true;
      if (isidp->caches_inited != true)
	{
	  if (isidp->range_pred.regu_list != NULL)
	    {
	      isidp->range_attrs.attr_cache->num_values = -1;
	      ret =
		heap_attrinfo_start (thread_p, &isidp->cls_oid, isidp->range_attrs.num_attrs,
				     isidp->range_attrs.attr_ids, isidp->range_attrs.attr_cache);
	      if (ret != NO_ERROR)
		{
		  goto exit_on_error;
		}
	    }
	  if (isidp->key_pred.regu_list != NULL)
	    {
	      isidp->key_attrs.attr_cache->num_values = -1;
	      ret =
		heap_attrinfo_start (thread_p, &isidp->cls_oid, isidp->key_attrs.num_attrs, isidp->key_attrs.attr_ids,
				     isidp->key_attrs.attr_cache);
	      if (ret != NO_ERROR)
		{
		  if (isidp->range_pred.regu_list != NULL)
		    {
		      heap_attrinfo_end (thread_p, isidp->range_attrs.attr_cache);
		    }
		  goto exit_on_error;
		}
	    }
	  isidp->pred_attrs.attr_cache->num_values = -1;
	  ret =
	    heap_attrinfo_start (thread_p, &isidp->cls_oid, isidp->pred_attrs.num_attrs, isidp->pred_attrs.attr_ids,
				 isidp->pred_attrs.attr_cache);
	  if (ret != NO_ERROR)
	    {
	      if (isidp->range_pred.regu_list != NULL)
		{
		  heap_attrinfo_end (thread_p, isidp->range_attrs.attr_cache);
		}
	      if (isidp->key_pred.regu_list != NULL)
		{
		  heap_attrinfo_end (thread_p, isidp->key_attrs.attr_cache);
		}
	      goto exit_on_error;
	    }
	  isidp->rest_attrs.attr_cache->num_values = -1;
	  ret =
	    heap_attrinfo_start (thread_p, &isidp->cls_oid, isidp->rest_attrs.num_attrs, isidp->rest_attrs.attr_ids,
				 isidp->rest_attrs.attr_cache);
	  if (ret != NO_ERROR)
	    {
	      if (isidp->range_pred.regu_list != NULL)
		{
		  heap_attrinfo_end (thread_p, isidp->range_attrs.attr_cache);
		}
	      if (isidp->key_pred.regu_list != NULL)
		{
		  heap_attrinfo_end (thread_p, isidp->key_attrs.attr_cache);
		}
	      heap_attrinfo_end (thread_p, isidp->pred_attrs.attr_cache);
	      goto exit_on_error;
	    }
	  scan_mark_written_only (isidp->rest_regu_list, isidp->rest_attrs.attr_cache);
	  isidp->caches_inited = true;
	  /* flag the leftmost predicate term's column(s) to stay eager; once per (re)arm with the cache init */
	  eval_mark_first_term_attrs (isidp->scan_pred.pred_expr, isidp->pred_attrs.attr_cache);
	  /* nothing left to defer -> skip lazy mode for this scan */
	  eval_disable_lazy_read (isidp->pred_attrs.attr_cache);
	}
      isidp->oids_count = 0;
      isidp->curr_keyno = -1;
      isidp->curr_oidno = -1;
      isidp->one_range = false;
      break;

    case S_INDX_KEY_INFO_SCAN:
      isidp = &scan_id->s.isid;

      if (!isidp->caches_inited)
	{
	  for (i = 0; i < BTREE_KEY_INFO_COUNT; i++)
	    {
	      db_make_null (isidp->key_info_values[i]);
	    }
	}
      isidp->caches_inited = true;
      isidp->oids_count = 0;
      isidp->curr_keyno = -1;
      isidp->curr_oidno = -1;
      break;

    case S_INDX_NODE_INFO_SCAN:
      insidp = &scan_id->s.insid;

      if (!insidp->caches_inited)
	{
	  for (i = 0; i < BTREE_NODE_INFO_COUNT; i++)
	    {
	      db_make_null (insidp->node_info_values[i]);
	    }
	  insidp->caches_inited = true;
	}
      BTREE_NODE_SCAN_INIT (&insidp->btns);
      break;

    case S_LIST_SCAN:
      llsidp = &scan_id->s.llsid;
      /* open list file scan */
      if (qfile_open_list_scan (llsidp->list_id, &llsidp->lsid) != NO_ERROR)
	{
	  goto exit_on_error;
	}
      qfile_start_scan_fix (thread_p, &llsidp->lsid);
      break;

    case S_SHOWSTMT_SCAN:
      if (showstmt_start_scan (thread_p, scan_id) != NO_ERROR)
	{
	  goto exit_on_error;
	}
      break;

    case S_VALUES_SCAN:
      rvsidp = &scan_id->s.rvsid;
      if (rvsidp->regu_list == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_INVALID_XASLNODE, 0);
	  goto exit_on_error;
	}

      for (list_node = rvsidp->regu_list; list_node; list_node = list_node->next)
	{
	  regu_value_list = list_node->value.value.reguval_list;
	  assert (regu_value_list != NULL && regu_value_list->regu_list != NULL);

	  regu_value_list->current_value = regu_value_list->regu_list;
	}
      break;

    case S_SET_SCAN:
      ssidp = &scan_id->s.ssid;
      db_make_null (&ssidp->set);
      break;

    case S_JSON_TABLE_SCAN:
      jtidp = &scan_id->s.jtid;
      // todo: what else to add here?
      break;

    case S_HASH_PROBE_SCAN:
      break;

    case S_METHOD_SCAN:
    case S_DBLINK_SCAN:
      break;

    default:
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_INVALID_XASLNODE, 0);
      goto exit_on_error;
    }				/* switch (scan_id->type) */

  /* set scan status as started */
  scan_id->position = S_BEFORE;
  scan_id->direction = S_FORWARD;
  scan_id->status = S_STARTED;
  scan_id->qualified_block = false;
  scan_id->single_fetched = false;
  scan_id->null_fetched = false;

  return ret;

exit_on_error:

  return (ret == NO_ERROR && (ret = er_errid ()) == NO_ERROR) ? ER_FAILED : ret;
}

/*
 * scan_reset_scan_block () - Move the scan back to the beginning point inside the current scan block.
 *   return: S_SUCCESS, S_END, S_ERROR
 *   s_id(in/out): Scan identifier
 *
 * Note: If you feel the need
 */
SCAN_CODE
scan_reset_scan_block (THREAD_ENTRY * thread_p, SCAN_ID * s_id)
{
  SCAN_CODE status = S_SUCCESS;

  s_id->single_fetched = false;
  s_id->null_fetched = false;

  switch (s_id->type)
    {
    case S_HEAP_SCAN:
      if (s_id->grouped)
	{
	  OID_SET_NULL (&s_id->s.hsid.curr_oid);
	}
      else
	{
	  s_id->position = (s_id->direction == S_FORWARD) ? S_BEFORE : S_AFTER;
	  OID_SET_NULL (&s_id->s.hsid.curr_oid);
	  if (s_id->s.hsid.batch_started)
	    {
	      scan_batch_rewind (thread_p, s_id);
	    }
	  if (s_id->s.hsid.sector_order && s_id->s.hsid.scancache_inited
	      && s_id->s.hsid.scan_cache.mvcc_snapshot != NULL
	      && s_id->s.hsid.scan_cache.mvcc_snapshot->build_serial != s_id->s.hsid.page_list_build)
	    {
	      /* the snapshot was rebuilt after the bitmap (see scan_start_scan ()): the links from here on */
	      s_id->s.hsid.sector_order = false;
	      s_id->s.hsid.page_list = NULL;
	    }
	  /* the next pass walks the same page bitmap from its start */
	  s_id->s.hsid.page_list_sect = 0;
	  s_id->s.hsid.page_list_pgoffset = 0;
	  VPID_SET_NULL (&s_id->s.hsid.page_list_vpid);
	  if (!s_id->s.hsid.sector_order)
	    {
	      s_id->s.hsid.oos_ra.enabled = false;
	      s_id->s.hsid.oos_ra.armed = false;
	    }
	  s_id->s.hsid.oos_ra.ahead_eof = false;
	  s_id->s.hsid.oos_ra.window_pages = 0;
	  s_id->s.hsid.oos_ra.pages_consumed = 0;
	  s_id->s.hsid.oos_ra.pages_hinted = 0;
	  s_id->s.hsid.oos_ra.ahead_sect = 0;
	  s_id->s.hsid.oos_ra.ahead_pgoffset = 0;
	}
      /* the next pass reads its pages afresh, not from the copy the last pass took */
      VPID_SET_NULL (&s_id->s.hsid.scan_cache.local_cache_vpid);
      break;


#if SERVER_MODE && !WINDOWS
    case S_PARALLEL_HEAP_SCAN:
      if (scan_reset_scan_block_parallel_heap_scan (thread_p, s_id) != NO_ERROR)
	{
	  status = S_ERROR;
	  break;
	}
      break;
    case S_PARALLEL_LIST_SCAN:
      if (scan_reset_scan_block_parallel_list_scan (thread_p, s_id) != NO_ERROR)
	{
	  status = S_ERROR;
	  break;
	}
      break;
    case S_PARALLEL_INDEX_SCAN:
      if (scan_reset_scan_block_parallel_index_scan (thread_p, s_id) != NO_ERROR)
	{
	  status = S_ERROR;
	  break;
	}
      break;
#endif /* SERVER_MODE && !WINDOWS */

    case S_INDX_SCAN:
      if (s_id->grouped)
	{
	  if (s_id->direction == S_FORWARD && s_id->s.isid.iscan_oid_order == true)
	    {
	      s_id->s.isid.curr_oidno = s_id->s.isid.oids_count;
	      s_id->direction = S_BACKWARD;
	    }
	  else
	    {
	      s_id->s.isid.curr_oidno = -1;
	      s_id->direction = S_FORWARD;
	    }

	  /* reinitialize index skip scan structure */
	  if (scan_init_iss (&s_id->s.isid) != NO_ERROR)
	    {
	      status = S_ERROR;
	      break;
	    }
	}
      else
	{
	  INDX_COV *indx_cov_p;

	  /* a scan read again starts its bitmap again */
	  scan_index_bitmap_free (thread_p, &s_id->s.isid);
	  s_id->s.isid.curr_oidno = -1;
	  s_id->s.isid.curr_keyno = -1;
	  s_id->position = S_BEFORE;
	  BTREE_RESET_SCAN (&s_id->s.isid.bt_scan);

	  /* reset key limits */
	  if (s_id->s.isid.indx_info)
	    {
	      if (scan_init_index_key_limit (thread_p, &s_id->s.isid, &s_id->s.isid.indx_info->key_info, s_id->vd) !=
		  NO_ERROR)
		{
		  status = S_ERROR;
		  break;
		}
	    }

	  /* reinitialize index skip scan structure */
	  if (scan_init_iss (&s_id->s.isid) != NO_ERROR)
	    {
	      status = S_ERROR;
	      break;
	    }

	  /* reset index covering */
	  indx_cov_p = &(s_id->s.isid.indx_cov);
	  if (indx_cov_p->lsid != NULL)
	    {
	      qfile_close_scan (thread_p, indx_cov_p->lsid);
	    }

	  if (indx_cov_p->list_id != NULL && scan_empty_indx_cov_list (thread_p, indx_cov_p) != NO_ERROR)
	    {
	      status = S_ERROR;
	      break;
	    }
	}
      break;

    case S_LIST_SCAN:
      /* may have scanned some already so clean up */
      qfile_end_scan_fix (thread_p, &s_id->s.llsid.lsid);
      qfile_close_scan (thread_p, &s_id->s.llsid.lsid);

      /* open list file scan for this outer row */
      if (qfile_open_list_scan (s_id->s.llsid.list_id, &s_id->s.llsid.lsid) != NO_ERROR)
	{
	  status = S_ERROR;
	  break;
	}
      qfile_start_scan_fix (thread_p, &s_id->s.llsid.lsid);
      s_id->position = S_BEFORE;
      s_id->s.llsid.lsid.position = S_BEFORE;
      break;

    case S_SHOWSTMT_SCAN:
      s_id->s.stsid.cursor = 0;
      s_id->position = S_BEFORE;
      break;

    case S_CLASS_ATTR_SCAN:
    case S_SET_SCAN:
    case S_JSON_TABLE_SCAN:
    case S_HASH_PROBE_SCAN:
      s_id->position = S_BEFORE;
      break;

    case S_DBLINK_SCAN:
      status = dblink_scan_reset (&s_id->s.dblid.scan_info);
      break;

    default:
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_INVALID_XASLNODE, 0);
      status = S_ERROR;
      break;
    }				/* switch (s_id->type) */

  return status;
}

/*
 * scan_next_scan_block () - Move the scan to the next scan block.
 *                    If there are no more scan blocks left, S_END is returned.
 *   return: S_SUCCESS, S_END, S_ERROR
 *   s_id(in/out): Scan identifier
 *
 * Note: If you feel the need
 */
SCAN_CODE
scan_next_scan_block (THREAD_ENTRY * thread_p, SCAN_ID * s_id)
{
  SCAN_CODE sp_scan;

  s_id->single_fetched = false;
  s_id->null_fetched = false;
  s_id->qualified_block = false;

  switch (s_id->type)
    {
    case S_HEAP_SCAN:
    case S_HEAP_SCAN_RECORD_INFO:
    case S_HEAP_PAGE_SCAN:
    case S_PARALLEL_HEAP_SCAN:
    case S_PARALLEL_LIST_SCAN:
    case S_PARALLEL_INDEX_SCAN:
      if (s_id->grouped)
	{
	  /* grouped, fixed scan */
	  if (s_id->direction == S_FORWARD)
	    {
	      sp_scan = heap_scanrange_to_following (thread_p, &s_id->s.hsid.scan_range, NULL);
	    }
	  else
	    {
	      sp_scan = heap_scanrange_to_prior (thread_p, &s_id->s.hsid.scan_range, NULL);
	    }

	  if (sp_scan == S_SUCCESS || sp_scan == S_END)
	    {
	      return sp_scan;
	    }
	  else
	    {
	      return S_ERROR;
	    }
	}
      else
	{
	  if (s_id->direction == S_FORWARD)
	    {
	      if (s_id->position == S_BEFORE)
		{
		  return S_SUCCESS;
		}
	      else
		{
		  return S_END;
		}
	    }
	  else
	    {
	      if (s_id->position == S_AFTER)
		{
		  return S_SUCCESS;
		}
	      else
		{
		  return S_END;
		}
	    }
	}

    case S_INDX_SCAN:
      if (s_id->grouped)
	{
	  if ((s_id->direction == S_FORWARD && s_id->position == S_BEFORE)
	      || (!BTREE_END_OF_SCAN (&s_id->s.isid.bt_scan) || s_id->s.isid.indx_info->range_type == R_KEYLIST
		  || s_id->s.isid.indx_info->range_type == R_RANGELIST))
	    {
	      if (!(s_id->position == S_BEFORE && s_id->s.isid.one_range == true))
		{
		  /* get the next set of object identifiers specified in the range */
		  if (scan_get_index_oidset (thread_p, s_id, NULL, NULL) != NO_ERROR)
		    {
		      return S_ERROR;
		    }

		  if (s_id->s.isid.oids_count == 0)
		    {		/* range is empty */
		      s_id->position = S_AFTER;
		      return S_END;
		    }

		  if (s_id->position == S_BEFORE && BTREE_END_OF_SCAN (&s_id->s.isid.bt_scan)
		      && s_id->s.isid.indx_info->range_type != R_KEYLIST
		      && s_id->s.isid.indx_info->range_type != R_RANGELIST)
		    {
		      s_id->s.isid.one_range = true;
		    }
		}

	      if (s_id->s.isid.iscan_oid_order == true)
		{
		  s_id->position = S_ON;
		  s_id->direction = S_BACKWARD;
		  s_id->s.isid.curr_oidno = s_id->s.isid.oids_count;
		}

	      return S_SUCCESS;
	    }
	  else
	    {
	      s_id->position = S_AFTER;
	      return S_END;
	    }
	}
      else
	{
	  return ((s_id->position == S_BEFORE) ? S_SUCCESS : S_END);
	}

    case S_INDX_KEY_INFO_SCAN:
    case S_INDX_NODE_INFO_SCAN:
      if (s_id->grouped)
	{
	  assert (0);
	  return S_ERROR;
	}
      return ((s_id->position == S_BEFORE) ? S_SUCCESS : S_END);

    case S_CLASS_ATTR_SCAN:
    case S_LIST_SCAN:
    case S_SHOWSTMT_SCAN:
    case S_SET_SCAN:
    case S_METHOD_SCAN:
    case S_DBLINK_SCAN:
    case S_JSON_TABLE_SCAN:
    case S_VALUES_SCAN:
      return (s_id->position == S_BEFORE) ? S_SUCCESS : S_END;
    case S_HASH_PROBE_SCAN:
      if (s_id->position == S_BEFORE)
	{
	  s_id->position = S_ON;
	  return S_SUCCESS;
	}
      return S_END;
    default:
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_INVALID_XASLNODE, 0);
      return S_ERROR;
    }
}

/*
 * scan_clear_iss_key_value () - release the value that index skip scan wrote into the first operand of a key
 *				 range bound and put back the NULL of the term XASL generation made up for it
 *   key(in/out): key1 or key2 of a key range (may be NULL)
 */
static void
scan_clear_iss_key_value (REGU_VARIABLE * key)
{
  REGU_VARIABLE *first;

  if (key == NULL || key->type != TYPE_FUNC || key->value.funcp == NULL || key->value.funcp->operand == NULL)
    {
      return;
    }

  first = &key->value.funcp->operand->value;
  if (first->type == TYPE_DBVAL)
    {
      pr_clear_value (&first->value.dbval);
      db_make_null (&first->value.dbval);
    }
}

/*
 * scan_end_scan () -End the scan process on the given scan identifier.
 *   return:
 *   scan_id(in/out): Scan identifier
 *
 * Note: If you feel the need
 */
void
scan_end_scan (THREAD_ENTRY * thread_p, SCAN_ID * scan_id)
{
  HEAP_SCAN_ID *hsidp;
  INDX_SCAN_ID *isidp;
  LLIST_SCAN_ID *llsidp;
  REGU_VALUES_SCAN_ID *rvsidp;
  SET_SCAN_ID *ssidp;
  JSON_TABLE_SCAN_ID *jtidp;

  if (scan_id == NULL)
    {
      return;
    }

  if ((scan_id->status == S_ENDED) || (scan_id->status == S_CLOSED))
    {
      return;
    }

  switch (scan_id->type)
    {
    case S_HEAP_SCAN:
    case S_HEAP_SCAN_RECORD_INFO:
      hsidp = &scan_id->s.hsid;

      /* do not free attr_cache here. xs_clear_access_spec_list() will free attr_caches. */

      if (scan_id->grouped)
	{
	  if (hsidp->scanrange_inited)
	    {
	      heap_scanrange_end (thread_p, &hsidp->scan_range);
	    }
	}
      else
	{
	  if (hsidp->batch_started)
	    {
	      scan_batch_release_page (thread_p, hsidp);
	    }
	  if (hsidp->scancache_inited)
	    {
	      (void) heap_scancache_end (thread_p, &hsidp->scan_cache);
	    }
	}
      /* the plan, the chunk and the buffers go to the spec's keep for the scan's next open (SCAN_BATCH_KEEP) */
      scan_batch_park (thread_p, hsidp);
      hsidp->batch_state = 0;
      hsidp->batch_started = false;
      hsidp->batch_rowmode = false;
      hsidp->batch_iter = false;
      hsidp->batch_page_more = false;
      hsidp->batch_pos = 0;
      hsidp->batch_rtf_xasl = NULL;

      /* switch scan direction for further iterations */
      if (scan_id->direction == S_FORWARD)
	{
	  scan_id->direction = S_BACKWARD;
	}
      else
	{
	  scan_id->direction = S_FORWARD;
	}
      break;

    case S_PARALLEL_HEAP_SCAN:
#if SERVER_MODE && !WINDOWS
      scan_end_parallel_heap_scan (thread_p, scan_id);
#endif /* SERVER_MODE && !WINDOWS */
      break;

    case S_PARALLEL_LIST_SCAN:
#if SERVER_MODE && !WINDOWS
      scan_end_parallel_list_scan (thread_p, scan_id);
#endif /* SERVER_MODE && !WINDOWS */
      break;

    case S_PARALLEL_INDEX_SCAN:
#if SERVER_MODE && !WINDOWS
      scan_end_parallel_index_scan (thread_p, scan_id);
#endif /* SERVER_MODE && !WINDOWS */
      break;

    case S_CLASS_ATTR_SCAN:
      /* do not free attr_cache here. xs_clear_access_spec_list() will free attr_caches. */
      break;

    case S_INDX_SCAN:
      isidp = &scan_id->s.isid;

      /* do not free attr_cache here. xs_clear_access_spec_list() will free attr_caches. */

      scan_index_bitmap_free (thread_p, isidp);
      if (isidp->scancache_inited)
	{
	  (void) heap_scancache_end (thread_p, &isidp->scan_cache);
	}
      scan_clear_index_key_vals (isidp);
      /* clear all the used keys */
      btree_scan_clear_key (&(isidp->bt_scan));
      if (isidp->iss.use && isidp->indx_info != NULL)
	{
	  /* scan_get_next_iss_value () copied the first column's values into the first operand of the key ranges,
	   * in the heap of the thread that ran the scan. Release them here, on that thread: a parallel worker runs
	   * the scan of a block for the main thread, and the main thread's qexec_clear_xasl () would free them in
	   * its own heap. */
	  KEY_INFO *key_info = &isidp->indx_info->key_info;
	  int i;

	  for (i = 0; i < key_info->key_cnt; i++)
	    {
	      scan_clear_iss_key_value (key_info->key_ranges[i].key1);
	      scan_clear_iss_key_value (key_info->key_ranges[i].key2);
	    }
	}
      /* clear last_key */
      (void) scan_init_iss (isidp);
      break;

    case S_LIST_SCAN:
      llsidp = &scan_id->s.llsid;
      qfile_end_scan_fix (thread_p, &llsidp->lsid);
      qfile_close_scan (thread_p, &llsidp->lsid);
      break;

    case S_SHOWSTMT_SCAN:
      showstmt_end_scan (thread_p, scan_id);
      break;

    case S_VALUES_SCAN:
      rvsidp = &scan_id->s.rvsid;
      break;

    case S_SET_SCAN:
      ssidp = &scan_id->s.ssid;
      pr_clear_value (&ssidp->set);
      break;

    case S_JSON_TABLE_SCAN:
      jtidp = &scan_id->s.jtid;
      jtidp->end (thread_p);
      break;

    case S_HASH_PROBE_SCAN:
      break;

    case S_METHOD_SCAN:
    case S_DBLINK_SCAN:
      break;

    default:
      break;
    }

  scan_id->status = S_ENDED;
}

/*
 * scan_free_hash_list_scan () - free the hash list scan table idempotently.
 *   return:
 *   thread_p(in): Thread entry.
 *   hlsid_p(in/out): hash list scan holding the hash table to free;
 *                    its table pointer is nulled out
 */
void
scan_free_hash_list_scan (THREAD_ENTRY * thread_p, HASH_LIST_SCAN * hlsid_p)
{
  switch (hlsid_p->hash_list_scan_type)
    {
    case HASH_METH_NOT_USE:
      /* no hash table was built for this list scan; nothing to free */
      break;

    case HASH_METH_IN_MEM:
    case HASH_METH_HYBRID:
      if (hlsid_p->memory.hash_table != NULL)
	{
	  mht_destroy_hls (hlsid_p->memory.hash_table);
	  hlsid_p->memory.hash_table = NULL;
	}
      break;

    case HASH_METH_HASH_FILE:
      if (hlsid_p->file.hash_table != NULL)
	{
	  fhs_destroy (thread_p, hlsid_p->file.hash_table);
	  db_private_free_and_init (thread_p, hlsid_p->file.hash_table);
	}
      break;

    default:
      /* impossible case */
      assert_release_error (false);
      break;
    }
  workmem_area_release (&hlsid_p->wm_area);
}

/*
 * scan_close_scan () - The scan identifier is closed and allocated areas and page buffers are freed.
 *   return:
 *   scan_id(in/out): Scan identifier
 *
 * Note: If you feel the need
 */
void
scan_close_scan (THREAD_ENTRY * thread_p, SCAN_ID * scan_id)
{
  INDX_SCAN_ID *isidp;
  SHOWSTMT_SCAN_ID *stsidp;
  LLIST_SCAN_ID *llsidp;

  if (scan_id == NULL || scan_id->status == S_CLOSED)
    {
      return;
    }

  switch (scan_id->type)
    {

    case S_HEAP_SCAN:
    case S_HEAP_SCAN_RECORD_INFO:
    case S_HEAP_PAGE_SCAN:
    case S_CLASS_ATTR_SCAN:
    case S_VALUES_SCAN:
      break;

    case S_PARALLEL_HEAP_SCAN:
#if SERVER_MODE && !WINDOWS
      scan_close_parallel_heap_scan (thread_p, scan_id);
#endif /* SERVER_MODE && !WINDOWS */
      break;

    case S_PARALLEL_LIST_SCAN:
#if SERVER_MODE && !WINDOWS
      scan_close_parallel_list_scan (thread_p, scan_id);
#endif /* SERVER_MODE && !WINDOWS */
      break;

    case S_PARALLEL_INDEX_SCAN:
#if SERVER_MODE && !WINDOWS
      scan_close_parallel_index_scan (thread_p, scan_id);
#endif /* SERVER_MODE && !WINDOWS */
      break;

    case S_INDX_SCAN:
      isidp = &scan_id->s.isid;

      scan_index_bitmap_free (thread_p, isidp);
#if SERVER_MODE && !WINDOWS
      /* drop pending capture if start_scan never ran (open-then-abort path). */
      if (isidp->parallel_pending != NULL)
	{
	  scan_clear_parallel_index_pending (thread_p, scan_id);
	}
#endif /* SERVER_MODE && !WINDOWS */

      if (isidp->key_vals)
	{
	  isidp->key_vals = NULL;
	}
      isidp->key_cnt = 0;

      /* free allocated memory for the scan */
      isidp->bt_attr_ids = NULL;
      if (isidp->vstr_ids)
	{
	  db_private_free_and_init (thread_p, isidp->vstr_ids);
	}
      if (isidp->oid_list != NULL)
	{
	  scan_free_iscan_oid_buf_list (isidp->oid_list);
	  isidp->oid_list = NULL;
	}

      /* free index key copy_buf */
      if (isidp->copy_buf)
	{
	  db_private_free_and_init (thread_p, isidp->copy_buf);
	}

      /* free index covering */
      if (isidp->indx_cov.lsid != NULL)
	{
	  qfile_close_scan (thread_p, isidp->indx_cov.lsid);
	  db_private_free_and_init (thread_p, isidp->indx_cov.lsid);
	}
      if (isidp->indx_cov.type_list != NULL)
	{
	  if (isidp->indx_cov.type_list->domp != NULL)
	    {
	      db_private_free_and_init (thread_p, isidp->indx_cov.type_list->domp);
	    }
	  db_private_free_and_init (thread_p, isidp->indx_cov.type_list);
	}
      if (isidp->indx_cov.tplrec != NULL)
	{
	  if (isidp->indx_cov.tplrec->tpl != NULL)
	    {
	      db_private_free_and_init (thread_p, isidp->indx_cov.tplrec->tpl);
	    }
	  db_private_free_and_init (thread_p, isidp->indx_cov.tplrec);
	}

      /* free multiple range optimization struct */
      if (isidp->multi_range_opt.top_n_items != NULL)
	{
	  int i;

	  for (i = 0; i < isidp->multi_range_opt.size; i++)
	    {
	      if (isidp->multi_range_opt.top_n_items[i] != NULL)
		{
		  pr_clear_value (&(isidp->multi_range_opt.top_n_items[i]->index_value));
		  db_private_free_and_init (thread_p, isidp->multi_range_opt.top_n_items[i]);
		}
	    }
	  db_private_free_and_init (thread_p, isidp->multi_range_opt.top_n_items);
	  isidp->multi_range_opt.top_n_items = NULL;
	  db_private_free_and_init (thread_p, isidp->multi_range_opt.tplrec.tpl);
	  isidp->multi_range_opt.tplrec.tpl = 0;
	}
      /* free buffer */
      if (isidp->multi_range_opt.buffer != NULL)
	{
	  db_private_free_and_init (thread_p, isidp->multi_range_opt.buffer);
	}
      if (isidp->multi_range_opt.sort_att_idx != NULL)
	{
	  db_private_free_and_init (thread_p, isidp->multi_range_opt.sort_att_idx);
	}
      if (isidp->multi_range_opt.is_desc_order != NULL)
	{
	  db_private_free_and_init (thread_p, isidp->multi_range_opt.is_desc_order);
	}
      if (isidp->multi_range_opt.sort_col_dom != NULL)
	{
	  db_private_free_and_init (thread_p, isidp->multi_range_opt.sort_col_dom);
	}
      memset ((void *) (&(isidp->multi_range_opt)), 0, sizeof (MULTI_RANGE_OPT));
      btree_range_scan_free_matched_idx (&isidp->bt_scan);
      break;

    case S_LIST_SCAN:
      llsidp = &scan_id->s.llsid;
      /* clear hash list scan table */
#if HASH_LIST_SCAN_DUMP_HASH_TABLE
      if (llsidp->hlsid.hash_list_scan_type == HASH_METH_IN_MEM
	  || llsidp->hlsid.hash_list_scan_type == HASH_METH_HYBRID)
	{
	  if (llsidp->list_id->tuple_cnt <= DUMP_HASH_TABLE_LIMIT)
	    {
	      (void) mht_dump_hls (thread_p, stdout, llsidp->hlsid.memory.hash_table, 1, qdata_print_hash_scan_entry,
				   (void *) &(llsidp->list_id->type_list),
				   (void *) &(llsidp->hlsid.hash_list_scan_type));
	      printf ("temp file : tuple count = %ld, file_size = %dK\n", llsidp->list_id->tuple_cnt,
		      llsidp->list_id->page_cnt * 16);
	    }
	}
#endif
      scan_free_hash_list_scan (thread_p, &llsidp->hlsid);
      /* free temp keys and values */
      if (llsidp->hlsid.temp_key != NULL)
	{
	  qdata_free_hscan_key (thread_p, llsidp->hlsid.temp_key, llsidp->hlsid.temp_key->val_count);
	  llsidp->hlsid.temp_key = NULL;
	}
      break;

    case S_SHOWSTMT_SCAN:
      stsidp = &scan_id->s.stsid;
      if (stsidp->arg_values != NULL)
	{
	  db_private_free_and_init (thread_p, stsidp->arg_values);
	}
      if (stsidp->out_values != NULL)
	{
	  db_private_free_and_init (thread_p, stsidp->out_values);
	}
      break;

    case S_SET_SCAN:
      break;

    case S_METHOD_SCAN:
      scan_id->s.msid.close ();
      break;

    case S_DBLINK_SCAN:
      dblink_close_scan (thread_p, &scan_id->s.dblid.scan_info, false);
      break;

    case S_JSON_TABLE_SCAN:
    case S_HASH_PROBE_SCAN:
      break;

    default:
      /* S_VALUES_SCAN */
      break;
    }

  scan_id->status = S_CLOSED;
}

/*
 * call_get_next_index_oidset () - Wrapper for scan_get_next_oidset, accounts
 *                                 for scan variations, such as the "index
 *                                 skip scan" optimization.
 *   return: SCAN_CODE (S_SUCCESS, S_END, S_ERROR)
 *   thread_p (in):
 *   scan_id (in/out):
 *   isidp (in/out):
 *   should_go_to_next_value (in): see Notes
 *
 * Note:
 * This function tries to obtain the next set of OIDs for the scan to consume.
 * The real heavy-lifting function is get_next_index_oidset(), which we call,
 * this one is a wrapper.
 * If the "Index Skip Scan" optimization is used, we cycle through successive
 * values of the first index column until we find one that lets
 * get_index_oidset() return with some results.
 * We also handle the case where we are called just because a new crop of OIDs
 * is needed.
 *
 * The boolean should_go_to_next_value controls whether we skip to the next
 * value for the first index column, or we still have data to read for the
 * current value (i.e. because the buffer was full. It is controlled by
 * the caller by evaluating BTREE_END_OF_SCAN. If this is true, there are no
 * more OIDS for the current value of the first index column and we should
 * "skip" to the next one.
 */
static SCAN_CODE
call_get_next_index_oidset (THREAD_ENTRY * thread_p, SCAN_ID * scan_id, INDX_SCAN_ID * isidp,
			    bool should_go_to_next_value)
{
  DB_BIGINT *p_kl_upper = NULL;
  DB_BIGINT *p_kl_lower = NULL;
  int oids_cnt;

/*
 * WHILE (true)
 * {
 *  if (iss && should-skip-to-next-iss-value)
 *    obtain-next-iss-value() or return if it does not find anything;
 *
 *  get-index-oidset();
 *
 *  if (oids count == 0) // did not find anything
 *  {
 *    should-skip-to-next-iss-value = true;
 *    if (iss)
 *      continue; // to allow the while () to fetch the next value for the
 *		// first column in the index
 *  return S_END; // BTRS returned nothing and we are not in ISS mode. Leave.
 *  }
 *
 *  break; //at least one OID found. get out of the loop.
 *}
 */

  while (1)
    {
      if (isidp->iss.use && should_go_to_next_value)
	{
	  SCAN_CODE code = scan_get_next_iss_value (thread_p, scan_id, isidp);
	  if (code != S_SUCCESS)
	    {
	      /* anything wrong? or even end of scan? just leave */
	      return code;
	    }
	}

      p_kl_lower = isidp->key_limit_lower == -1 ? NULL : &isidp->key_limit_lower;
      p_kl_upper = isidp->key_limit_upper == -1 ? NULL : &isidp->key_limit_upper;

      if (scan_get_index_oidset (thread_p, scan_id, p_kl_upper, p_kl_lower) != NO_ERROR)
	{
	  return S_ERROR;
	}

      oids_cnt = isidp->multi_range_opt.use ? isidp->multi_range_opt.cnt : isidp->oids_count;

      if (oids_cnt == 0)
	{
	  if (isidp->iss.use)
	    {
	      should_go_to_next_value = true;
	      continue;
	    }
	  return S_END;		/* no ISS, no oids, this is the end of scan. */
	}

      /* We have at least one OID. Break the loop, allow normal processing. */
      break;
    }

  /* heap pages of the new buffer: the lookups tell the OS about them a window ahead, from the first window's size */
  isidp->ahead_next = INT_MAX;
  isidp->ahead_distance = 0;
  if (oids_cnt > 1 && isidp->oid_list != NULL && !isidp->multi_range_opt.use && !isidp->need_count_only
      && !SCAN_IS_INDEX_COVERED (isidp) && !scan_id->grouped)
    {
      isidp->ahead_next = 0;
      if (scan_id->single_fetch == QPROC_SINGLE_INNER || isidp->ahead_single)
	{
	  /* the inner scan of a NL semi/anti join and the scan of an EXISTS subquery stop at their first match, the
	   * scan of a block with an inst_num () condition (LIMIT) when the block has its rows: the first OID's page
	   * is read at once and the windows start after it, so a scan that stops at its first row tells the OS
	   * nothing */
	  isidp->ahead_next = 1;
	  isidp->ahead_distance = 1;
	}
    }

  return S_SUCCESS;
}

/*
 * scan_index_alloc_oid_buffer () - give an index scan the OID buffer a covering scan goes without
 *   return: error code
 *   isidp(in/out): index scan
 *
 * Note: A parallel index scan worker drains every key's OIDs through its scan's OID buffer, covering or not.
 */
#if defined(SERVER_MODE)
int
scan_index_alloc_oid_buffer (INDX_SCAN_ID * isidp)
{
  int error_code;

  if (isidp->oid_list != NULL)
    {
      return NO_ERROR;
    }
  error_code = scan_alloc_iscan_oid_buf_list (&isidp->oid_list);
  if (error_code != NO_ERROR)
    {
      return error_code;
    }
  /* the list comes with its limit set and no OID (scan_alloc_iscan_oid_buf_list ()) */
  isidp->curr_oidp = isidp->oid_list->oidp;
  return NO_ERROR;
}
#endif /* SERVER_MODE */

/*
 * scan_index_read_ahead () - tell the OS which heap pages the OIDs of the OID buffer from the one being looked up on
 *                            are, a window ahead
 *   return: pages named
 *   thread_p(in):
 *   isidp(in/out): index scan; oid_list->oidp[0, oids_count) the OIDs, curr_oidno the OID about to be looked up,
 *                  ahead_next the first OID not yet in a window (INT_MAX when every OID left was), ahead_distance
 *                  the size of the last whole window, ahead_limit the size a window grows to
 *   more(in): OIDs may follow the buffer's last one (a parallel index scan worker's buffer grows with the keys it
 *             evaluates ahead)
 *
 * Note: The lookups stay in the order of the buffer and read one page at a time; the OS reads the pages of the
 *       window together, so a lookup finds its page read or on its way. The caller calls it when the lookup is half a
 *       window (ahead_distance / 2) from ahead_next. A window holds twice the OIDs of the one before it and ends
 *       ahead_limit OIDs from the lookup at most, so no more than that many OIDs are told and not yet looked up.
 */
int
scan_index_read_ahead (THREAD_ENTRY * thread_p, INDX_SCAN_ID * isidp, bool more)
{
  VPID vpids[SCAN_INDEX_READ_AHEAD_DISTANCE];
  const OID *oids = isidp->oid_list->oidp;
  const int curr = isidp->curr_oidno;
  const int count = isidp->oids_count;
  const int distance = SCAN_INDEX_READ_AHEAD_NEXT (isidp);
  int start = MAX (isidp->ahead_next, curr);
  int end = MIN (count, curr + distance);
  int n = 0;
  int i;

  for (i = start; i < end; i++)
    {
      if (n == 0 || vpids[n - 1].pageid != oids[i].pageid || vpids[n - 1].volid != oids[i].volid)
	{
	  vpids[n].pageid = oids[i].pageid;
	  vpids[n].volid = oids[i].volid;
	  n++;
	}
    }
  isidp->ahead_next = (end == count && !more) ? INT_MAX : end;
  if (end == curr + distance)
    {
      /* a window cut short by the buffer's end does not make the next one larger */
      isidp->ahead_distance = distance;
    }

  if (n == 0 || (n == 1 && start == curr))
    {
      /* the one page of a window that starts here is the page the lookup reads right now */
      return 0;
    }
  return pgbuf_read_ahead (thread_p, vpids, n);
}

/*
 * scan_next_scan_local () - The scan is moved to the next scan item.
 *   return: SCAN_CODE (S_SUCCESS, S_END, S_ERROR)
 *   scan_id(in/out): Scan identifier
 *
 * Note: If there are no more scan items, S_END is returned. If an error occurs, S_ERROR is returned.
 */
static SCAN_CODE
scan_next_scan_local (THREAD_ENTRY * thread_p, SCAN_ID * scan_id)
{
  SCAN_CODE status;
  bool on_trace;
  UINT64 old_fetches = 0, old_ioreads = 0;
  TSC_TICKS start_tick, end_tick;
  TSCTIMEVAL tv_diff;
  SCAN_STATS old_scan_stats;
  OOS_READ_STATS old_oos_reads;

  on_trace = thread_is_on_trace (thread_p);
  if (on_trace)
    {
      tsc_getticks (&start_tick);

      old_fetches = perfmon_get_from_statistic (thread_p, PSTAT_PB_NUM_FETCHES);
      old_ioreads = perfmon_get_from_statistic (thread_p, PSTAT_PB_NUM_IOREADS);
      old_oos_reads = thread_p->oos_read_stats;

      if (scan_id->partition_stats != NULL)
	{
	  memcpy (&old_scan_stats, &scan_id->scan_stats, sizeof (SCAN_STATS));
	}
    }

  switch (scan_id->type)
    {
    case S_HEAP_SCAN:
    case S_HEAP_SCAN_RECORD_INFO:
      status = scan_next_heap_scan (thread_p, scan_id);
      break;

#if SERVER_MODE && !WINDOWS
    case S_PARALLEL_HEAP_SCAN:
      status = scan_next_parallel_heap_scan (thread_p, scan_id);
      break;
    case S_PARALLEL_LIST_SCAN:
      status = scan_next_parallel_list_scan (thread_p, scan_id);
      break;
    case S_PARALLEL_INDEX_SCAN:
      status = scan_next_parallel_index_scan (thread_p, scan_id);
      break;
#endif /* SERVER_MODE && !WINDOWS */

    case S_HEAP_PAGE_SCAN:
      status = scan_next_heap_page_scan (thread_p, scan_id);
      break;

    case S_CLASS_ATTR_SCAN:
      status = scan_next_class_attr_scan (thread_p, scan_id);
      break;

    case S_INDX_SCAN:
      status = scan_next_index_scan (thread_p, scan_id);
      break;

    case S_INDX_KEY_INFO_SCAN:
      status = scan_next_index_key_info_scan (thread_p, scan_id);
      break;

    case S_INDX_NODE_INFO_SCAN:
      status = scan_next_index_node_info_scan (thread_p, scan_id);
      break;

    case S_LIST_SCAN:
      if (scan_id->s.llsid.hlsid.hash_list_scan_type != HASH_METH_NOT_USE)
	{
	  status = scan_next_hash_list_scan (thread_p, scan_id);
	}
      else
	{
	  status = scan_next_list_scan (thread_p, scan_id);
	}
      break;

    case S_SHOWSTMT_SCAN:
      status = scan_next_showstmt_scan (thread_p, scan_id);
      break;

    case S_VALUES_SCAN:
      status = scan_next_value_scan (thread_p, scan_id);
      break;

    case S_SET_SCAN:
      status = scan_next_set_scan (thread_p, scan_id);
      break;

    case S_JSON_TABLE_SCAN:
      status = scan_next_json_table_scan (thread_p, scan_id);
      break;

    case S_HASH_PROBE_SCAN:
      assert (false);
      status = S_END;
      break;

    case S_METHOD_SCAN:
      status = scan_next_method_scan (thread_p, scan_id);
      break;

    case S_DBLINK_SCAN:
      status = scan_next_dblink_scan (thread_p, scan_id);
      break;

    default:
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_INVALID_XASLNODE, 0);
      return S_ERROR;
    }

  if (on_trace)
    {
      tsc_getticks (&end_tick);
      tsc_elapsed_time_usec (&tv_diff, end_tick, start_tick);
      TSC_ADD_TIMEVAL (scan_id->scan_stats.elapsed_scan, tv_diff);

      scan_id->scan_stats.num_fetches += perfmon_get_from_statistic (thread_p, PSTAT_PB_NUM_FETCHES) - old_fetches;
      scan_id->scan_stats.num_ioreads += perfmon_get_from_statistic (thread_p, PSTAT_PB_NUM_IOREADS) - old_ioreads;
      scan_add_oos_read_stats (&scan_id->scan_stats.oos_reads, &old_oos_reads, &thread_p->oos_read_stats);

      if (scan_id->partition_stats != NULL)
	{
	  perfmon_add_timeval (&scan_id->partition_stats->elapsed_scan, &old_scan_stats.elapsed_scan,
			       &scan_id->scan_stats.elapsed_scan);
	  scan_id->partition_stats->num_fetches += scan_id->scan_stats.num_fetches - old_scan_stats.num_fetches;
	  scan_id->partition_stats->num_ioreads += scan_id->scan_stats.num_ioreads - old_scan_stats.num_ioreads;
	  scan_add_oos_read_stats (&scan_id->partition_stats->oos_reads, &old_scan_stats.oos_reads,
				   &scan_id->scan_stats.oos_reads);

	  switch (scan_id->type)
	    {
	    case S_HEAP_SCAN:
	    case S_HEAP_SCAN_RECORD_INFO:
	    case S_LIST_SCAN:
#if SERVER_MODE && !WINDOWS
	    case S_PARALLEL_HEAP_SCAN:
	    case S_PARALLEL_LIST_SCAN:
#endif /* SERVER_MODE && !WINDOWS */
	      scan_id->partition_stats->read_rows += scan_id->scan_stats.read_rows - old_scan_stats.read_rows;
	      scan_id->partition_stats->qualified_rows +=
		scan_id->scan_stats.qualified_rows - old_scan_stats.qualified_rows;
	      perfmon_add_timeval (&scan_id->partition_stats->elapsed_hash_build, &old_scan_stats.elapsed_hash_build,
				   &scan_id->scan_stats.elapsed_hash_build);
	      /* the filter iterator's page batch (scan_batch_iter_next ()); the aggregate's pages are the stretch's
	       * (qexec_batch_trace_end ()) */
	      scan_id->partition_stats->batch_pages += scan_id->scan_stats.batch_pages - old_scan_stats.batch_pages;
	      scan_id->partition_stats->batch_pages_rowpath +=
		scan_id->scan_stats.batch_pages_rowpath - old_scan_stats.batch_pages_rowpath;
	      scan_id->partition_stats->batch_pages_offpage +=
		scan_id->scan_stats.batch_pages_offpage - old_scan_stats.batch_pages_offpage;
	      break;

	    case S_INDX_SCAN:
#if SERVER_MODE && !WINDOWS
	    case S_PARALLEL_INDEX_SCAN:
#endif /* SERVER_MODE && !WINDOWS */
	      scan_id->partition_stats->read_keys += scan_id->scan_stats.read_keys - old_scan_stats.read_keys;
	      scan_id->partition_stats->read_ahead_pages +=
		scan_id->scan_stats.read_ahead_pages - old_scan_stats.read_ahead_pages;
	      scan_id->partition_stats->iss_skips += scan_id->scan_stats.iss_skips - old_scan_stats.iss_skips;
	      scan_id->partition_stats->qualified_keys +=
		scan_id->scan_stats.qualified_keys - old_scan_stats.qualified_keys;
	      scan_id->partition_stats->key_qualified_rows +=
		scan_id->scan_stats.key_qualified_rows - old_scan_stats.key_qualified_rows;
	      scan_id->partition_stats->data_qualified_rows +=
		scan_id->scan_stats.data_qualified_rows - old_scan_stats.data_qualified_rows;
	      perfmon_add_timeval (&scan_id->partition_stats->elapsed_lookup, &old_scan_stats.elapsed_lookup,
				   &scan_id->scan_stats.elapsed_lookup);
	      if (scan_id->type == S_INDX_SCAN && scan_id->scan_stats.bitmap_heap != 0)
		{
		  /* a serial bitmap heap scan's heap step; a parallel scan's reaches the partition through its trace
		   * storage */
		  scan_id->partition_stats->bitmap_heap = 1;
		  perfmon_add_timeval (&scan_id->partition_stats->bitmap_heap_time, &old_scan_stats.bitmap_heap_time,
				       &scan_id->scan_stats.bitmap_heap_time);
		  scan_id->partition_stats->bitmap_heap_fetches +=
		    scan_id->scan_stats.bitmap_heap_fetches - old_scan_stats.bitmap_heap_fetches;
		  scan_id->partition_stats->bitmap_heap_ioreads +=
		    scan_id->scan_stats.bitmap_heap_ioreads - old_scan_stats.bitmap_heap_ioreads;
		  scan_id->partition_stats->bitmap_heap_pages +=
		    scan_id->scan_stats.bitmap_heap_pages - old_scan_stats.bitmap_heap_pages;
		}
	      break;

	    default:
	      break;
	    }

	  assert (scan_id->partition_stats->covered_index == scan_id->scan_stats.covered_index);
	  assert (scan_id->partition_stats->multi_range_opt == scan_id->scan_stats.multi_range_opt);
	  assert (scan_id->partition_stats->index_skip_scan == scan_id->scan_stats.index_skip_scan);
	  assert (scan_id->partition_stats->loose_index_scan == scan_id->scan_stats.loose_index_scan);
	  assert (scan_id->partition_stats->noscan == scan_id->scan_stats.noscan);
	  assert (scan_id->partition_stats->agl == NULL);
	}
    }

  return status;
}

typedef enum
{
  OBJ_GET_WITHOUT_LOCK = 0,
  OBJ_REPEAT_GET_WITH_LOCK = 1,
  OBJ_GET_WITH_LOCK_COMPLETE = 2
} OBJECT_GET_STATUS;
/*
 * scan_next_heap_scan () - The scan is moved to the next heap scan item.
 *   return: SCAN_CODE (S_SUCCESS, S_END, S_ERROR)
 *   scan_id(in/out): Scan identifier
 *
 * Note: If there are no more scan items, S_END is returned. If an error occurs, S_ERROR is returned.
 */
static SCAN_CODE
scan_next_heap_scan (THREAD_ENTRY * thread_p, SCAN_ID * scan_id)
{
  HEAP_SCAN_ID *hsidp = &scan_id->s.hsid;
  SCAN_CODE code;

  for (;;)
    {
      if (!hsidp->batch_iter || hsidp->batch_rowmode)
	{
	  /* the row path's one call (a scan without the filter iterator, or a page the filter handed back): with one
	   * call site it is inlined into scan_next_scan_local () as before the batch, not an extra call per row */
	  code = scan_next_heap_scan_rows (thread_p, scan_id);
	  if (!hsidp->batch_iter || code != S_END)
	    {
	      return code;
	    }
	  scan_batch_page_rowmode (scan_id, false, 0);
	}
      code = scan_batch_iter_next (thread_p, scan_id);
      if (code != S_DOESNT_FIT)
	{
	  return code;
	}
    }
}

/*
 * scan_heap_scan_page_list_free_one () - let one kept page bitmap go
 */
static void
scan_heap_scan_page_list_free_one (THREAD_ENTRY * thread_p, FILE_FTAB_COLLECTOR * keep)
{
  if (keep->partsect_ftab != NULL)
    {
      db_private_free_and_init (thread_p, keep->partsect_ftab);
    }

  keep->npages = 0;
  keep->nsects = 0;
}

/*
 * scan_heap_scan_page_list () - a heap scan's open: the statement's snapshot, then the heap's page bitmap in file
 *				  order, for the parallel heap scan and the serial sector-based scan alike
 *   return: error code
 *   spec(in/out): the access spec; keeps the bitmap until the execution ends (scan_heap_scan_page_list_free ())
 *   cls_oid(in), hfid(in): the class and its heap
 *   grouped(in): a grouped scan reads its heap by ranges (heap_scanrange_next ()) and takes no bitmap
 *   page_list(out): the bitmap, the spec's; NULL when the scan follows the page links
 *   num_data_pages(out): the bitmap's pages (the parallel decision's count); -1 without a bitmap
 *
 * Note: the snapshot comes first, so a page allocated after the bitmap holds only rows the snapshot does not see.
 *	 A class without snapshots (the root class, an MVCC-disabled class) keeps the page links.
 *	 A scan opened again in the same execution (a correlated subquery, once per outer row) reads the bitmap the
 *	 spec kept, as long as the snapshot is the build the bitmap followed: a snapshot a nested statement rebuilt
 *	 (READ COMMITTED) sees rows on pages allocated since, so the bitmap is collected again; a rewind of an open
 *	 scan after such a rebuild follows the page links (serial) or collects again (parallel).  Rows this transaction
 *	 inserts between two opens into a page allocated after the bitmap are not read (a stored procedure called
 *	 from a statement runs no DML: CBRD-27579).
 *	 A partition's bitmap is kept in its partition_spec_node, so a partitioned class opened again collects once
 *	 per partition and snapshot build, not at every partition switch.
 */
int
scan_heap_scan_page_list (THREAD_ENTRY * thread_p, ACCESS_SPEC_TYPE * spec, const OID * cls_oid, const HFID * hfid,
			  bool grouped, const FILE_FTAB_COLLECTOR ** page_list, int *num_data_pages)
{
  MVCC_SNAPSHOT *snapshot;
  FILE_FTAB_COLLECTOR *keep;
  unsigned int *keep_snapshot;
  int *keep_npages;
  int error_code;

  *page_list = NULL;
  *num_data_pages = -1;

  if (grouped || HFID_IS_NULL (hfid) || OID_IS_ROOTOID (cls_oid) || mvcc_is_mvcc_disabled_class (cls_oid))
    {
      return NO_ERROR;
    }

  snapshot = logtb_get_mvcc_snapshot (thread_p);
  if (snapshot == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_MVCC_CANT_GET_SNAPSHOT, 0);
      return ER_MVCC_CANT_GET_SNAPSHOT;
    }

  if (spec->curent != NULL && HFID_EQ (&spec->curent->hfid, hfid))
    {
      /* the current partition's own bitmap */
      keep = &spec->curent->page_list_keep;
      keep_snapshot = &spec->curent->page_list_keep_snapshot;
      keep_npages = &spec->curent->page_list_keep_npages;
    }
  else
    {
      keep = &spec->page_list_keep;
      keep_snapshot = &spec->page_list_keep_snapshot;
      keep_npages = &spec->page_list_keep_npages;
      if (!HFID_EQ (&spec->page_list_keep_hfid, hfid))
	{
	  scan_heap_scan_page_list_free_one (thread_p, keep);
	  spec->page_list_keep_hfid = *hfid;
	}
    }

  if (keep->partsect_ftab == NULL || *keep_snapshot != snapshot->build_serial)
    {
      scan_heap_scan_page_list_free_one (thread_p, keep);

      /* The scan takes the sectors as the file lists them, the full table's before the partial table's, and does not
       * sort them: every reader of the list walks it from its first entry, the serial scan
       * (scan_heap_next_listed_page ()) and the parallel one (its granules), and reads a sector's pages in ascending
       * order whatever sector came before.  A heap that only grew is listed in VSID order this way, so its rows come
       * as they did when the list was sorted; the others come in the order of their file tables
       * (file_collect_data_sectors ()).  Sorting the list, or only checking that it is sorted, was paid by every
       * statement that opens the scan (CBRD-28753: a LIMIT 1 over a heap of 2,983 sectors whose full table pages
       * overlap spent a third of its instructions there, one over a heap that only grew 3%). */
      error_code = file_get_all_data_sectors_full_first (thread_p, &hfid->vfid, keep);
      if (error_code != NO_ERROR)
	{
	  scan_heap_scan_page_list_free_one (thread_p, keep);
	  return error_code;
	}

      *keep_npages = keep->npages;
      *keep_snapshot = snapshot->build_serial;
    }

  *page_list = keep;
  *num_data_pages = *keep_npages;
  return NO_ERROR;
}

/*
 * scan_heap_scan_set_page_list () - hand the page bitmap of the open to the serial heap scan just opened
 *   scan_id(in/out): the heap scan, opened by scan_open_heap_scan ()
 *   spec(in): the access spec that keeps the bitmap
 *   page_list(in): the bitmap, the access spec's; NULL when the scan follows the page links
 */
void
scan_heap_scan_set_page_list (SCAN_ID * scan_id, const ACCESS_SPEC_TYPE * spec, const FILE_FTAB_COLLECTOR * page_list)
{
  HEAP_SCAN_ID *hsidp = &scan_id->s.hsid;

  assert (scan_id->type == S_HEAP_SCAN);
  assert (page_list == NULL || !scan_id->grouped);
  hsidp->page_list = page_list;
  hsidp->sector_order = (page_list != NULL);
  assert (page_list == NULL || page_list == &spec->page_list_keep
	  || (spec->curent != NULL && page_list == &spec->curent->page_list_keep));
  hsidp->page_list_build = ((page_list == &spec->page_list_keep || spec->curent == NULL)
			    ? spec->page_list_keep_snapshot : spec->curent->page_list_keep_snapshot);
}

/*
 * scan_heap_scan_page_list_free () - let the page bitmaps the spec and its partitions kept go, at the end of the
 *				      execution or before the partitions are freed
 *
 * Note: on the thread that executed the clone, whose private heap holds the bitmap, as scan_batch_keep_free ().
 */
void
scan_heap_scan_page_list_free (THREAD_ENTRY * thread_p, ACCESS_SPEC_TYPE * spec)
{
  PARTITION_SPEC_TYPE *part;

  scan_heap_scan_page_list_free_one (thread_p, &spec->page_list_keep);
  for (part = spec->parts; part != NULL; part = part->next)
    {
      scan_heap_scan_page_list_free_one (thread_p, &part->page_list_keep);
    }
}

static int
scan_heap_oos_next_peek_count (HEAP_SCAN_ID * hsidp, int *next_window_out)
{
  const int SCAN_OOS_RA_INITIAL_PAGES = 4;
  SCAN_OOS_READ_AHEAD *ra = &hsidp->oos_ra;

  if (ra->window_pages == 0 || ra->ahead_sect < hsidp->page_list_sect
      || (ra->ahead_sect == hsidp->page_list_sect && ra->ahead_pgoffset < hsidp->page_list_pgoffset))
    {
      ra->ahead_sect = hsidp->page_list_sect;
      ra->ahead_pgoffset = hsidp->page_list_pgoffset;
      ra->pages_hinted = ra->pages_consumed;
    }

  *next_window_out = (ra->window_pages == 0)
    ? MIN (SCAN_OOS_RA_INITIAL_PAGES, ra->max_pages) : MIN (ra->window_pages * 2, ra->max_pages);
  return (ra->pages_consumed + *next_window_out) - ra->pages_hinted;
}

static int
scan_heap_oos_collect_fast_locs (const HEAP_CACHE_ATTRINFO * target_cache, bool eager_only, int *fast_locs,
				 int max_locs, bool * overflow_out)
{
  int n_fast_locs = 0;

  *overflow_out = false;
  if (target_cache->last_classrepr == NULL || target_cache->last_classrepr->id == NULL_REPRID)
    {
      return 0;
    }

  for (int i = 0; i < target_cache->num_values; i++)
    {
      const HEAP_ATTRVALUE & val = target_cache->values[i];
      if (!heap_oos_is_read_ahead_attr (val, eager_only))
	{
	  continue;
	}
      if (n_fast_locs >= max_locs)
	{
	  *overflow_out = true;
	  break;
	}
      fast_locs[n_fast_locs++] = val.last_attrepr->location;
    }
  return n_fast_locs;
}

static SCAN_CODE
scan_heap_oos_peek_pages (THREAD_ENTRY * thread_p, HEAP_SCAN_ID * hsidp, const HEAP_CACHE_ATTRINFO * target_cache,
			  REPR_ID last_reprid, const int *fast_locs, int n_fast_locs, bool overflow_fast_locs,
			  int pages_to_peek, VPID * vpids, int max_vpids, int *n_vpids_out)
{
  SCAN_OOS_READ_AHEAD *ra = &hsidp->oos_ra;
  const FILE_FTAB_COLLECTOR *page_list = hsidp->page_list;
  int peeked = 0;
  PGBUF_WATCHER ahead_watcher;

  PGBUF_INIT_WATCHER (&ahead_watcher, PGBUF_ORDERED_HEAP_NORMAL, &hsidp->hfid);

  while (peeked < pages_to_peek && ra->ahead_sect < page_list->nsects && *n_vpids_out < max_vpids)
    {
      VPID ahead_vpid = VPID_INITIALIZER;
      SCAN_CODE code = heap_page_list_try_fix_next (thread_p, &hsidp->hfid, &page_list->partsect_ftab[ra->ahead_sect],
						    &ra->ahead_pgoffset, &ahead_watcher, &ahead_vpid);
      if (code == S_END)
	{
	  ra->ahead_sect++;
	  ra->ahead_pgoffset = 0;
	  continue;
	}
      if (code == S_ERROR)
	{
	  if (ahead_watcher.pgptr != NULL)
	    {
	      pgbuf_ordered_unfix (thread_p, &ahead_watcher);
	    }
	  if (er_errid () == ER_INTERRUPTED)
	    {
	      return S_ERROR;
	    }
	  er_clear ();
	  ra->ahead_eof = true;
	  break;
	}

      peeked++;
      ra->pages_hinted++;
      if (code == S_DOESNT_EXIST)
	{
	  /* latched by others: left without a hint, the scan may end before it gets there */
	  continue;
	}
      heap_oos_collect_page_vpids (ahead_watcher.pgptr, target_cache, ra->eager_only, last_reprid, fast_locs,
				   n_fast_locs, overflow_fast_locs, vpids, max_vpids, n_vpids_out);
    }

  if (ahead_watcher.pgptr != NULL)
    {
      pgbuf_ordered_unfix (thread_p, &ahead_watcher);
    }
  return S_SUCCESS;
}

static bool
scan_heap_oos_should_read_ahead (const HEAP_SCAN_ID * hsidp)
{
  const SCAN_OOS_READ_AHEAD *ra = &hsidp->oos_ra;

  if (!ra->enabled || ra->ahead_eof || hsidp->page_list == NULL)
    {
      return false;
    }
  if (ra->pages_consumed == 0 && ra->skip_first_page)
    {
      return false;
    }
  if (ra->window_pages > 0 && (ra->pages_hinted - ra->pages_consumed) > (ra->window_pages / 2))
    {
      return false;
    }
  return true;
}

/*
 * scan_heap_oos_target_cache () - the attribute cache whose OOS values the read-ahead is for
 */
static HEAP_CACHE_ATTRINFO *
scan_heap_oos_target_cache (HEAP_SCAN_ID * hsidp)
{
  return hsidp->oos_ra.target_pred ? hsidp->pred_attrs.attr_cache : hsidp->rest_attrs.attr_cache;
}

/*
 * scan_heap_oos_try_enable () - enable an armed read-ahead once the scan resolved an OOS value of a target column
 *
 * Note: called between two pages.  A heap without OOS values, or a scan whose target columns hold none, never gets past
 *	 this check: it looks ahead at no page.
 */
static void
scan_heap_oos_try_enable (HEAP_SCAN_ID * hsidp)
{
  SCAN_OOS_READ_AHEAD *ra = &hsidp->oos_ra;
  const HEAP_CACHE_ATTRINFO *target_cache = scan_heap_oos_target_cache (hsidp);

  if (!ra->armed || ra->rest_pages > 0 || target_cache == NULL)
    {
      return;
    }
  for (int i = 0; i < target_cache->num_values; i++)
    {
      if (target_cache->values[i].oos_value_read
	  && heap_oos_is_read_ahead_attr (target_cache->values[i], ra->eager_only))
	{
	  ra->armed = false;
	  ra->enabled = true;
	  ra->window_pages = 0;
	  ra->idle_windows = 0;
	  return;
	}
    }
}

/*
 * scan_heap_oos_end_window () - keep the read-ahead going, or let it rest after windows that gave the OS nothing to read
 *   hsidp(in/out): the heap scan
 *   n_hinted(in): pages the window handed to the OS
 *
 * Note: such a window found no OOS value, only pages the buffer holds, or one contiguous run of pages, and cost a second
 *	 visit of its heap pages.  The rest doubles each time up to SCAN_OOS_RA_MAX_REST_PAGES; after it the read-ahead
 *	 waits for an OOS value again.
 */
static void
scan_heap_oos_end_window (HEAP_SCAN_ID * hsidp, int n_hinted)
{
  const int SCAN_OOS_RA_IDLE_WINDOWS = 2;
  const int SCAN_OOS_RA_MIN_REST_PAGES = 16;
  const int SCAN_OOS_RA_MAX_REST_PAGES = 1024;
  SCAN_OOS_READ_AHEAD *ra = &hsidp->oos_ra;
  HEAP_CACHE_ATTRINFO *target_cache = scan_heap_oos_target_cache (hsidp);

  if (n_hinted > 0)
    {
      ra->idle_windows = 0;
      ra->rest_length = 0;
      return;
    }
  if (++ra->idle_windows < SCAN_OOS_RA_IDLE_WINDOWS)
    {
      return;
    }

  ra->enabled = false;
  ra->armed = true;
  ra->rest_length = (ra->rest_length == 0)
    ? SCAN_OOS_RA_MIN_REST_PAGES : MIN (ra->rest_length * 2, SCAN_OOS_RA_MAX_REST_PAGES);
  ra->rest_pages = ra->rest_length;
  for (int i = 0; i < target_cache->num_values; i++)
    {
      target_cache->values[i].oos_value_read = false;
    }
}

/*
 * scan_heap_oos_read_ahead () - peek ahead in the sector-order page bitmap and hint OOS head VPIDs
 */
static SCAN_CODE
scan_heap_oos_read_ahead (THREAD_ENTRY * thread_p, HEAP_SCAN_ID * hsidp)
{
  const int SCAN_OOS_RA_MAX_FAST_LOCS = 64;
  const int SCAN_OOS_RA_MAX_VPIDS = 256;
  SCAN_OOS_READ_AHEAD *ra = &hsidp->oos_ra;

  scan_heap_oos_try_enable (hsidp);
  if (!scan_heap_oos_should_read_ahead (hsidp))
    {
      return S_SUCCESS;
    }

  if (hsidp->scan_cache.page_watcher.pgptr != NULL)
    {
      pgbuf_ordered_unfix (thread_p, &hsidp->scan_cache.page_watcher);
    }
  if (pgbuf_has_perm_pages_fixed (thread_p))
    {
      return S_SUCCESS;
    }

  int next_window = 0;
  int pages_to_peek = scan_heap_oos_next_peek_count (hsidp, &next_window);
  if (pages_to_peek <= 0)
    {
      ra->window_pages = next_window;
      return S_SUCCESS;
    }

  HEAP_CACHE_ATTRINFO *target_cache = scan_heap_oos_target_cache (hsidp);
  if (target_cache == NULL || target_cache->num_values <= 0)
    {
      ra->enabled = false;
      return S_SUCCESS;
    }

  int fast_locs[SCAN_OOS_RA_MAX_FAST_LOCS];
  bool overflow_fast_locs = false;
  int n_fast_locs = scan_heap_oos_collect_fast_locs (target_cache, ra->eager_only, fast_locs,
						     SCAN_OOS_RA_MAX_FAST_LOCS, &overflow_fast_locs);
  REPR_ID last_reprid = (target_cache->last_classrepr != NULL) ? target_cache->last_classrepr->id : NULL_REPRID;

  VPID vpids[SCAN_OOS_RA_MAX_VPIDS];
  int n_vpids = 0;
  if (scan_heap_oos_peek_pages (thread_p, hsidp, target_cache, last_reprid, fast_locs, n_fast_locs, overflow_fast_locs,
				pages_to_peek, vpids, SCAN_OOS_RA_MAX_VPIDS, &n_vpids) != S_SUCCESS)
    {
      return S_ERROR;
    }

  if (ra->ahead_sect >= hsidp->page_list->nsects)
    {
      ra->ahead_eof = true;
    }
  ra->window_pages = next_window;

  scan_heap_oos_end_window (hsidp, heap_oos_read_ahead_vpids (thread_p, vpids, n_vpids));

  return S_SUCCESS;
}

/*
 * scan_heap_oos_count_page () - count a listed page the scan fixed, for the read-ahead's window and rest
 */
static void
scan_heap_oos_count_page (HEAP_SCAN_ID * hsidp)
{
  SCAN_OOS_READ_AHEAD *ra = &hsidp->oos_ra;

  ra->pages_consumed++;
  if (ra->rest_pages > 0)
    {
      ra->rest_pages--;
    }
}

/*
 * scan_heap_next_listed_page () - the sector-based heap scan's next page: fix it, letting the held page go
 *   return: S_SUCCESS (the page is held in the scan cache's watcher), S_END past the bitmap (no page held), S_ERROR
 *   hsidp(in/out): the heap scan; its page bitmap and the walk's position
 *   vpid_out(out): the page fixed
 */
static SCAN_CODE
scan_heap_next_listed_page (THREAD_ENTRY * thread_p, HEAP_SCAN_ID * hsidp, VPID * vpid_out)
{
  PGBUF_WATCHER *watcher = &hsidp->scan_cache.page_watcher;
  const FILE_FTAB_COLLECTOR *page_list = hsidp->page_list;

  if (scan_heap_oos_read_ahead (thread_p, hsidp) != S_SUCCESS)
    {
      if (watcher->pgptr != NULL)
	{
	  pgbuf_ordered_unfix (thread_p, watcher);
	}
      return S_ERROR;
    }

  while (hsidp->page_list_sect < page_list->nsects)
    {
      SCAN_CODE code = heap_page_list_fix_next (thread_p, &hsidp->hfid,
						&page_list->partsect_ftab[hsidp->page_list_sect],
						&hsidp->page_list_pgoffset, watcher, vpid_out);
      if (code != S_END)
	{
	  if (code == S_SUCCESS)
	    {
	      scan_heap_oos_count_page (hsidp);
	    }
	  return code;
	}
      hsidp->page_list_sect++;
      hsidp->page_list_pgoffset = 0;
    }

  if (watcher->pgptr != NULL)
    {
      pgbuf_ordered_unfix (thread_p, watcher);
    }
  return S_END;
}

/*
 * scan_heap_next_listed_row () - the sector-based heap scan's next visible row: the rows of the page it is on, then
 *				   of the next listed page
 *   return: S_SUCCESS, S_END past the bitmap, S_ERROR
 *   hsidp(in/out): the heap scan; curr_oid is the last row returned (NULL at a page's start)
 */
static SCAN_CODE
scan_heap_next_listed_row (THREAD_ENTRY * thread_p, HEAP_SCAN_ID * hsidp, RECDES * recdes, int is_peeking)
{
  SCAN_CODE code;
  VPID vpid;

  for (;;)
    {
      if (VPID_ISNULL (&hsidp->page_list_vpid))
	{
	  code = scan_heap_next_listed_page (thread_p, hsidp, &vpid);
	  if (code != S_SUCCESS)
	    {
	      return code;
	    }
	  hsidp->page_list_vpid = vpid;
	  OID_SET_NULL (&hsidp->curr_oid);
	}

      code = heap_next_1page (thread_p, &hsidp->hfid, &hsidp->page_list_vpid, &hsidp->cls_oid, &hsidp->curr_oid,
			      recdes, &hsidp->scan_cache, is_peeking);
      if (code != S_END)
	{
	  return code;
	}
      VPID_SET_NULL (&hsidp->page_list_vpid);
    }
}

/*
 * scan_reread_locked_pred_values () - the predicate columns of a row the scan has just locked, read again from the
 *					record the lock returned, as eval_data_filter () left them for a row it passed
 *   return: NO_ERROR, or the error the read raises
 *   scan_id(in): the scan
 *   scan_pred(in): its data filter
 *   pred_attrs(in): the attribute cache of the filter's columns
 *   cls_oid(in), oid(in): the class and the row
 *   recdes(in): the record locator_lock_and_get_object_with_evaluation () returned
 *
 * Note: the filter read the columns from the record before the lock. To wait for the lock the call lets the page go
 *	 and reads the record again, and another transaction may have rewritten it meanwhile -- a rolled back DELETE
 *	 clears the delete MVCCID of the header, which moves the bytes after it -- so a value still pointing into the
 *	 record seen before points at other bytes (CBRD-28824). A version the snapshot did not see was evaluated again
 *	 from the new record (locator_mvcc_reev_cond_and_assignment ()), a version it saw was not: read them here
 */
static int
scan_reread_locked_pred_values (THREAD_ENTRY * thread_p, SCAN_ID * scan_id, SCAN_PRED * scan_pred,
				SCAN_ATTRS * pred_attrs, OID * cls_oid, OID * oid, RECDES * recdes)
{
  if (scan_pred->regu_list == NULL || scan_id->val_list == NULL || pred_attrs->attr_cache == NULL)
    {
      return NO_ERROR;
    }
  if (heap_attrinfo_read_dbvalues_lazy (thread_p, oid, recdes, pred_attrs->attr_cache) != NO_ERROR)
    {
      return ER_FAILED;
    }
  return fetch_val_list (thread_p, scan_pred->regu_list, scan_id->vd, cls_oid, oid, NULL, PEEK);
}

/*
 * scan_next_heap_scan_rows () - the heap scan's next row, the row path: record by record, each through the filter
 */
static SCAN_CODE
scan_next_heap_scan_rows (THREAD_ENTRY * thread_p, SCAN_ID * scan_id)
{
  HEAP_SCAN_ID *hsidp;
  FILTER_INFO data_filter;
  RECDES recdes = RECDES_INITIALIZER;
  SCAN_CODE sp_scan;
  DB_LOGICAL ev_res;
  OID current_oid, *p_current_oid = NULL;
  MVCC_SCAN_REEV_DATA mvcc_sel_reev_data;
  MVCC_REEV_DATA mvcc_reev_data;
  UPDDEL_MVCC_COND_REEVAL upd_reev;
  OID retry_oid;
  LOG_LSA ref_lsa;
  PAGE_PTR ref_pgptr;
  bool is_peeking;
  OBJECT_GET_STATUS object_get_status;
  regu_variable_list_node *p;

  hsidp = &scan_id->s.hsid;
  p_current_oid = &hsidp->curr_oid;

  if (scan_id->mvcc_select_lock_needed)
    {
      COPY_OID (&current_oid, &hsidp->curr_oid);
      p_current_oid = &current_oid;
    }
  else
    {
      p_current_oid = &hsidp->curr_oid;
    }

  /* set data filter information */
  data_filter =
  {
  &hsidp->scan_pred,
      &hsidp->pred_attrs, NULL, NULL, scan_id->val_list, scan_id->vd, &hsidp->cls_oid, NULL, NULL, NULL, 0, -1};

  is_peeking = scan_id->fixed;
  if (scan_id->grouped)
    {
      is_peeking = PEEK;
    }

  while (1)
    {
      COPY_OID (&retry_oid, &hsidp->curr_oid);
      object_get_status = OBJ_GET_WITHOUT_LOCK;

    restart_scan_oid:

      /* get next object */
      if (scan_id->grouped)
	{
	  /* grouped, fixed scan */
	  sp_scan = heap_scanrange_next (thread_p, &hsidp->curr_oid, &recdes, &hsidp->scan_range, is_peeking);
	}
      else
	{
	  recdes.data = NULL;
	  if (scan_id->direction == S_FORWARD)
	    {
	      /* move forward */
	      if (scan_id->type == S_HEAP_SCAN)
		{
		  if (hsidp->batch_rowmode)
		    {
		      /* a page the batch handed back (scan_batch_page_rowmode ()): its rows one by one,
		       * the page held for the whole of it as the batch held it */
		      int cache_last_fix_page_save = hsidp->scan_cache.cache_last_fix_page;
		      bool release_after_row = false;

		      /* held across its rows as the batch held it -- not when rows go out to joins under it (the
		       * filter iterator lets the page go after each row, its record copied) nor for a scan that reads
		       * through its local copy and must not keep the page after a row (heap_next_1page ()).  At the
		       * page's end the page stays held, so that scan_batch_next_page () finds its successor from it,
		       * as heap_next () does, instead of fixing again a page none of whose rows this snapshot saw (one
		       * vacuum may be removing) */
		      if (hsidp->scan_cache.read_mode != HEAP_SCAN_READ_LOCAL_CACHE)
			{
			  release_after_row = (hsidp->batch_iter && !cache_last_fix_page_save);
			  hsidp->scan_cache.cache_last_fix_page = true;
			}
		      sp_scan =
			heap_next_1page (thread_p, &hsidp->hfid, &hsidp->batch_vpid, &hsidp->cls_oid, &hsidp->curr_oid,
					 &recdes, &hsidp->scan_cache, is_peeking);
		      hsidp->scan_cache.cache_last_fix_page = cache_last_fix_page_save;
		      if (release_after_row && sp_scan == S_SUCCESS && hsidp->scan_cache.page_watcher.pgptr != NULL)
			{
			  pgbuf_ordered_unfix (thread_p, &hsidp->scan_cache.page_watcher);
			}
		    }
		  else if (hsidp->sector_order)
		    {
		      sp_scan = scan_heap_next_listed_row (thread_p, hsidp, &recdes, is_peeking);
		      if (retry_oid.pageid != hsidp->curr_oid.pageid || retry_oid.volid != hsidp->curr_oid.volid)
			{
			  /* the row is the first this call found on a new page: a retry reads that page from its start */
			  OID_SET_NULL (&retry_oid);
			}
		    }
		  else
		    {
		      sp_scan =
			heap_next (thread_p, &hsidp->hfid, &hsidp->cls_oid, &hsidp->curr_oid, &recdes,
				   &hsidp->scan_cache, is_peeking, HEAP_RECDES_DONT_CONSUME_RAW_BYTES);
		    }
		}
	      else
		{
		  assert (scan_id->type == S_HEAP_SCAN_RECORD_INFO);
		  sp_scan =
		    heap_next_record_info (thread_p, &hsidp->hfid, &hsidp->cls_oid, &hsidp->curr_oid, &recdes,
					   &hsidp->scan_cache, is_peeking, hsidp->cache_recordinfo);
		}
	    }
	  else
	    {
	      /* move backward */
	      if (scan_id->type == S_HEAP_SCAN)
		{
		  /* a query heap scan never runs backward; the page bitmap has no backward walk */
		  assert (!hsidp->sector_order);
		  sp_scan =
		    heap_prev (thread_p, &hsidp->hfid, &hsidp->cls_oid, &hsidp->curr_oid, &recdes,
			       &hsidp->scan_cache, is_peeking, HEAP_RECDES_DONT_CONSUME_RAW_BYTES);
		}
	      else
		{
		  assert (scan_id->type == S_HEAP_SCAN_RECORD_INFO);
		  sp_scan =
		    heap_prev_record_info (thread_p, &hsidp->hfid, &hsidp->cls_oid, &hsidp->curr_oid, &recdes,
					   &hsidp->scan_cache, is_peeking, hsidp->cache_recordinfo);
		}
	    }
	}

      if (sp_scan != S_SUCCESS)
	{
	  /* scan error or end of scan */
	  return (sp_scan == S_END) ? S_END : S_ERROR;
	}

      ref_pgptr = hsidp->scan_cache.page_watcher.pgptr;
      if (ref_pgptr != NULL)
	{
	  LSA_COPY (&ref_lsa, pgbuf_get_lsa (ref_pgptr));
	}

      /* evaluate the predicates to see if the object qualifies */
      scan_id->scan_stats.read_rows++;

      ev_res = eval_data_filter (thread_p, p_current_oid, &recdes, &hsidp->scan_cache, &data_filter);
      if (ev_res == V_ERROR)
	{
	  return S_ERROR;
	}

      if (is_peeking == PEEK && hsidp->scan_cache.page_watcher.pgptr != NULL
	  && PGBUF_IS_PAGE_MOVED (hsidp->scan_cache.page_watcher.pgptr, ref_pgptr, &ref_lsa))
	{
	  is_peeking = COPY;
	  COPY_OID (&hsidp->curr_oid, &retry_oid);
	  goto restart_scan_oid;
	}

      if (scan_id->qualification == QPROC_QUALIFIED)
	{
	  if (ev_res != V_TRUE)	/* V_FALSE || V_UNKNOWN */
	    {
	      continue;		/* not qualified, continue to the next tuple */
	    }
	}
      else if (scan_id->qualification == QPROC_NOT_QUALIFIED)
	{
	  if (ev_res != V_FALSE)	/* V_TRUE || V_UNKNOWN */
	    {
	      continue;		/* qualified, continue to the next tuple */
	    }
	}
      else if (scan_id->qualification == QPROC_QUALIFIED_OR_NOT)
	{
	  if (ev_res == V_TRUE)
	    {
	      scan_id->qualification = QPROC_QUALIFIED;
	    }
	  else if (ev_res == V_FALSE)
	    {
	      scan_id->qualification = QPROC_NOT_QUALIFIED;
	    }
	  else			/* V_UNKNOWN */
	    {
	      /* nop */
	      ;
	    }
	}
      else
	{			/* invalid value; the same as QPROC_QUALIFIED */
	  if (ev_res != V_TRUE)	/* V_FALSE || V_UNKNOWN */
	    {
	      continue;		/* not qualified, continue to the next tuple */
	    }
	}

      /* Data filter passed. If object should be locked and is not locked yet, lock it. */

      if (scan_id->mvcc_select_lock_needed)
	{
	  /* data filter already initialized, don't have key or range init scan reevaluation structure */
	  upd_reev.init (*scan_id);
	  mvcc_sel_reev_data.set_filters (upd_reev);
	  mvcc_sel_reev_data.qualification = &scan_id->qualification;
	  mvcc_reev_data.set_scan_reevaluation (mvcc_sel_reev_data);
	  COPY_OID (&current_oid, &hsidp->curr_oid);
	  if (scan_id->fixed)
	    {
	      /* Reset recdes.data */
	      recdes.data = NULL;
	    }

	  /* get with lock and reevaluate if the visible version wasn't the latest version */
	  sp_scan =
	    locator_lock_and_get_object_with_evaluation (thread_p, &current_oid, NULL, &recdes, &hsidp->scan_cache,
							 is_peeking, NULL_CHN, &mvcc_reev_data, LOG_WARNING_IF_DELETED,
							 scan_id->lock_ends_with_statement, true,
							 HEAP_RECDES_DONT_CONSUME_RAW_BYTES);
	  if (sp_scan == S_SUCCESS && mvcc_reev_data.filter_result == V_FALSE)
	    {
	      continue;
	    }
	  else if (er_errid () == ER_HEAP_UNKNOWN_OBJECT || sp_scan == S_DOESNT_EXIST)
	    {
	      er_clear ();
	      continue;
	    }
	  else if (sp_scan != S_SUCCESS)
	    {
	      return S_ERROR;
	    }
	  if (scan_reread_locked_pred_values (thread_p, scan_id, &hsidp->scan_pred, &hsidp->pred_attrs, &hsidp->cls_oid,
					      p_current_oid, &recdes) != NO_ERROR)
	    {
	      return S_ERROR;
	    }
	}

      assert (OID_EQ (&hsidp->cls_oid, &hsidp->scan_cache.node.class_oid));
      if (hsidp->scan_cache.mvcc_disabled_class)
	{
	  LOCK lock = NULL_LOCK;
	  int tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
	  TRAN_ISOLATION tran_isolation = logtb_find_isolation (tran_index);

	  if (scan_id->scan_op_type == S_DELETE || scan_id->scan_op_type == S_UPDATE)
	    {
	      lock = X_LOCK;
	    }
	  else if (oid_is_serial (&hsidp->cls_oid))
	    {
	      /* S_SELECT is currently handled only for serial, but may be extended to the other non-MVCC classes
	       * if needed */
	      lock = S_LOCK;
	    }

	  if (lock != NULL_LOCK && hsidp->scan_cache.page_watcher.pgptr != NULL)
	    {
	      if (tran_isolation == TRAN_READ_COMMITTED && lock == S_LOCK)
		{
		  if (lock_hold_object_instant (thread_p, &hsidp->curr_oid, &hsidp->cls_oid, lock) == LK_GRANTED)
		    {
		      lock = NULL_LOCK;
		      /* object_need_rescan needs to be kept false (page is still fixed, no other transaction could
		       * have change it) */
		    }
		}
	      else
		{
		  if (lock_object (thread_p, &hsidp->curr_oid, &hsidp->cls_oid, lock, LK_COND_LOCK) == LK_GRANTED)
		    {
		      /* successfully locked */
		      lock = NULL_LOCK;
		      /* object_need_rescan needs to be kept false (page is still fixed, no other transaction could
		       * have change it) */
		    }
		}
	    }

	  if (lock != NULL_LOCK)
	    {
	      VPID curr_vpid;

	      VPID_SET_NULL (&curr_vpid);

	      if (hsidp->scan_cache.page_watcher.pgptr != NULL)
		{
		  pgbuf_get_vpid (hsidp->scan_cache.page_watcher.pgptr, &curr_vpid);
		  pgbuf_ordered_unfix (thread_p, &hsidp->scan_cache.page_watcher);
		}
#if defined (SERVER_MODE)
	      else
		{
		  if (object_get_status == OBJ_GET_WITHOUT_LOCK)
		    {
		      /* page not fixed, recdes was read without lock, object may have changed */
		      object_get_status = OBJ_REPEAT_GET_WITH_LOCK;
		    }
		  else if (object_get_status == OBJ_REPEAT_GET_WITH_LOCK)
		    {
		      /* already read with lock, set flag to continue scanning next object */
		      object_get_status = OBJ_GET_WITH_LOCK_COMPLETE;
		    }
		}
#endif

	      if (lock_object (thread_p, &hsidp->curr_oid, &hsidp->cls_oid, lock, LK_UNCOND_LOCK) != LK_GRANTED)
		{
		  return S_ERROR;
		}

	      if (!heap_does_exist (thread_p, NULL, &hsidp->curr_oid))
		{
		  /* not qualified, continue to the next tuple */
		  lock_unlock_object_donot_move_to_non2pl (thread_p, &hsidp->curr_oid, &hsidp->cls_oid, lock);
		  continue;
		}

	      if (tran_isolation == TRAN_READ_COMMITTED && lock == S_LOCK)
		{
		  /* release acquired lock in RC */
		  lock_unlock_object_donot_move_to_non2pl (thread_p, &hsidp->curr_oid, &hsidp->cls_oid, lock);
		}

	      assert (hsidp->scan_cache.page_watcher.pgptr == NULL);

	      if (!VPID_ISNULL (&curr_vpid)
		  && pgbuf_ordered_fix (thread_p, &curr_vpid, OLD_PAGE, PGBUF_LATCH_READ,
					&hsidp->scan_cache.page_watcher) != NO_ERROR)
		{
		  return S_ERROR;
		}

	      if (object_get_status == OBJ_REPEAT_GET_WITH_LOCK
		  || (hsidp->scan_cache.page_watcher.pgptr != NULL
		      && PGBUF_IS_PAGE_MOVED (hsidp->scan_cache.page_watcher.pgptr, ref_pgptr, &ref_lsa)))
		{
		  is_peeking = COPY;
		  COPY_OID (&hsidp->curr_oid, &retry_oid);
		  goto restart_scan_oid;
		}
	    }
	}


      scan_id->scan_stats.qualified_rows++;

      if (hsidp->rest_regu_list)
	{
	  /* read the rest of the values from the heap into the attribute cache */
	  if (heap_attrinfo_read_dbvalues (thread_p, p_current_oid, &recdes, hsidp->rest_attrs.attr_cache) != NO_ERROR)
	    {
	      return S_ERROR;
	    }

	  if (is_peeking == PEEK && hsidp->scan_cache.page_watcher.pgptr != NULL
	      && PGBUF_IS_PAGE_MOVED (hsidp->scan_cache.page_watcher.pgptr, ref_pgptr, &ref_lsa))
	    {
	      is_peeking = COPY;
	      COPY_OID (&hsidp->curr_oid, &retry_oid);
	      goto restart_scan_oid;
	    }

	  /* fetch the rest of the values from the object instance */
	  if (scan_id->val_list)
	    {
	      if (fetch_val_list (thread_p, hsidp->rest_regu_list, scan_id->vd, &hsidp->cls_oid, p_current_oid, NULL,
				  PEEK) != NO_ERROR)
		{
		  return S_ERROR;
		}

	      if (is_peeking != 0 && hsidp->scan_cache.page_watcher.pgptr != NULL
		  && PGBUF_IS_PAGE_MOVED (hsidp->scan_cache.page_watcher.pgptr, ref_pgptr, &ref_lsa))
		{
		  is_peeking = COPY;
		  COPY_OID (&hsidp->curr_oid, &retry_oid);
		  goto restart_scan_oid;
		}
	    }
	}

      if (hsidp->recordinfo_regu_list != NULL)
	{
	  /* fetch the record info values */
	  if (scan_id->val_list)
	    {
	      if (fetch_val_list (thread_p, hsidp->recordinfo_regu_list, scan_id->vd, &hsidp->cls_oid, p_current_oid,
				  NULL, PEEK) != NO_ERROR)
		{
		  return S_ERROR;
		}

	      if (is_peeking == PEEK && hsidp->scan_cache.page_watcher.pgptr != NULL
		  && PGBUF_IS_PAGE_MOVED (hsidp->scan_cache.page_watcher.pgptr, ref_pgptr, &ref_lsa))
		{
		  is_peeking = COPY;
		  COPY_OID (&hsidp->curr_oid, &retry_oid);
		  goto restart_scan_oid;
		}
	    }
	}

      return S_SUCCESS;
    }
}

/*
 * scan_next_heap_page_scan () - The scan is moved to the next page.
 *
 * return	 : Error code.
 * thread_p (in) : Thread entry.
 * scan_id (in)	 : Scan data.
 */
static SCAN_CODE
scan_next_heap_page_scan (THREAD_ENTRY * thread_p, SCAN_ID * scan_id)
{
  HEAP_PAGE_SCAN_ID *hpsidp = NULL;
  FILTER_INFO data_filter;
  SCAN_CODE sp_scan;
  DB_LOGICAL ev_res;

  hpsidp = &scan_id->s.hpsid;

  data_filter =
  {
  &hpsidp->scan_pred, NULL, NULL, NULL, scan_id->val_list, scan_id->vd, &hpsidp->cls_oid, NULL, NULL, NULL, 0, -1};

  while (true)
    {
      if (scan_id->direction == S_FORWARD)
	{
	  /* move forward */
	  sp_scan = heap_page_next (thread_p, &hpsidp->cls_oid, &hpsidp->hfid, &hpsidp->curr_vpid,
				    hpsidp->cache_page_info);
	}
      else
	{
	  /* move backward */
	  sp_scan = heap_page_prev (thread_p, &hpsidp->cls_oid, &hpsidp->hfid, &hpsidp->curr_vpid,
				    hpsidp->cache_page_info);
	}

      if (sp_scan != S_SUCCESS)
	{
	  return (sp_scan == S_END) ? S_END : S_ERROR;
	}

      /* evaluate filter to see if the page qualifies */
      ev_res = eval_data_filter (thread_p, &hpsidp->cls_oid, NULL, NULL, &data_filter);

      if (ev_res == V_ERROR)
	{
	  return S_ERROR;
	}
      else if (ev_res != V_TRUE)
	{
	  /* V_FALSE || V_UNKNOWN */
	  continue;
	}

      if (hpsidp->page_info_regu_list != NULL)
	{
	  /* fetch the page info values */
	  if (scan_id->val_list)
	    {
	      if (fetch_val_list (thread_p, hpsidp->page_info_regu_list, scan_id->vd, &hpsidp->cls_oid, NULL, NULL,
				  PEEK) != NO_ERROR)
		{
		  return S_ERROR;
		}
	    }
	}

      return S_SUCCESS;
    }
}

/*
 * scan_next_class_attr_scan () - The scan is moved to the next class attribute scan item.
 *   return: SCAN_CODE (S_SUCCESS, S_END, S_ERROR)
 *   scan_id(in/out): Scan identifier
 *
 * Note: If there are no more scan items, S_END is returned. If an error occurs, S_ERROR is returned.
 */
static SCAN_CODE
scan_next_class_attr_scan (THREAD_ENTRY * thread_p, SCAN_ID * scan_id)
{
  HEAP_SCAN_ID *hsidp;
  FILTER_INFO data_filter;
  DB_LOGICAL ev_res;

  hsidp = &scan_id->s.hsid;

  data_filter =
  {
  &hsidp->scan_pred,
      &hsidp->pred_attrs, NULL, NULL, scan_id->val_list, scan_id->vd, &hsidp->cls_oid, NULL, NULL, NULL, 0, -1};

  if (scan_id->position == S_BEFORE)
    {
      /* Class attribute scans are always single row scan. */
      scan_id->position = S_AFTER;

      /* evaluate the predicates to see if the object qualifies */
      ev_res = eval_data_filter (thread_p, NULL, NULL, NULL, &data_filter);
      if (ev_res == V_ERROR)
	{
	  return S_ERROR;
	}

      if (scan_id->qualification == QPROC_QUALIFIED)
	{
	  if (ev_res != V_TRUE)
	    {			/* V_FALSE || V_UNKNOWN */
	      return S_END;	/* not qualified */
	    }
	}
      else if (scan_id->qualification == QPROC_NOT_QUALIFIED)
	{
	  if (ev_res != V_FALSE)
	    {			/* V_TRUE || V_UNKNOWN */
	      return S_END;	/* qualified */
	    }
	}
      else if (scan_id->qualification == QPROC_QUALIFIED_OR_NOT)
	{
	  if (ev_res == V_TRUE)
	    {
	      scan_id->qualification = QPROC_QUALIFIED;
	    }
	  else if (ev_res == V_FALSE)
	    {
	      scan_id->qualification = QPROC_NOT_QUALIFIED;
	    }
	  else			/* V_UNKNOWN */
	    {
	      /* nop */
	      ;
	    }
	}
      else
	{			/* invalid value; the same as QPROC_QUALIFIED */
	  if (ev_res != V_TRUE)
	    {			/* V_FALSE || V_UNKNOWN */
	      return S_END;	/* not qualified */
	    }
	}

      if (hsidp->rest_regu_list)
	{
	  /* read the rest of the values from the heap into the attribute cache */
	  if (heap_attrinfo_read_dbvalues (thread_p, NULL, NULL, hsidp->rest_attrs.attr_cache) != NO_ERROR)
	    {
	      return S_ERROR;
	    }

	  /* fetch the rest of the values from the object instance */
	  if (scan_id->val_list)
	    {
	      if (fetch_val_list (thread_p, hsidp->rest_regu_list, scan_id->vd, &hsidp->cls_oid, NULL, NULL, PEEK) !=
		  NO_ERROR)
		{
		  return S_ERROR;
		}
	    }
	}

      return S_SUCCESS;
    }
  else
    {
      /* Class attribute scans are always single row scan. */
      return S_END;
    }
}

/*
 * scan_gby_skip_note_key_start () - K (CBRD-27664): the candidate row at oidno starts a key record when it reached the
 *				     next mark. Marks of keys whose objects were all filtered out are passed with it, and
 *				     the flag stays set until a row is delivered and the executor takes it.
 */
static inline void
scan_gby_skip_note_key_start (INDX_GBY_SKIP * gby, int oidno)
{
  while (gby->key_start_next < gby->key_start_cnt && gby->key_starts[gby->key_start_next] <= oidno)
    {
      gby->key_start = true;
      gby->key_start_next++;
    }
}

/*
 * scan_index_take_nl_slice () - the OID buffer of an outer row whose OIDs a batched nested-loop join read from the
 *				 index when it collected the row: the index is not walked again
 *   return: S_SUCCESS, or S_END when the row has no OID
 *   isidp(in/out):
 */
static SCAN_CODE
scan_index_take_nl_slice (INDX_SCAN_ID * isidp)
{
  int count = isidp->nl_slice_cnt;

  isidp->nl_slice_cnt = -1;
  isidp->oids_count = count;
  isidp->oid_list->oid_cnt = count;
  if (count == 0)
    {
      return S_END;
    }
  assert (count <= isidp->oid_list->capacity);
  memcpy (isidp->oid_list->oidp, isidp->nl_slice, count * sizeof (OID));
  /* the join told the OS about the pages of the first nl_slice_ahead OIDs: the windows go on from there */
  isidp->ahead_next = (isidp->nl_slice_ahead >= count) ? INT_MAX : isidp->nl_slice_ahead;
  isidp->ahead_distance = isidp->nl_slice_ahead;

  return S_SUCCESS;
}

/*
 * scan_index_nl_batch_ok () - can a batched nested-loop join read this inner scan's OIDs ahead of its heap lookups?
 *   return: true for a plain index scan of one key or one range that looks its rows up in the heap
 *   scan_id(in): the inner scan, rewound for an outer row
 */
bool
scan_index_nl_batch_ok (const SCAN_ID * scan_id)
{
  const INDX_SCAN_ID *isidp = &scan_id->s.isid;

  return (scan_id->type == S_INDX_SCAN && !scan_id->grouped && scan_id->position == S_BEFORE
	  && scan_id->direction == S_FORWARD && !scan_id->mvcc_select_lock_needed && scan_id->scan_op_type == S_SELECT
	  && !scan_id->single_fetched && !scan_id->scan_immediately_stop
	  && isidp->oid_list != NULL && !SCAN_IS_INDEX_COVERED (isidp) && !isidp->multi_range_opt.use
	  && !isidp->iss.use && !isidp->need_count_only && isidp->gby_skip == NULL
	  && isidp->key_limit_upper == -1 && isidp->key_limit_lower == -1 && isidp->indx_info != NULL
	  && (isidp->indx_info->range_type == R_KEY || isidp->indx_info->range_type == R_RANGE)
	  /* a bitmap heap scan reads the index itself and would read it again after the batch */
	  && !isidp->bitmap_planned && !isidp->scan_cache.mvcc_disabled_class);
}

/*
 * scan_index_nl_batch_has_miss () - check whether any heap page of the just-collected OIDs is absent from the buffer
 *   return: true when at least one checked heap page is not in the buffer pool; false when all are resident
 *   scan_id(in): the inner scan after call_get_next_index_oidset ()
 *   first_only(in): true for semi/anti/single-row scans that only read-ahead the first OID of each row
 */
static bool
scan_index_nl_batch_has_miss (const SCAN_ID * scan_id, bool first_only)
{
  const INDX_SCAN_ID *isidp = &scan_id->s.isid;
  VPID vpids[SCAN_INDEX_READ_AHEAD_DISTANCE];
  int count = isidp->oids_count;
  int n = 0;
  int i;

  if (count <= 0)
    {
      return false;
    }
  if (count == 1 || first_only)
    {
      VPID vpid;

      vpid.pageid = isidp->oid_list->oidp[0].pageid;
      vpid.volid = isidp->oid_list->oidp[0].volid;
      return pgbuf_has_unbuffered_page (&vpid, 1);
    }
  if (count > SCAN_INDEX_READ_AHEAD_DISTANCE)
    {
      count = SCAN_INDEX_READ_AHEAD_DISTANCE;
    }
  for (i = 0; i < count; i++)
    {
      const OID *oid = &isidp->oid_list->oidp[i];

      if (n > 0 && vpids[n - 1].pageid == oid->pageid && vpids[n - 1].volid == oid->volid)
	{
	  continue;
	}
      vpids[n].pageid = oid->pageid;
      vpids[n].volid = oid->volid;
      n++;
    }
  return pgbuf_has_unbuffered_page (vpids, n);
}

/*
 * scan_index_nl_batch_collect () - read the OIDs of the current outer row from the index, without its heap lookups
 *   return: S_SUCCESS (OIDs copied when they fit), S_DOESNT_EXIST (only_on_miss was true and no heap page was absent
 *	     from the buffer pool; nothing was copied into *oids and the OIDs stay in isidp->oid_list), or S_ERROR
 *   scan_id(in/out): the inner scan, rewound for the outer row
 *   heap_id(in): the heap of the caller's array
 *   oids(in/out): the caller's array, which the row's OIDs are appended to; grown here as they need
 *   alloc(in/out): OIDs the array has room for
 *   used(in): OIDs in it
 *   cap(in): OIDs the array may grow to
 *   n_oids(out):
 *   complete(out): false when the row has more OIDs than one buffer: nothing is copied, and the row scan reads the
 *		    index itself, or goes on from the buffer (scan_index_nl_batch_keep_first ())
 *   only_on_miss(in): when true (batch currently empty), skip copying into *oids and return S_DOESNT_EXIST if the
 *		       row has no OIDs or all of its checked heap pages are already resident in the buffer pool
 *   first_only(in): when only_on_miss is true, check only the first OID's heap page
 */
SCAN_CODE
scan_index_nl_batch_collect (THREAD_ENTRY * thread_p, SCAN_ID * scan_id, HL_HEAPID heap_id, OID ** oids, int *alloc,
			     int used, int cap, int *n_oids, bool * complete, bool only_on_miss, bool first_only)
{
  INDX_SCAN_ID *isidp = &scan_id->s.isid;
  SCAN_CODE ret;
  TSC_TICKS start_tick, end_tick;
  TSCTIMEVAL tv_diff;
  UINT64 old_fetches = 0, old_ioreads = 0;
  UINT64 old_read_keys = 0, old_qualified_keys = 0, old_key_qualified_rows = 0;
  bool on_trace = thread_is_on_trace (thread_p);

  *n_oids = 0;
  *complete = false;

  if (isidp->nl_deferred)
    {
      /* scan_next_index_scan () already called call_get_next_index_oidset () and accounted its trace stats */
      isidp->nl_deferred = false;
      only_on_miss = false;
      ret = S_SUCCESS;
    }
  else
    {
      if (on_trace)
	{
	  tsc_getticks (&start_tick);
	  old_fetches = perfmon_get_from_statistic (thread_p, PSTAT_PB_NUM_FETCHES);
	  old_ioreads = perfmon_get_from_statistic (thread_p, PSTAT_PB_NUM_IOREADS);
	  old_read_keys = scan_id->scan_stats.read_keys;
	  old_qualified_keys = scan_id->scan_stats.qualified_keys;
	  old_key_qualified_rows = scan_id->scan_stats.key_qualified_rows;
	}

      ret = call_get_next_index_oidset (thread_p, scan_id, isidp, true);

      if (on_trace)
	{
	  UINT64 fetches = perfmon_get_from_statistic (thread_p, PSTAT_PB_NUM_FETCHES) - old_fetches;
	  UINT64 ioreads = perfmon_get_from_statistic (thread_p, PSTAT_PB_NUM_IOREADS) - old_ioreads;

	  tsc_getticks (&end_tick);
	  tsc_elapsed_time_usec (&tv_diff, end_tick, start_tick);
	  TSC_ADD_TIMEVAL (scan_id->scan_stats.elapsed_scan, tv_diff);
	  scan_id->scan_stats.num_fetches += fetches;
	  scan_id->scan_stats.num_ioreads += ioreads;
	  if (scan_id->partition_stats != NULL)
	    {
	      /* as scan_next_scan () does for the search of a row scan */
	      TSC_ADD_TIMEVAL (scan_id->partition_stats->elapsed_scan, tv_diff);
	      scan_id->partition_stats->num_fetches += fetches;
	      scan_id->partition_stats->num_ioreads += ioreads;
	      scan_id->partition_stats->read_keys += scan_id->scan_stats.read_keys - old_read_keys;
	      scan_id->partition_stats->qualified_keys += scan_id->scan_stats.qualified_keys - old_qualified_keys;
	      scan_id->partition_stats->key_qualified_rows +=
		scan_id->scan_stats.key_qualified_rows - old_key_qualified_rows;
	    }
	}
    }

  if (ret == S_ERROR)
    {
      return S_ERROR;
    }
  if (only_on_miss)
    {
      if (ret != S_SUCCESS || isidp->oids_count <= 0)
	{
	  *complete = true;
	  return S_DOESNT_EXIST;
	}
      if (!scan_index_nl_batch_has_miss (scan_id, first_only))
	{
	  *n_oids = isidp->oids_count;
	  *complete = BTREE_END_OF_SCAN (&isidp->bt_scan);
	  if (isidp->oids_count <= SCAN_INDEX_READ_AHEAD_DISTANCE && !first_only)
	    {
	      /* all OIDs in this buffer were just verified resident: skip a redundant scan_index_read_ahead () */
	      isidp->ahead_next = INT_MAX;
	    }
	  return S_DOESNT_EXIST;
	}
    }
  if (ret == S_SUCCESS)
    {
      /* the caller takes a row while half of its array, one OID buffer, is free. A scan opened again may have got a
       * larger buffer, after index_scan_oid_buffer_size was raised (CBRD-28138): its OIDs are then left to the row
       * path, as those of a key with more OIDs than one buffer are */
      if (isidp->oids_count > cap - used)
	{
	  return S_SUCCESS;
	}
      if (isidp->oids_count > *alloc - used)
	{
	  /* the array starts small: most batches of a join whose pages are in the buffer hold a few OIDs */
	  int new_alloc = MIN (cap, MAX (*alloc * 2, used + isidp->oids_count));
	  OID *new_oids = (OID *) rtmem_realloc (heap_id, *oids, new_alloc * sizeof (OID));

	  if (new_oids == NULL)
	    {
	      return S_ERROR;
	    }
	  *oids = new_oids;
	  *alloc = new_alloc;
	}
      memcpy (*oids + used, isidp->oid_list->oidp, isidp->oids_count * sizeof (OID));
      *n_oids = isidp->oids_count;
    }
  if (!BTREE_END_OF_SCAN (&isidp->bt_scan))
    {
      return S_SUCCESS;
    }
  *complete = true;

  return S_SUCCESS;
}

/*
 * scan_index_nl_batch_keep_first () - the row scan of the outer row goes on from the OIDs
 *				       scan_index_nl_batch_collect () has just read, when they were not all of the row's
 *   return: false when the scan's buffer holds no OID: the row scan reads the index itself
 *   scan_id(in/out): the inner scan, after the collect
 *
 * Note: The scan is left where its first step leaves it after the first read of the index, one OID before the
 *	 buffer's first: the next step takes that OID, and reads the index on from where the collect stopped once the
 *	 buffer is used up. The rewind for the next outer row puts the scan before its start again.
 */
bool
scan_index_nl_batch_keep_first (SCAN_ID * scan_id)
{
  INDX_SCAN_ID *isidp = &scan_id->s.isid;

  assert (scan_id->type == S_INDX_SCAN && scan_id->position == S_BEFORE && !scan_id->grouped);
  assert (!isidp->multi_range_opt.use && !isidp->need_count_only && !SCAN_IS_INDEX_COVERED (isidp));

  if (isidp->oids_count <= 0)
    {
      return false;
    }
  scan_id->position = S_ON;
  isidp->curr_oidno = -1;

  return true;
}

/*
 * scan_index_nl_batch_keep () - the index stays where scan_index_nl_batch_collect () has just stopped, inside a key
 *				 with more OIDs than one buffer, while the outer rows held ahead of this one are joined
 *   return: false when the collect left no OID or reached the key's end: nothing is kept
 *   scan_id(in/out): the inner scan, after the collect
 *
 * Note: The rows held ahead are joined from the OIDs the batch read for them and never read the index: the scan is
 *	 rewound for each of them by scan_index_nl_batch_rewind (), which leaves the key values and the place in the
 *	 index alone. The rewind for the row the index was kept for ends this; so does scan_index_nl_batch_unkeep ()
 *	 when that row is not joined after all.
 */
bool
scan_index_nl_batch_keep (SCAN_ID * scan_id)
{
  INDX_SCAN_ID *isidp = &scan_id->s.isid;

  assert (scan_id->type == S_INDX_SCAN && scan_id->position == S_BEFORE && !scan_id->grouped);
  assert (!isidp->multi_range_opt.use && !isidp->need_count_only && !SCAN_IS_INDEX_COVERED (isidp));

  if (isidp->oids_count <= 0 || BTREE_END_OF_SCAN (&isidp->bt_scan))
    {
      return false;
    }
  isidp->nl_keep_index = true;

  return true;
}

/*
 * scan_index_nl_batch_rewind () - rewind for a held outer row of a batch that keeps the index for its last row
 *   return: for the last row, whether the index is still where the collect stopped: the row's scan then goes on from
 *	     there after the OIDs the batch gives it; true for the others
 *   scan_id(in/out): the inner scan
 *   last(in): the row is the one the index was kept for
 */
bool
scan_index_nl_batch_rewind (SCAN_ID * scan_id, bool last)
{
  INDX_SCAN_ID *isidp = &scan_id->s.isid;

  assert (scan_id->type == S_INDX_SCAN && !scan_id->grouped && isidp->nl_keep_index);

  scan_id->single_fetched = false;
  scan_id->null_fetched = false;
  scan_id->position = S_BEFORE;
  isidp->curr_oidno = -1;
  if (!last)
    {
      return true;
    }
  isidp->nl_keep_index = false;

  return (isidp->curr_keyno == 0 && isidp->bt_scan.is_scan_started && !BTREE_END_OF_SCAN (&isidp->bt_scan));
}

/*
 * scan_index_nl_batch_unkeep () - the rows of a batch that kept the index are dropped
 *   scan_id(in/out): the inner scan; its next rewind is a whole one
 */
void
scan_index_nl_batch_unkeep (SCAN_ID * scan_id)
{
  if (scan_id->type == S_INDX_SCAN)
    {
      scan_id->s.isid.nl_keep_index = false;
    }
}

/*
 * scan_index_nl_batch_read_ahead () - name the heap pages of a batch's OIDs to the OS before the lookups start
 *   return: pages named; 0 when every page is in the buffer already
 *   oids(in): in lookup order
 *   count(in):
 *   looked_up(in/out): gets the pages looked up in the buffer added
 */
int
scan_index_nl_batch_read_ahead (THREAD_ENTRY * thread_p, const OID * oids, int count, int *looked_up)
{
  VPID vpids[SCAN_INDEX_READ_AHEAD_DISTANCE];
  int num_hinted = 0;
  int n = 0;
  int i;

  if (count <= 1)
    {
      /* one page: the lookup reads it right now */
      return 0;
    }
  for (i = 0; i < count; i++)
    {
      if (n > 0 && vpids[n - 1].pageid == oids[i].pageid && vpids[n - 1].volid == oids[i].volid)
	{
	  continue;
	}
      vpids[n].pageid = oids[i].pageid;
      vpids[n].volid = oids[i].volid;
      n++;
      if (n == SCAN_INDEX_READ_AHEAD_DISTANCE)
	{
	  num_hinted += pgbuf_read_ahead (thread_p, vpids, n);
	  *looked_up += n;
	  n = 0;
	}
    }
  if (n > 1 || (n == 1 && num_hinted > 0))
    {
      num_hinted += pgbuf_read_ahead (thread_p, vpids, n);
      *looked_up += n;
    }

  return num_hinted;
}

/*
 * scan_next_index_scan () - The scan is moved to the next index scan item.
 *   return: SCAN_CODE (S_SUCCESS, S_END, S_ERROR)
 *   scan_id(in/out): Scan identifier
 *
 * Note: If there are no more scan items, S_END is returned. If an error occurs, S_ERROR is returned.
 */
STATIC_INLINE SCAN_CODE
scan_next_index_scan (THREAD_ENTRY * thread_p, SCAN_ID * scan_id)
{
  INDX_SCAN_ID *isidp;
  FILTER_INFO data_filter;
  QFILE_TUPLE_RECORD tplrec = QFILE_TUPLE_RECORD_INITIALIZER;
  SCAN_CODE lookup_status;
  TRAN_ISOLATION isolation;

  TSC_TICKS start_tick, end_tick;
  TSCTIMEVAL tv_diff;

  isidp = &scan_id->s.isid;

  assert (!OID_ISNULL (&isidp->cls_oid));

  /* multi range optimization safe guard : fall-back to normal output (OID list or covering index instead of "on the
   * fly" lists), if sorting column is not yet set at this stage; also 'grouped' is not supported */
  if (isidp->multi_range_opt.use && (isidp->multi_range_opt.sort_att_idx == NULL || scan_id->grouped))
    {
      isidp->multi_range_opt.use = false;
      scan_id->scan_stats.multi_range_opt = false;
    }

  /* set data filter information */
  data_filter =
  {
  &isidp->scan_pred,
      &isidp->pred_attrs, NULL, NULL, scan_id->val_list, scan_id->vd, &isidp->cls_oid, NULL, NULL, NULL, 0, -1};

  /* Due to the length of time that we hold onto the oid list, it is possible at lower isolation levels (UNCOMMITTED
   * INSTANCES) that the index/heap may have changed since the oid list was read from the btree.  In particular, some
   * of the instances that we are reading may have been deleted by the time we go to fetch them via heap_get_visible_version ().
   * According to the semantics of UNCOMMITTED, it is ok if they are deleted out from under us and we can ignore the
   * SCAN_DOESNT_EXIST error. */

  isolation = logtb_find_current_isolation (thread_p);

  if (isidp->bitmap_planned)
    {
      /* a bitmap heap scan: every row the index finds is recorded first, then the heap is read in file order */
      if (isidp->bitmap == NULL && scan_id->position == S_BEFORE
	  && scan_index_bitmap_start (thread_p, scan_id) != NO_ERROR)
	{
	  return S_ERROR;
	}
      if (isidp->bitmap != NULL)
	{
	  return scan_next_index_bitmap (thread_p, scan_id, &data_filter, isolation);
	}
    }

  while (1)
    {
      /* get next object from OID list */
      if (scan_id->grouped)
	{
	  assert (isidp->oid_list != NULL);
	  /* grouped scan */
	  if (scan_id->direction == S_FORWARD)
	    {
	      /* move forward (to the next object) */
	      if (isidp->curr_oidno == -1)
		{
		  isidp->curr_oidno = 0;	/* first oid number */
		  isidp->curr_oidp = isidp->oid_list->oidp;
		}
	      else if (isidp->curr_oidno < isidp->oids_count - 1)
		{
		  isidp->curr_oidno++;
		  isidp->curr_oidp++;
		}
	      else
		{
		  return S_END;
		}
	    }
	  else
	    {
	      /* move backward (to the previous object */
	      if (isidp->curr_oidno == isidp->oids_count)
		{
		  isidp->curr_oidno = isidp->oids_count - 1;
		  isidp->curr_oidp = GET_NTH_OID (isidp->oid_list->oidp, isidp->curr_oidno);
		}
	      else if (isidp->curr_oidno > 0)
		{
		  isidp->curr_oidno--;
		  isidp->curr_oidp = GET_NTH_OID (isidp->oid_list->oidp, isidp->curr_oidno);
		}
	      else
		{
		  return S_END;
		}
	    }
	}
      else
	{
	  /* non-grouped, regular index scan */
	  if (scan_id->position == S_BEFORE)
	    {
	      SCAN_CODE ret;
	      /* Either we are not using ISS, or we are using it, and in this case, we are supposed to be here for the
	       * first time */
	      assert_release (!isidp->iss.use || isidp->iss.current_op == ISS_OP_NONE);
	      if (isidp->min_max_one_key)
		{
		  /* the first key of the pass is the MIN or MAX: no condition above the index can reject it */
		  isidp->key_limit_upper = 1;
		}
	      /* a scan opened again may have got a smaller OID buffer than the one its OIDs were read with, after
	       * index_scan_oid_buffer_size was lowered: the index is read again then */
	      if (isidp->nl_slice_cnt >= 0 && isidp->nl_slice_cnt <= isidp->oid_list->capacity)
		{
		  ret = scan_index_take_nl_slice (isidp);
		}
	      else
		{
		  isidp->nl_slice_cnt = -1;
		  ret = call_get_next_index_oidset (thread_p, scan_id, isidp, true);
		}
	      if (ret != S_SUCCESS)
		{
		  return ret;
		}
	      if (isidp->nl_defer_on_miss && isidp->oids_count > 0)
		{
		  if ((BTREE_END_OF_SCAN (&isidp->bt_scan) || isidp->nl_defer_first_only)
		      && scan_index_nl_batch_has_miss (scan_id, isidp->nl_defer_first_only))
		    {
		      /* heap page absent from buffer: defer to NL batch with OIDs already in oid_list */
		      isidp->nl_deferred = true;
		      return S_END;
		    }
		  if (isidp->oids_count <= SCAN_INDEX_READ_AHEAD_DISTANCE && !isidp->nl_defer_first_only)
		    {
		      isidp->ahead_next = INT_MAX;
		    }
		}

	      scan_id->position = S_ON;
	      isidp->curr_oidno = 0;	/* first oid number */
	      if (isidp->need_count_only == true)
		{
		  /* no more scan is needed. just return */
		  return S_SUCCESS;
		}

	      if (SCAN_IS_INDEX_COVERED (isidp))
		{
		  qfile_close_list (thread_p, isidp->indx_cov.list_id);
		  if (qfile_open_list_scan (isidp->indx_cov.list_id, isidp->indx_cov.lsid) != NO_ERROR)
		    {
		      return S_ERROR;
		    }
		}
	      else
		{
		  if (isidp->multi_range_opt.use)
		    {
		      assert (isidp->curr_oidno < isidp->multi_range_opt.cnt);
		      assert (isidp->multi_range_opt.top_n_items[isidp->curr_oidno] != NULL);
		      isidp->curr_oidp = &(isidp->multi_range_opt.top_n_items[isidp->curr_oidno]->inst_oid);
		    }
		  else
		    {
		      assert (isidp->oid_list != NULL);
		      isidp->curr_oidp = GET_NTH_OID (isidp->oid_list->oidp, isidp->curr_oidno);
		    }
		  assert (HEAP_ISVALID_OID (thread_p, isidp->curr_oidp) != DISK_INVALID);
		}
	    }
	  else if (scan_id->position == S_GO_BACKWARD)
	    {
	      SCAN_CODE ret;
	      isidp->curr_keyno = -1;
	      if (SCAN_IS_INDEX_COVERED (isidp))
		{
		  /* read the other end into an empty list: a pass with no key limit, whose first rows a condition above
		   * the index rejected, left rows of its own unread there, and they would be read before the appended
		   * ones (CBRD-28565) */
		  qfile_close_scan (thread_p, isidp->indx_cov.lsid);
		  if (qfile_truncate_list (thread_p, isidp->indx_cov.list_id) != NO_ERROR)
		    {
		      return S_ERROR;
		    }
		  if (isidp->min_max_one_key)
		    {
		      isidp->key_limit_upper = 1;
		    }
		}
	      ret = call_get_next_index_oidset (thread_p, scan_id, isidp, true);
	      if (ret != S_SUCCESS)
		{
		  return ret;
		}

	      isidp->curr_oidno = 0;	/* first oid number */
	      scan_id->position = S_ON;
	      if (SCAN_IS_INDEX_COVERED (isidp))
		{
		  qfile_close_list (thread_p, isidp->indx_cov.list_id);
		  if (qfile_open_list_scan (isidp->indx_cov.list_id, isidp->indx_cov.lsid) != NO_ERROR)
		    {
		      return S_ERROR;
		    }
		}
	      else
		{
		  /* the OIDs were read again from the other end: point at the first one, as S_BEFORE does.  The pointer
		   * was left at the slot where the forward scan found its row, so when a data filter had rejected the
		   * keys ahead of it, the backward scan took another row for its first one (CBRD-28007) */
		  if (isidp->multi_range_opt.use)
		    {
		      assert (isidp->curr_oidno < isidp->multi_range_opt.cnt);
		      assert (isidp->multi_range_opt.top_n_items[isidp->curr_oidno] != NULL);
		      isidp->curr_oidp = &(isidp->multi_range_opt.top_n_items[isidp->curr_oidno]->inst_oid);
		    }
		  else
		    {
		      assert (isidp->oid_list != NULL);
		      isidp->curr_oidp = GET_NTH_OID (isidp->oid_list->oidp, isidp->curr_oidno);
		    }
		  assert (HEAP_ISVALID_OID (thread_p, isidp->curr_oidp) != DISK_INVALID);
		}
	    }
	  else if (scan_id->position == S_ON)
	    {
	      int oids_cnt;
	      /* we are in the S_ON case */

	      oids_cnt = isidp->multi_range_opt.use ? isidp->multi_range_opt.cnt : isidp->oids_count;

	      /* if there are OIDs left */
	      if (isidp->curr_oidno < oids_cnt - 1)
		{
		  isidp->curr_oidno++;
		  if (isidp->need_count_only == true)
		    {
		      /* no more scan is needed. just return */
		      return S_SUCCESS;
		    }

		  if (!SCAN_IS_INDEX_COVERED (isidp))
		    {
		      if (isidp->multi_range_opt.use)
			{
			  assert (isidp->curr_oidno < isidp->multi_range_opt.cnt);
			  assert (isidp->multi_range_opt.top_n_items[isidp->curr_oidno] != NULL);

			  isidp->curr_oidp = &(isidp->multi_range_opt.top_n_items[isidp->curr_oidno]->inst_oid);
			}
		      else
			{
			  assert (isidp->oid_list != NULL);
			  isidp->curr_oidp = GET_NTH_OID (isidp->oid_list->oidp, isidp->curr_oidno);
			}
		      assert (HEAP_ISVALID_OID (thread_p, isidp->curr_oidp) != DISK_INVALID);
		    }
		  else
		    {
		      /* TODO: Index covering case keeps OID's in isidp->indx_cov.list_id and not in isidp->oid_list.
		       * Fall through. */
		    }
		}
	      else
		{
		  /* there are no more OIDs left. Decide what to do */

		  /* We can ignore the END OF SCAN signal if we're certain there can be more results, for instance if
		   * we have a multiple range scan, or if we have the "index skip scan" optimization on */
		  if (BTREE_END_OF_SCAN (&isidp->bt_scan) && isidp->indx_info->range_type != R_RANGELIST
		      && isidp->indx_info->range_type != R_KEYLIST && !isidp->iss.use)
		    {
		      return S_END;
		    }
		  else
		    {
		      SCAN_CODE ret;
		      bool go_to_next_iss_value;

		      if (isidp->nl_keep_index)
			{
			  /* the OIDs were all of a held outer row's: the place in the index is another row's
			   * (scan_index_nl_batch_keep ()) */
			  return S_END;
			}

		      /* a list in a range is exhausted */
		      if (isidp->multi_range_opt.use)
			{
			  /* for "on the fly" case (multi range opt), all ranges are exhausted from first shoot, force
			   * exit */
			  isidp->oids_count = 0;
			  return S_END;
			}

		      if (SCAN_IS_INDEX_COVERED (isidp))
			{
			  qfile_close_scan (thread_p, isidp->indx_cov.lsid);
			  if (scan_empty_indx_cov_list (thread_p, &isidp->indx_cov) != NO_ERROR)
			    {
			      return S_ERROR;
			    }
			}
		      /* if this the current scan is not done (i.e. the buffer was full and we need to fetch more rows,
		       * do not go to the next value */
		      go_to_next_iss_value = BTREE_END_OF_SCAN (&isidp->bt_scan)
			&& (isidp->indx_info->range_type == R_KEY || isidp->indx_info->range_type == R_RANGE);
		      ret = call_get_next_index_oidset (thread_p, scan_id, isidp, go_to_next_iss_value);
		      if (ret != S_SUCCESS)
			{
			  return ret;
			}

		      isidp->curr_oidno = 0;	/* first oid number */
		      if (isidp->need_count_only == true)
			{
			  /* no more scan is needed. just return */
			  return S_SUCCESS;
			}

		      if (SCAN_IS_INDEX_COVERED (isidp))
			{
			  qfile_close_list (thread_p, isidp->indx_cov.list_id);
			  if (qfile_open_list_scan (isidp->indx_cov.list_id, isidp->indx_cov.lsid) != NO_ERROR)
			    {
			      return S_ERROR;
			    }
			}
		      else
			{
			  assert (isidp->oid_list != NULL);
			  isidp->curr_oidp = isidp->oid_list->oidp;
			  assert (HEAP_ISVALID_OID (thread_p, isidp->curr_oidp) != DISK_INVALID);
			}
		    }
		}
	    }
	  else if (scan_id->position == S_AFTER)
	    {
	      return S_END;
	    }
	  else
	    {
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_UNKNOWN_CRSPOS, 0);
	      return S_ERROR;
	    }
	}

      assert (scan_id->position == S_ON);

      if (isidp->gby_skip != NULL)
	{
	  scan_gby_skip_note_key_start (isidp->gby_skip, isidp->curr_oidno);
	}

      scan_id->scan_stats.key_qualified_rows++;

      /* get pages for read */
      if (!SCAN_IS_INDEX_COVERED (isidp))
	{
	  perfmon_inc_stat (thread_p, PSTAT_BT_NUM_NONCOVERED);

	  assert (isidp->curr_oidno >= 0);
	  assert (isidp->curr_oidp != NULL);
	  assert (HEAP_ISVALID_OID (thread_p, isidp->curr_oidp) != DISK_INVALID);

	  if (thread_is_on_trace (thread_p))
	    {
	      tsc_getticks (&start_tick);
	    }

	  if (isidp->curr_oidno + isidp->ahead_distance / 2 >= isidp->ahead_next)
	    {
	      scan_id->scan_stats.read_ahead_pages += scan_index_read_ahead (thread_p, isidp, false);
	    }

	  lookup_status = scan_next_index_lookup_heap (thread_p, scan_id, isidp, &data_filter, isolation, NULL);

	  if (thread_is_on_trace (thread_p))
	    {
	      tsc_getticks (&end_tick);
	      tsc_elapsed_time_usec (&tv_diff, end_tick, start_tick);
	      TSC_ADD_TIMEVAL (scan_id->scan_stats.elapsed_lookup, tv_diff);
	    }

	  if (lookup_status == S_SUCCESS)
	    {
	      scan_id->scan_stats.data_qualified_rows++;
	    }
	  else if (lookup_status == S_DOESNT_EXIST)
	    {
	      if (scan_id->mvcc_select_lock_needed && isidp->key_limit_upper != -1
		  && isidp->key_limit_upper < DB_BIGINT_MAX)
		{
		  isidp->key_limit_upper++;
		}
	      /* not qualified, continue to the next tuple */
	      continue;
	    }
	  else
	    {
	      /* S_ERROR, S_END */
	      return lookup_status;
	    }
	}
      else
	{
	  /* TO DO - in MVCC when mvcc_select_lock_needed is true index coverage must be disabled */
	  if (isidp->multi_range_opt.use)
	    {
	      assert (isidp->curr_oidno < isidp->multi_range_opt.cnt);
	      assert (isidp->multi_range_opt.top_n_items[isidp->curr_oidno] != NULL);

	      if (scan_dump_key_into_tuple (thread_p, isidp,
					    &(isidp->multi_range_opt.top_n_items[isidp->curr_oidno]->index_value),
					    isidp->curr_oidp, &isidp->multi_range_opt.tplrec) != NO_ERROR)
		{
		  return S_ERROR;
		}
	      /* the dumped tuple has the covering list's layout: bind + set it */
	      qfile_slot_set_tuple_ptr_and_layout (&tplrec, isidp->multi_range_opt.tplrec.tpl, 0,
						   &isidp->indx_cov.list_id->type_list);
	    }
	  else
	    {
	      if (qfile_scan_list_next (thread_p, isidp->indx_cov.lsid, &tplrec, PEEK) != S_SUCCESS)
		{
		  return S_ERROR;
		}
	    }

	  perfmon_inc_stat (thread_p, PSTAT_BT_NUM_COVERED);

	  if (scan_id->val_list)
	    {
	      if (fetch_val_list (thread_p, isidp->indx_cov.regu_val_list, scan_id->vd, NULL, NULL, &tplrec, PEEK) !=
		  NO_ERROR)
		{
		  return S_ERROR;
		}
	    }
	}

      return S_SUCCESS;
    }
}

// *INDENT-OFF*
scan_bitmap_marks::~scan_bitmap_marks ()
{
  THREAD_ENTRY *thread_p = thread_get_thread_entry_info ();

  for (int i = 0; i < m_bm_nworkers; i++)
    {
      scan_bitmap_worker &w = m_bm_workers[i];

      if (w.rec.tfile != nullptr)
	{
	  (void) qmgr_free_list_temp_file (thread_p, m_bm_query_id, w.rec.tfile);
	}
      if (w.sub.tfile != nullptr)
	{
	  (void) qmgr_free_list_temp_file (thread_p, m_bm_query_id, w.sub.tfile);
	}
      if (w.over != nullptr)
	{
	  qfile_destroy_list (thread_p, w.over);
	  qfile_free_list_id (w.over);
	}
    }
  for (int i = 0; i < m_bm_nworkers; i++)
    {
      m_bm_workers[i].~scan_bitmap_worker ();
    }
  (void) rtmem_free (rtmem_qctx_to_heap_id (m_bm_qctx), m_bm_workers);
  /* before the context may go */
  m_bm_sectors = scan_bitmap_vector<FILE_PARTIAL_SECTOR> ();
  m_bm_part_pages = scan_bitmap_vector<std::uint32_t> ();
  if (m_bm_qctx != nullptr)
    {
      rtmem_qctx_detach (m_bm_qctx);
      m_bm_qctx = nullptr;
    }
}

scan_bitmap_table::~scan_bitmap_table ()
{
  if (qctx != nullptr)
    {
      HL_HEAPID hid = rtmem_qctx_to_heap_id (qctx);
      if (e != nullptr)
	{
	  (void) rtmem_free (hid, e);
	  e = nullptr;
	}
      if (b != nullptr)
	{
	  (void) rtmem_free (hid, b);
	  b = nullptr;
	}
    }
  else
    {
      free_and_init (e);
      free_and_init (b);
    }
}

int
scan_bitmap_table::init (int entries, int buckets, struct rtmem_query_ctx *qctx_p)
{
  size_t e_bytes = sizeof (scan_bitmap_entry) * entries;
  size_t b_bytes = sizeof (std::uint16_t) * buckets;
  qctx = qctx_p;
  if (qctx != nullptr)
    {
      e = (scan_bitmap_entry *) rtmem_qctx_alloc_for (qctx, e_bytes, "entries of a bitmap scan");
      b = (std::uint16_t *) rtmem_qctx_alloc_for (qctx, b_bytes, "slot bits of a bitmap scan");
    }
  else
    {
      e = (scan_bitmap_entry *) malloc (e_bytes);
      b = (std::uint16_t *) malloc (b_bytes);
    }
  if (e == nullptr || b == nullptr)
    {
      if (qctx != nullptr)
	{
	  HL_HEAPID hid = rtmem_qctx_to_heap_id (qctx);
	  if (e != nullptr)
	    {
	      (void) rtmem_free (hid, e);
	      e = nullptr;
	    }
	  if (b != nullptr)
	    {
	      (void) rtmem_free (hid, b);
	      b = nullptr;
	    }
	}
      else
	{
	  free_and_init (e);
	  free_and_init (b);
	}
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, e_bytes);
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  memset (b, 0, b_bytes);
  n = 0;
  cap = entries;
  nb = buckets;
  shift = 64 - __builtin_ctz ((unsigned int) buckets);
  return NO_ERROR;
}

void
scan_bitmap_table::clear ()
{
  n = 0;
  memset (b, 0, nb * sizeof (std::uint16_t));
}

/* a temp page of records: the page header every temp page of a query has, then this header, then the records */
struct bitmap_page_header
{
  VPID next;
  std::int32_t n;
  std::int32_t unused;
};
static const int SCAN_BITMAP_PAGE_HEADER = QFILE_PAGE_HEADER_SIZE;

int
scan_bitmap_marks::write (THREAD_ENTRY *thread_p, scan_bitmap_writer &wr)
{
  const int per_page = (DB_PAGESIZE - SCAN_BITMAP_PAGE_HEADER - (int) sizeof (bitmap_page_header))
		       / (int) sizeof (scan_bitmap_record);
  const int n = (int) wr.batch.size ();

  if (n == 0)
    {
      return NO_ERROR;
    }
  if (wr.tfile == nullptr)
    {
      wr.tfile = qmgr_create_new_temp_file (thread_p, m_bm_query_id, TEMP_FILE_MEMBUF_NONE);
      if (wr.tfile == nullptr)
	{
	  ASSERT_ERROR ();
	  return er_errid ();
	}
    }

  /* group the batch by chain in one pass each way */
  wr.start.assign (wr.chain.size () + 1, 0);
  for (int i = 0; i < n; i++)
    {
      wr.start[wr.where[i] + 1]++;
    }
  for (size_t k = 0; k < wr.chain.size (); k++)
    {
      wr.start[k + 1] += wr.start[k];
    }
  wr.order.resize (n);
  for (int i = 0; i < n; i++)
    {
      wr.order[wr.start[wr.where[i]]++] = (std::uint16_t) i;
    }

  PAGE_PTR page = nullptr;
  std::uint32_t cur = 0;
  int error_code = NO_ERROR;

  for (int i = 0; i < n; i++)
    {
      const scan_bitmap_record &r = wr.batch[wr.order[i]];
      const std::uint32_t where = wr.where[wr.order[i]];

      if (page != nullptr && where != cur)
	{
	  qmgr_set_dirty_page (thread_p, page, FREE, NULL, wr.tfile);
	  page = nullptr;
	}
      cur = where;

      scan_bitmap_chain &c = wr.chain[where];

      if (page == nullptr && !VPID_ISNULL (&c.tail))
	{
	  page = qmgr_get_old_page (thread_p, &c.tail, wr.tfile);
	  if (page == nullptr)
	    {
	      ASSERT_ERROR_AND_SET (error_code);
	      break;
	    }
	}
      if (page == nullptr || c.tail_n >= per_page)
	{
	  VPID vpid;
	  PAGE_PTR fresh = qmgr_get_new_page (thread_p, &vpid, wr.tfile);

	  if (fresh == nullptr)
	    {
	      ASSERT_ERROR_AND_SET (error_code);
	      break;
	    }
	  if (page != nullptr)
	    {
	      ((bitmap_page_header *) (page + SCAN_BITMAP_PAGE_HEADER))->next = vpid;
	      qmgr_set_dirty_page (thread_p, page, FREE, NULL, wr.tfile);
	    }
	  else
	    {
	      c.first = vpid;
	    }
	  bitmap_page_header *h = (bitmap_page_header *) (fresh + SCAN_BITMAP_PAGE_HEADER);

	  VPID_SET_NULL (&h->next);
	  h->n = 0;
	  c.tail = vpid;
	  c.tail_n = 0;
	  page = fresh;
	}
      memcpy (page + SCAN_BITMAP_PAGE_HEADER + sizeof (bitmap_page_header) + (size_t) c.tail_n * sizeof (scan_bitmap_record), &r,
	      sizeof (scan_bitmap_record));
      c.tail_n++;
      c.n += (c.n < UINT32_MAX);
      ((bitmap_page_header *) (page + SCAN_BITMAP_PAGE_HEADER))->n = c.tail_n;
    }
  if (page != nullptr)
    {
      qmgr_set_dirty_page (thread_p, page, FREE, NULL, wr.tfile);
    }
  wr.batch.clear ();
  wr.where.clear ();
  return error_code;
}

/* nobody writes the chain any more: its pages are read without a lock of ours */
template <typename F>
int
scan_bitmap_marks::read_chain (THREAD_ENTRY *thread_p, const scan_bitmap_writer &wr, std::uint32_t chain,
			  F &&each)
{
  if (chain >= wr.chain.size ())
    {
      return NO_ERROR;
    }
  for (VPID vpid = wr.chain[chain].first; !VPID_ISNULL (&vpid);)
    {
      PAGE_PTR page = qmgr_get_old_page_read_only (thread_p, &vpid, wr.tfile);
      int error_code = NO_ERROR;

      if (page == nullptr)
	{
	  ASSERT_ERROR_AND_SET (error_code);
	  return error_code;
	}
      const bitmap_page_header *h = (const bitmap_page_header *) (page + SCAN_BITMAP_PAGE_HEADER);
      const scan_bitmap_record *recs = (const scan_bitmap_record *) (page + SCAN_BITMAP_PAGE_HEADER + sizeof (bitmap_page_header));

      for (int k = 0; k < h->n && error_code == NO_ERROR; k++)
	{
	  error_code = each (recs[k].page, recs[k].word, recs[k].bits);
	}
      vpid = h->next;
      qmgr_free_old_page (thread_p, page, wr.tfile);
      if (error_code != NO_ERROR)
	{
	  return error_code;
	}
    }
  return NO_ERROR;
}

int
scan_bitmap_marks::mark (THREAD_ENTRY *thread_p, scan_bitmap_worker *w, const OID *oid, int *sector_hint)
{
  const int sectid = SECTOR_FROM_PAGEID (oid->pageid);
  int s = *sector_hint;

  if (s < 0 || m_bm_sectors[s].vsid.sectid != sectid || m_bm_sectors[s].vsid.volid != oid->volid)
    {
      int low = 0;
      int high = (int) m_bm_sectors.size () - 1;

      s = -1;
      while (low <= high)
	{
	  const int mid = (low + high) / 2;
	  const VSID &vsid = m_bm_sectors[mid].vsid;

	  if (vsid.volid == oid->volid && vsid.sectid == sectid)
	    {
	      s = mid;
	      break;
	    }
	  if (vsid.volid < oid->volid || (vsid.volid == oid->volid && vsid.sectid < sectid))
	    {
	      low = mid + 1;
	    }
	  else
	    {
	      high = mid - 1;
	    }
	}
      if (s < 0)
	{
	  /* a sector the heap got after the list was taken */
	  return NO_ERROR;
	}
      *sector_hint = s;
    }

  const int page_offset = oid->pageid - SECTOR_FIRST_PAGEID (sectid);

  if ((m_bm_sectors[s].page_bitmap & ((std::uint64_t) 1 << page_offset)) == 0)
    {
      /* a page the heap got after the list was taken */
      return NO_ERROR;
    }
  if (oid->slotid >= SCAN_BITMAP_WORDS * 64)
    {
      DB_VALUE value;
      DB_VALUE *value_p = &value;

      if (w->over == nullptr)
	{
	  TP_DOMAIN *domain = &tp_Oid_domain;
	  QFILE_TUPLE_VALUE_TYPE_LIST type_list;

	  type_list.type_cnt = 1;
	  type_list.domp = &domain;
	  w->over = qfile_open_list (thread_p, &type_list, NULL, m_bm_query_id, 0, NULL);
	  if (w->over == nullptr)
	    {
	      int error_code = er_errid ();

	      return error_code == NO_ERROR ? ER_FAILED : error_code;
	    }
	}
      db_make_oid (&value, oid);
      return qfile_add_values_tuple_to_list (thread_p, w->over, &value_p, 1);
    }

  const std::uint32_t page = (std::uint32_t) s * DISK_SECTOR_NPAGES + page_offset;
  const int word = oid->slotid >> 6;
  const std::uint64_t bit = (std::uint64_t) 1 << (oid->slotid & 63);

  if (!w->switched)
    {
      scan_bitmap_entry *p = w->tbl.get (page);

      if (p != nullptr)
	{
	  p->w[word] |= bit;
	  return NO_ERROR;
	}
      /* full for the first time: the entries outside the first partition's first part leave as records, the others
       * move to the front of the table */
      int n_kept = 0;

      for (int i = 0; i < w->tbl.n; i++)
	{
	  const scan_bitmap_entry &x = w->tbl.e[i];

	  if ((x.page >> 6) < m_bm_first_unit_sectors)
	    {
	      w->tbl.e[n_kept++] = x;
	      continue;
	    }
	  const std::uint32_t part = unit_of (x.page) / m_bm_nsub;

	  for (int k = 0; k < SCAN_BITMAP_WORDS; k++)
	    {
	      if (x.w[k] != 0)
		{
		  int error_code = add (thread_p, w->rec, part, x.page, k, x.w[k]);

		  if (error_code != NO_ERROR)
		    {
		      return error_code;
		    }
		}
	    }
	}
      w->tbl.clear ();
      for (int i = 0; i < n_kept; i++)
	{
	  /* the entry it gets is its own place, cleared */
	  const scan_bitmap_entry x = w->tbl.e[i];

	  memcpy (w->tbl.get (x.page)->w, x.w, sizeof (x.w));
	}
      w->switched = true;
    }

  if ((std::uint32_t) s < m_bm_first_unit_sectors)
    {
      scan_bitmap_entry *p = w->tbl.get (page);

      if (p == nullptr)
	{
	  /* a part's pages fit a table: bitmap_init_on_main */
	  assert (false);
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
	  return ER_GENERIC_ERROR;
	}
      p->w[word] |= bit;
      return NO_ERROR;
    }
  return add (thread_p, w->rec, unit_of (page) / m_bm_nsub, page, word, bit);
}

int
scan_bitmap_marks::end_marks (THREAD_ENTRY *thread_p, scan_bitmap_worker *w)
{
  if (w->over != nullptr)
    {
      /* the list's last page is fixed by this thread */
      qfile_close_list (thread_p, w->over);
      w->over_closed = true;
    }
  /* the table's entries by partition, so that a heap worker reads those of its partition only */
  try
    {
      /* tbl_start last: load () and count_marks () take the entries as ordered when it is not empty */
      w->tbl_order.resize (w->tbl.n);
      w->tbl_start.assign (m_bm_nparts + 1, 0);
    }
  catch (const std::bad_alloc &)
    {
      ASSERT_ERROR ();
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  for (int i = 0; i < w->tbl.n; i++)
    {
      w->tbl_start[unit_of (w->tbl.e[i].page) / m_bm_nsub + 1]++;
    }
  for (std::uint32_t k = 0; k < m_bm_nparts; k++)
    {
      w->tbl_start[k + 1] += w->tbl_start[k];
    }
  for (int i = 0; i < w->tbl.n; i++)
    {
      w->tbl_order[w->tbl_start[unit_of (w->tbl.e[i].page) / m_bm_nsub]++] = (std::uint16_t) i;
    }
  /* each start moved to its partition's end, the next one's start */
  for (std::uint32_t k = m_bm_nparts; k > 0; k--)
    {
      w->tbl_start[k] = w->tbl_start[k - 1];
    }
  w->tbl_start[0] = 0;
  return write (thread_p, w->rec);
}

int
scan_bitmap_marks::load (THREAD_ENTRY *thread_p, scan_bitmap_worker *w, std::uint32_t part, std::uint32_t end,
			 std::uint32_t sub)
{
  scan_bitmap_table &table = w->heap_tbl;
  int error_code = NO_ERROR;
  /* an entry of the part being read */
  auto keep = [&table] (std::uint32_t page, int word, std::uint64_t bits) -> int
  {
    scan_bitmap_entry *p = table.get (page);

    if (p == nullptr)
      {
	/* a part's pages fit a table: bitmap_init_on_main */
	assert (false);
	er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
	return ER_GENERIC_ERROR;
      }
    p->w[word] |= bits;
    return NO_ERROR;
  };

  {
    /* nothing of the table is on offer while it is loaded: a worker that copies a chunk holds the mutex */
    std::lock_guard<std::mutex> guard (w->share_mutex);

    w->share_next = w->share_n = 0;
  }
  if (table.e == nullptr)
    {
      error_code = table.init (m_bm_cap, m_bm_buckets, m_bm_qctx);
      if (error_code != NO_ERROR)
	{
	  return error_code;
	}
    }
  table.clear ();

  if (sub > 0)
    {
      error_code = read_chain (thread_p, w->sub, sub, keep);
    }
  else
    {
      /* the partition's first part stays here; the other parts go to this worker's own temp file */
      auto put = [&] (std::uint32_t page, int word, std::uint64_t bits) -> int
      {
	const std::uint32_t to = m_bm_nsub > 1 ? unit_of (page) % m_bm_nsub : 0;

	return to == 0 ? keep (page, word, bits) : add (thread_p, w->sub, to, page, word, bits);
      };

      if (m_bm_nsub > 1)
	{
	  /* shortcut: the pages the previous partition's parts took stay in the temp file until the scan ends,
	   * reuse them when heaps of this size become common */
	  try
	    {
	      w->sub.reset (m_bm_nsub);
	    }
	  catch (const std::bad_alloc &)
	    {
	      ASSERT_ERROR ();
	      return ER_OUT_OF_VIRTUAL_MEMORY;
	    }
	}
      for (int i = 0; i < m_bm_nworkers && error_code == NO_ERROR; i++)
	{
	  const scan_bitmap_worker &from = m_bm_workers[i];

	  /* a worker that left the index step by an error has no entries in order, and the scan has stopped */
	  for (std::uint32_t k = from.tbl_start.empty () ? 0 : from.tbl_start[part];
	       !from.tbl_start.empty () && k < from.tbl_start[end] && error_code == NO_ERROR; k++)
	    {
	      const scan_bitmap_entry &x = from.tbl.e[from.tbl_order[k]];

	      for (int j = 0; j < SCAN_BITMAP_WORDS && error_code == NO_ERROR; j++)
		{
		  if (x.w[j] != 0)
		    {
		      error_code = put (x.page, j, x.w[j]);
		    }
		}
	    }
	  for (std::uint32_t p = part; p < end && error_code == NO_ERROR && from.rec.tfile != nullptr; p++)
	    {
	      error_code = read_chain (thread_p, from.rec, p, put);
	    }
	}
      if (error_code == NO_ERROR)
	{
	  error_code = write (thread_p, w->sub);
	}
    }
  if (error_code != NO_ERROR)
    {
      return error_code;
    }

  try
    {
      w->order.resize (table.n);
    }
  catch (const std::bad_alloc &)
    {
      ASSERT_ERROR ();
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  for (int i = 0; i < table.n; i++)
    {
      w->order[i] = i;
    }
  std::sort (w->order.begin (), w->order.end (), [&table] (std::uint32_t x, std::uint32_t y)
  {
    return table.e[x].page < table.e[y].page;
  });
  {
    std::lock_guard<std::mutex> guard (w->share_mutex);

    w->share_n = w->order.size ();
  }
  return NO_ERROR;
}

void
scan_bitmap_marks::count_marks ()
{
  for (std::uint32_t part = 0; part < m_bm_nparts; part++)
    {
      std::uint64_t pages = 0;

      for (int i = 0; i < m_bm_nworkers; i++)
	{
	  const scan_bitmap_worker &from = m_bm_workers[i];

	  if (!from.tbl_start.empty ())
	    {
	      /* the same page counts once a worker that marked it */
	      pages += from.tbl_start[part + 1] - from.tbl_start[part];
	    }
	  if (part < from.rec.chain.size ())
	    {
	      /* a record marks one page: the records bound the pages of the chain */
	      pages += from.rec.chain[part].n;
	    }
	}
      /* a partition wider than a table is divided by the worker that takes it, alone */
      m_bm_part_pages[part] = (std::uint32_t) ((m_bm_nsub > 1 && pages > 0) ? m_bm_cap : MIN (pages, (std::uint64_t) m_bm_cap));
    }
}

bool
scan_bitmap_marks::take_partitions (std::uint32_t *part, std::uint32_t *end)
{
  std::call_once (m_bm_counted, [this] { count_marks (); });

  std::uint32_t first = m_bm_next_part.load (std::memory_order_relaxed);

  while (true)
    {
      std::uint32_t last = first;
      std::uint32_t pages = 0;

      /* partitions without a mark add nothing; the first with marks always fits */
      while (last < m_bm_nparts && pages + m_bm_part_pages[last] <= (std::uint32_t) m_bm_cap)
	{
	  pages += m_bm_part_pages[last++];
	}
      if (m_bm_next_part.compare_exchange_weak (first, last, std::memory_order_relaxed))
	{
	  *part = first;
	  *end = last;
	  return pages > 0;
	}
    }
}

int
scan_bitmap_marks::take_chunk (scan_bitmap_worker *from, scan_bitmap_entry *chunk, VPID *ahead, int *n_ahead)
{
  std::lock_guard<std::mutex> guard (from->share_mutex);
  const size_t at = from->share_next;
  const size_t n = from->share_n;
  int count = 0;

  *n_ahead = 0;
  if (at >= n)
    {
      return 0;
    }
  for (; count < SCAN_BITMAP_CHUNK && at + count < n; count++)
    {
      chunk[count] = from->heap_tbl.e[from->order[at + count]];
    }
  from->share_next = at + count;
  /* the pages after the ones read next are told to the OS, wherever they lie: a read then does not wait for a
   * hint just given. The table's first pages are told with them. */
  for (size_t k = at == 0 ? 0 : at + SCAN_BITMAP_CHUNK; k < MIN (at + 2 * SCAN_BITMAP_CHUNK, n); k++)
    {
      page_vpid (from->heap_tbl.e[from->order[k]].page, &ahead[(*n_ahead)++]);
    }
  return count;
}

bool
scan_bitmap_marks::take_over (THREAD_ENTRY *thread_p, scan_bitmap_worker *taker, int *error_code)
{
  bool expected = false;
  scan_bitmap_worker *base = nullptr;

  *error_code = NO_ERROR;
  if (!m_bm_over_taken.compare_exchange_strong (expected, true))
    {
      return false;
    }
  for (int i = 0; i < m_bm_nworkers; i++)
    {
      scan_bitmap_worker &w = m_bm_workers[i];

      if (w.over == nullptr || w.over->tuple_cnt == 0)
	{
	  continue;
	}
      if (base == nullptr)
	{
	  base = &w;
	  continue;
	}
      *error_code = qfile_append_list (thread_p, base->over, w.over);
      if (*error_code != NO_ERROR)
	{
	  return false;
	}
    }
  if (base == nullptr)
    {
      return false;
    }
  /* two keys of one row, or two workers, record the same OID twice */
  if (qfile_sort_list (thread_p, base->over, NULL, Q_DISTINCT, true) == nullptr)
    {
      /* the sort destroyed the list's file; the list itself goes with its worker */
      ASSERT_ERROR_AND_SET (*error_code);
      return false;
    }
  if (qfile_open_list_scan (base->over, &m_bm_over_scan) != NO_ERROR)
    {
      ASSERT_ERROR_AND_SET (*error_code);
      return false;
    }
  m_bm_over_list = base->over;
  taker->scans_over = true;
  return true;
}

SCAN_CODE
scan_bitmap_marks::next_over (THREAD_ENTRY *thread_p, OID *oid)
{
  DB_VALUE value;
  bool is_null;
  SCAN_CODE scan = qfile_scan_list_next (thread_p, &m_bm_over_scan, &m_bm_over_tuple, PEEK);

  if (scan != S_SUCCESS)
    {
      return scan;
    }
  if (qfile_slot_read_column_value (&m_bm_over_tuple, 0, m_bm_over_list->type_list.domp[0], &value, false, &is_null)
      != NO_ERROR || is_null)
    {
      assert (false);
      return S_ERROR;
    }
  COPY_OID (oid, db_get_oid (&value));
  return S_SUCCESS;
}

void
scan_bitmap_marks::close_worker (THREAD_ENTRY *thread_p, scan_bitmap_worker *w)
{
  if (w->over != nullptr && !w->over_closed)
    {
      /* a worker stopped inside its index step: after end_marks () the list is the merging worker's, which appends
       * to it and sorts it while this worker ends */
      qfile_close_list (thread_p, w->over);
    }
  if (w->scans_over)
    {
      qfile_slot_clear (&m_bm_over_tuple);
      qfile_close_scan (thread_p, &m_bm_over_scan);
      w->scans_over = false;
    }
}

bool
scan_bitmap_marks::scan_qualifies (const INDX_SCAN_ID *isidp)
{
  return isidp->bitmap_planned && isidp->indx_info != nullptr && isidp->indx_info->coverage == 0
	 && !isidp->need_count_only && isidp->gby_skip == nullptr && !isidp->multi_range_opt.use && !isidp->iss.use
	 && !mvcc_is_mvcc_disabled_class (&isidp->cls_oid);
}

int
scan_bitmap_marks::init (THREAD_ENTRY *thread_p, const VFID *heap_vfid, int nworkers, QUERY_ID query_id)
{
  FILE_FTAB_COLLECTOR collector = FILE_FTAB_COLLECTOR_INITIALIZER;
  int error_code;

  m_bm_query_id = query_id;
  if (query_id != NULL_QUERY_ID)
    {
      m_bm_qctx = qmgr_get_query_ctx (thread_p, query_id);
      if (m_bm_qctx != nullptr)
	{
	  rtmem_qctx_attach (m_bm_qctx);
	}
    }
  /* The sector list below misses every page allocated after it. With the statement's snapshot taken first, the
   * rows on those pages all belong to transactions the snapshot does not see, so a mark outside the list is
   * dropped. */
  if (logtb_get_mvcc_snapshot (thread_p) == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_MVCC_CANT_GET_SNAPSHOT, 0);
      return ER_MVCC_CANT_GET_SNAPSHOT;
    }
  error_code = file_get_all_data_sectors (thread_p, heap_vfid, &collector);
  if (error_code == NO_ERROR && collector.nsects > 0)
    {
      const size_t nsects = (size_t) collector.nsects;
      const HL_HEAPID heap_id = rtmem_qctx_to_heap_id (m_bm_qctx);
      /* a table and its buckets take the memory of an index scan's key buffer; an entry is found by a 16-bit place */
      const size_t memory = (size_t) MAX (prm_get_integer_value (PRM_ID_INDEX_SCAN_KEY_BUFFER_PAGES), 1) * DB_PAGESIZE;
      size_t buckets;
      size_t units = 1;

      static_assert (sizeof (scan_bitmap_entry) == BITMAP_HEAP_ENTRY_SIZE, "the optimizer prices a table by this size");
      BITMAP_HEAP_TABLE_BUCKETS (buckets, memory);
      m_bm_buckets = (int) buckets;
      m_bm_cap = BITMAP_HEAP_TABLE_ENTRIES (memory, buckets);

      m_bm_part_pages = scan_bitmap_vector<std::uint32_t> (scan_bitmap_allocator<std::uint32_t> (heap_id));
      m_bm_sectors = scan_bitmap_vector<FILE_PARTIAL_SECTOR> (scan_bitmap_allocator<FILE_PARTIAL_SECTOR> (heap_id));
      try
	{
	  m_bm_sectors.assign (collector.partsect_ftab, collector.partsect_ftab + nsects);
	  m_bm_part_pages.assign (SCAN_BITMAP_MAX_PARTITIONS, 0);
	}
      catch (const std::bad_alloc &)
	{
	  ASSERT_ERROR ();
	  db_private_free_and_init (thread_p, collector.partsect_ftab);
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
      std::sort (m_bm_sectors.begin (), m_bm_sectors.end (),
		 [] (const FILE_PARTIAL_SECTOR &a, const FILE_PARTIAL_SECTOR &b)
      {
	return a.vsid.volid != b.vsid.volid ? a.vsid.volid < b.vsid.volid : a.vsid.sectid < b.vsid.sectid;
      });

      /* a part is a run of whole sectors: the sectors of the largest one must fit a table. A small heap still gets
       * a few partitions a worker, so that the heap step is shared as the index step is. */
      while ((nsects + units - 1) / units * DISK_SECTOR_NPAGES > (size_t) m_bm_cap
	     || (units < (size_t) MAX (nworkers, 1) * 4 && units < nsects))
	{
	  units *= 2;
	}
      m_bm_nparts = (std::uint32_t) MIN (units, (size_t) SCAN_BITMAP_MAX_PARTITIONS);
      m_bm_nsub = (std::uint32_t) (units / m_bm_nparts);
      m_bm_first_unit_sectors = (std::uint32_t) ((nsects + units - 1) / units);

      m_bm_workers = (scan_bitmap_worker *) rtmem_alloc (heap_id, sizeof (scan_bitmap_worker) * MAX (nworkers, 1));
      if (m_bm_workers == nullptr)
	{
	  error_code = ER_OUT_OF_VIRTUAL_MEMORY;
	}
      else
	{
	  for (m_bm_nworkers = 0; m_bm_nworkers < MAX (nworkers, 1); m_bm_nworkers++)
	    {
	      placement_new (&m_bm_workers[m_bm_nworkers], heap_id);
	    }
	}
      for (int i = 0; i < m_bm_nworkers && error_code == NO_ERROR; i++)
	{
	  error_code = m_bm_workers[i].tbl.init (m_bm_cap, m_bm_buckets, m_bm_qctx);
	  if (error_code != NO_ERROR)
	    {
	      break;
	    }
	  try
	    {
	      m_bm_workers[i].rec.reset (m_bm_nparts);
	    }
	  catch (const std::bad_alloc &)
	    {
	      ASSERT_ERROR_AND_SET (error_code);
	    }
	}
      if (error_code == NO_ERROR)
	{
	  m_bm_on = true;
	}
    }
  if (collector.partsect_ftab != NULL)
    {
      db_private_free_and_init (thread_p, collector.partsect_ftab);
    }
  return error_code;
}

// *INDENT-ON*

/*
 * scan_fix_bitmap_heap_page () - fix a heap page a bitmap heap scan recorded, before its rows are read
 *   return: error code
 *   scan_cache(in/out): the scan's cache: its page watcher gets the page
 *   vpid(in):
 *   is_fixed(out): false when the page is gone
 *
 * Note: The page was in the heap when the scan started; vacuum may have emptied and deallocated it since. A row
 *	 lookup fixes its page as one that must exist, so the page is fixed here first; the lookup takes it from the
 *	 scan cache.
 */
int
scan_fix_bitmap_heap_page (THREAD_ENTRY * thread_p, HEAP_SCANCACHE * scan_cache, const VPID * vpid, bool * is_fixed)
{
  int error_code;

  *is_fixed = false;
  if (scan_cache->page_watcher.pgptr != NULL)
    {
      const VPID *held = pgbuf_get_vpid_ptr (scan_cache->page_watcher.pgptr);

      if (VPID_EQ (held, vpid))
	{
	  /* kept from the row before */
	  *is_fixed = true;
	  return NO_ERROR;
	}
      /* release the page of the previous lookup first: two heap pages are never held together here */
      pgbuf_ordered_unfix (thread_p, &scan_cache->page_watcher);
    }
  error_code = pgbuf_ordered_fix (thread_p, vpid, OLD_PAGE_MAYBE_DEALLOCATED, PGBUF_LATCH_READ,
				  &scan_cache->page_watcher);
  if (scan_cache->page_watcher.pgptr == NULL)
    {
      if (error_code != NO_ERROR && error_code != ER_PB_BAD_PAGEID)
	{
	  return error_code;
	}
      er_clear ();
      return NO_ERROR;
    }
  if (error_code != NO_ERROR)
    {
      pgbuf_ordered_unfix (thread_p, &scan_cache->page_watcher);
      return error_code;
    }
  *is_fixed = true;
  return NO_ERROR;
}

/*
 * scan_bitmap_copy_home () - the row of a slot as the copy of its heap page holds it, when the snapshot sees it there
 *   return: recdes, or NULL when the row must be looked up on the page
 *   copy(in): the copy of the page
 *   slotid(in):
 *   scan_cache(in): the scan's cache (its snapshot)
 *   recdes(out): peeked from the copy
 *
 * Note: A heap step that keeps no page between its rows copies a page with enough marked rows
 *	 (scan_bitmap_copies_page ()) once on entering it and reads from the copy the REC_HOME rows the snapshot sees,
 *	 as the cached heap scan does (CBRD-28805). Any other row (a relocated or big one, an empty slot, a version
 *	 newer than the snapshot, a delete the snapshot sees) is looked up on the page the way a step that copies
 *	 nothing looks every row up: that page may be gone since the copy.
 */
RECDES *
scan_bitmap_copy_home (THREAD_ENTRY * thread_p, PGBUF_COPY_BUFFER_HANDLE copy, PGSLOTID slotid,
		       HEAP_SCANCACHE * scan_cache, RECDES * recdes)
{
  PAGE_PTR pgptr = pgbuf_copy_buffer_get_page_ptr (copy);
  MVCC_SNAPSHOT *snapshot = scan_cache->mvcc_snapshot;
  MVCC_REC_HEADER mvcc_header;

  if (spage_get_record_type (pgptr, slotid) != REC_HOME
      || spage_get_record (thread_p, pgptr, slotid, recdes, PEEK) != S_SUCCESS
      || or_mvcc_get_header (recdes, &mvcc_header) != NO_ERROR)
    {
      return NULL;
    }
  /* heap_scan_get_visible_version () checks the returned row again in its shortcut and must reach the same answer;
   * otherwise it falls through to heap_get_visible_version_internal (), which fixes the page as one that must exist,
   * and vacuum may have deallocated the page since the copy. The two agree while both read this header against the
   * same snapshot: the callers pass the class OID (without it the shortcut sees nothing visible) and ask for no OOS
   * expansion (with it the shortcut skips a row holding OOS OIDs), and scan_bitmap_marks::scan_qualifies () keeps
   * out classes without MVCC, whose rows the shortcut takes as visible without the snapshot. */
  if (MVCC_IS_HEADER_ALL_VISIBLE (&mvcc_header)
      || (snapshot != NULL && snapshot->snapshot_fnc != NULL
	  && snapshot->snapshot_fnc (thread_p, &mvcc_header, snapshot) == SNAPSHOT_SATISFIED))
    {
      return recdes;
    }
  return NULL;
}

// *INDENT-OFF*
/* a serial index scan run as a bitmap heap scan: the scan is the one worker of its marks */
struct scan_index_bitmap
{
  HL_HEAPID heap_id;		/* that holds this struct */
  scan_bitmap_marks marks;
  scan_bitmap_worker *worker;
  int sector_hint;		/* sector of the last mark */
  bool heap_step;		/* the index step is over */
  bool part_on;			/* partitions [part, part_end) are being read */
  std::uint32_t part;
  std::uint32_t part_end;
  std::uint32_t sub;		/* which part of it */
  size_t entry;			/* place in worker->order of the page being read, or to read next */
  bool entry_on;		/* that page's rows are being looked up */
  int next_slot;		/* its slots before this one are done */
  VPID vpid;
  bool over_asked;		/* the lists were asked for */
  bool over_on;			/* ... and are being read */
  OID oid;			/* the row being looked up */
  PGBUF_COPY_BUFFER_HANDLE copy;	/* the copy of the page being read, for a step that keeps no page; NULL otherwise */
  VPID copy_vpid;		/* the page in copy */
  bool copy_page;		/* the page being read has enough recorded rows to be copied (scan_bitmap_copies_page ()) */
};
// *INDENT-ON*

static void
scan_index_bitmap_delete (scan_index_bitmap * bm)
{
  const HL_HEAPID heap_id = bm->heap_id;

  bm->~scan_index_bitmap ();
  (void) rtmem_free (heap_id, bm);
}

/*
 * scan_index_bitmap_start () - whether a serial index scan the plan marked runs as a bitmap heap scan
 *   return: error code
 *   scan_id(in/out): its s.isid.bitmap is set when it does
 *
 * Note: A scan that locks the rows it reads, a grouped scan, a backward scan, a scan stopped by a key limit and a
 *	 scan its block may stop at the first rows keep the lookup in key order.
 */
static int
scan_index_bitmap_start (THREAD_ENTRY * thread_p, SCAN_ID * scan_id)
{
  INDX_SCAN_ID *isidp = &scan_id->s.isid;
  scan_index_bitmap *bm;
  int error_code;

  if (!scan_bitmap_marks::scan_qualifies (isidp) || scan_id->scan_op_type != S_SELECT
      || scan_id->mvcc_select_lock_needed || scan_id->grouped || scan_id->direction != S_FORWARD
      || isidp->key_limit_lower != -1 || isidp->key_limit_upper != -1 || isidp->check_not_vacuumed
      || isidp->ahead_single)
    {
      return NO_ERROR;
    }

  /* on the query context: the scan of a parallel subquery may be closed by another thread than opened it */
  const HL_HEAPID heap_id = ((scan_id->vd != NULL && scan_id->vd->xasl_state != NULL)
			     ? rtmem_qctx_to_heap_id (scan_id->vd->xasl_state->qctx) : 0);
  bm = (scan_index_bitmap *) rtmem_alloc (heap_id, sizeof (scan_index_bitmap));
  if (bm == NULL)
    {
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  placement_new (bm);
  bm->heap_id = heap_id;
  /* the scan's own query: a nested statement may be the transaction's latest one */
  error_code = bm->marks.init (thread_p, &isidp->hfid.vfid, 1,
			       (scan_id->vd != NULL && scan_id->vd->xasl_state != NULL)
			       ? scan_id->vd->xasl_state->query_id : qmgr_get_current_query_id (thread_p));
  if (error_code != NO_ERROR || !bm->marks.on ())
    {
      /* an empty heap has nothing to record */
      scan_index_bitmap_delete (bm);
      return error_code;
    }
  bm->worker = bm->marks.claim_worker ();
  bm->sector_hint = -1;
  bm->heap_step = false;
  bm->part_on = false;
  bm->part = 0;
  bm->part_end = 0;
  bm->sub = 0;
  bm->entry = 0;
  bm->entry_on = false;
  bm->next_slot = 0;
  VPID_SET_NULL (&bm->vpid);
  bm->over_asked = false;
  bm->over_on = false;
  OID_SET_NULL (&bm->oid);
  /* out of memory leaves the step looking every row up on its page */
  bm->copy = (!isidp->bitmap_keep_page && !scan_id->fixed) ? pgbuf_copy_buffer_alloc () : NULL;
  VPID_SET_NULL (&bm->copy_vpid);
  bm->copy_page = false;
  isidp->bitmap = bm;
  return NO_ERROR;
}

/*
 * scan_index_bitmap_free () - end a serial bitmap heap scan: its page, its list pages, its temp files
 */
static void
scan_index_bitmap_free (THREAD_ENTRY * thread_p, INDX_SCAN_ID * isidp)
{
  scan_index_bitmap *bm = (scan_index_bitmap *) isidp->bitmap;

  if (bm == NULL)
    {
      return;
    }
  if (isidp->scancache_inited && isidp->scan_cache.page_watcher.pgptr != NULL)
    {
      pgbuf_ordered_unfix (thread_p, &isidp->scan_cache.page_watcher);
    }
  bm->marks.close_worker (thread_p, bm->worker);
  pgbuf_copy_buffer_free (bm->copy);
  scan_index_bitmap_delete (bm);
  isidp->bitmap = NULL;
}

/*
 * scan_next_index_bitmap () - the next row of a serial bitmap heap scan
 *   return: SCAN_CODE (S_SUCCESS, S_END, S_ERROR)
 *   scan_id(in/out):
 *   data_filter(in):
 *   isolation(in):
 *
 * Note: The first call reads the whole key range and records every OID (index step). Every call then returns the
 *	 next recorded row the snapshot sees and the data filter passes, partition by partition, page by page in file
 *	 order (heap step), and at last the rows of the over-width list.
 */
static SCAN_CODE
scan_next_index_bitmap (THREAD_ENTRY * thread_p, SCAN_ID * scan_id, FILTER_INFO * data_filter, TRAN_ISOLATION isolation)
{
  INDX_SCAN_ID *isidp = &scan_id->s.isid;
  scan_index_bitmap *bm = (scan_index_bitmap *) isidp->bitmap;
  const bool on_trace = thread_is_on_trace (thread_p);
  UINT64 old_fetches = 0, old_ioreads = 0;
  TSC_TICKS start_tick, end_tick;
  TSCTIMEVAL tv_diff;
  SCAN_CODE status = S_SUCCESS;
  int error_code;

  if (scan_id->position == S_AFTER)
    {
      return S_END;
    }

  if (!bm->heap_step)
    {
      bool go_to_next_value = true;

      assert (scan_id->position == S_BEFORE);
      while (true)
	{
	  SCAN_CODE ret = call_get_next_index_oidset (thread_p, scan_id, isidp, go_to_next_value);

	  if (ret == S_END)
	    {
	      break;
	    }
	  if (ret != S_SUCCESS)
	    {
	      return ret;
	    }
	  for (int i = 0; i < isidp->oids_count; i++)
	    {
	      if (bm->marks.mark (thread_p, bm->worker, GET_NTH_OID (isidp->oid_list->oidp, i), &bm->sector_hint)
		  != NO_ERROR)
		{
		  return S_ERROR;
		}
	    }
	  scan_id->scan_stats.key_qualified_rows += isidp->oids_count;
	  if (BTREE_END_OF_SCAN (&isidp->bt_scan) && isidp->indx_info->range_type != R_RANGELIST
	      && isidp->indx_info->range_type != R_KEYLIST)
	    {
	      break;
	    }
	  go_to_next_value = BTREE_END_OF_SCAN (&isidp->bt_scan)
	    && (isidp->indx_info->range_type == R_KEY || isidp->indx_info->range_type == R_RANGE);
	}
      if (bm->marks.end_marks (thread_p, bm->worker) != NO_ERROR)
	{
	  return S_ERROR;
	}
      bm->heap_step = true;
      scan_id->position = S_ON;
      scan_id->scan_stats.bitmap_heap = 1;
    }

  /* the heap step is shown as a scan of its own: its time, page fixes and reads are counted apart */
  if (on_trace)
    {
      tsc_getticks (&start_tick);
      old_fetches = perfmon_get_from_statistic (thread_p, PSTAT_PB_NUM_FETCHES);
      old_ioreads = perfmon_get_from_statistic (thread_p, PSTAT_PB_NUM_IOREADS);
    }

  while (true)
    {
      bool is_fixed;
      int slot = -1;

      if (bm->entry_on)
	{
	  /* the next recorded slot of the page */
	  const std::uint64_t * words = bm->worker->heap_tbl.e[bm->worker->order[bm->entry]].w;

	  for (int bit = bm->next_slot; bit < SCAN_BITMAP_WORDS * 64;)
	    {
	      const std::uint64_t word = words[bit >> 6] >> (bit & 63);

	      if (word != 0)
		{
		  slot = bit + __builtin_ctzll (word);
		  break;
		}
	      bit = ((bit >> 6) + 1) << 6;
	    }
	  if (slot < 0)
	    {
	      bm->entry_on = false;
	      bm->entry++;
	      continue;
	    }
	  bm->next_slot = slot + 1;
	}
      else if (bm->part_on && bm->entry < bm->worker->order.size ())
	{
	  /* the next recorded page of the part */
	  if ((bm->entry & (DISK_SECTOR_NPAGES - 1)) == 0)
	    {
	      /* the pages after the ones read next are told to the OS, wherever they lie: a read then does not wait
	       * for a hint just given. The part's first pages are told with them. */
	      VPID vpids[DISK_SECTOR_NPAGES];
	      const size_t end = MIN (bm->entry + 2 * DISK_SECTOR_NPAGES, bm->worker->order.size ());

	      if (logtb_get_check_interrupt (thread_p) && logtb_is_interrupted (thread_p, true, &is_fixed))
		{
		  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_INTERRUPTED, 0);
		  status = S_ERROR;
		  break;
		}
	      for (size_t k = bm->entry == 0 ? 0 : bm->entry + DISK_SECTOR_NPAGES; k < end;)
		{
		  int count = 0;

		  for (; k < end && count < DISK_SECTOR_NPAGES; k++)
		    {
		      bm->marks.page_vpid (bm->worker->heap_tbl.e[bm->worker->order[k]].page, &vpids[count++]);
		    }
		  (void) pgbuf_read_ahead (thread_p, vpids, count);
		}
	    }
	  bm->marks.page_vpid (bm->worker->heap_tbl.e[bm->worker->order[bm->entry]].page, &bm->vpid);
	  scan_id->scan_stats.bitmap_heap_pages++;
	  bm->copy_page = bm->copy != NULL
	    && scan_bitmap_copies_page (bm->worker->heap_tbl.e[bm->worker->order[bm->entry]].w);
	  bm->entry_on = true;
	  bm->next_slot = 0;
	  continue;
	}
      else if (bm->part_on)
	{
	  /* the partition's next part, or the partition is done */
	  if (isidp->scan_cache.page_watcher.pgptr != NULL)
	    {
	      pgbuf_ordered_unfix (thread_p, &isidp->scan_cache.page_watcher);
	    }
	  if (++bm->sub < bm->marks.parts_of_partition ())
	    {
	      if (bm->marks.load (thread_p, bm->worker, bm->part, bm->part_end, bm->sub) != NO_ERROR)
		{
		  status = S_ERROR;
		  break;
		}
	      bm->entry = 0;
	    }
	  else
	    {
	      bm->part_on = false;
	    }
	  continue;
	}
      else if (!bm->over_asked && bm->marks.take_partitions (&bm->part, &bm->part_end))
	{
	  bm->sub = 0;
	  if (bm->marks.load (thread_p, bm->worker, bm->part, bm->part_end, 0) != NO_ERROR)
	    {
	      status = S_ERROR;
	      break;
	    }
	  bm->part_on = true;
	  bm->entry = 0;
	  continue;
	}
      else
	{
	  /* the rows whose slot is beyond an entry's width */
	  if (!bm->over_asked)
	    {
	      bm->over_asked = true;
	      bm->copy_page = bm->copy != NULL;
	      bm->over_on = bm->marks.take_over (thread_p, bm->worker, &error_code);
	      if (error_code != NO_ERROR)
		{
		  status = S_ERROR;
		  break;
		}
	    }
	  if (bm->over_on)
	    {
	      status = bm->marks.next_over (thread_p, &bm->oid);
	    }
	  if (!bm->over_on || status == S_END)
	    {
	      if (isidp->scan_cache.page_watcher.pgptr != NULL)
		{
		  pgbuf_ordered_unfix (thread_p, &isidp->scan_cache.page_watcher);
		}
	      scan_id->position = S_AFTER;
	      status = S_END;
	      break;
	    }
	  if (status != S_SUCCESS)
	    {
	      break;
	    }
	  if (bm->vpid.volid != bm->oid.volid || bm->vpid.pageid != bm->oid.pageid)
	    {
	      /* the list is in OID order: a page's rows follow each other */
	      scan_id->scan_stats.bitmap_heap_pages++;
	      bm->vpid.volid = bm->oid.volid;
	      bm->vpid.pageid = bm->oid.pageid;
	    }
	  slot = bm->oid.slotid;
	}

      RECDES copy_recdes;
      RECDES *home = NULL;

      if (bm->copy_page)
	{
	  if (!VPID_EQ (&bm->copy_vpid, &bm->vpid))
	    {
	      /* entering the page: it is fixed once, copied and let go at once */
	      error_code = scan_fix_bitmap_heap_page (thread_p, &isidp->scan_cache, &bm->vpid, &is_fixed);
	      if (error_code != NO_ERROR)
		{
		  status = S_ERROR;
		  break;
		}
	      if (is_fixed)
		{
		  pgbuf_copy_page_for_scan (isidp->scan_cache.page_watcher.pgptr, bm->copy);
		  pgbuf_ordered_unfix (thread_p, &isidp->scan_cache.page_watcher);
		  bm->copy_vpid = bm->vpid;
		}
	    }
	  if (VPID_EQ (&bm->copy_vpid, &bm->vpid))
	    {
	      home = scan_bitmap_copy_home (thread_p, bm->copy, (PGSLOTID) slot, &isidp->scan_cache, &copy_recdes);
	    }
	}
      if (home == NULL)
	{
	  /* look the row up on its page, fixed as one that may be gone; the lookup takes the page from the scan
	   * cache */
	  error_code = scan_fix_bitmap_heap_page (thread_p, &isidp->scan_cache, &bm->vpid, &is_fixed);
	  if (error_code != NO_ERROR)
	    {
	      status = S_ERROR;
	      break;
	    }
	  if (!is_fixed)
	    {
	      /* vacuum deallocated the page: no row of it is visible */
	      if (bm->entry_on)
		{
		  bm->entry_on = false;
		  bm->entry++;
		}
	      continue;
	    }
	}

      bm->oid.volid = bm->vpid.volid;
      bm->oid.pageid = bm->vpid.pageid;
      bm->oid.slotid = (PGSLOTID) slot;
      isidp->curr_oidp = &bm->oid;
      if (home != NULL)
	{
	  status = scan_next_index_lookup_heap (thread_p, scan_id, isidp, data_filter, isolation, home);
	}
      else
	{
	  const auto keep_page_save = isidp->scan_cache.cache_last_fix_page;

	  isidp->scan_cache.cache_last_fix_page = true;
	  status = scan_next_index_lookup_heap (thread_p, scan_id, isidp, data_filter, isolation, NULL);
	  isidp->scan_cache.cache_last_fix_page = keep_page_save;
	  if (!isidp->bitmap_keep_page && isidp->scan_cache.page_watcher.pgptr != NULL)
	    {
	      /* the row was copied: no page stays fixed while a block that may fix other pages works on it */
	      pgbuf_ordered_unfix (thread_p, &isidp->scan_cache.page_watcher);
	    }
	}
      if (status == S_DOESNT_EXIST)
	{
	  /* not visible or filtered out */
	  status = S_SUCCESS;
	  continue;
	}
      if (status == S_SUCCESS)
	{
	  scan_id->scan_stats.data_qualified_rows++;
	}
      break;
    }

  if (on_trace)
    {
      const UINT64 fetches = perfmon_get_from_statistic (thread_p, PSTAT_PB_NUM_FETCHES) - old_fetches;
      const UINT64 ioreads = perfmon_get_from_statistic (thread_p, PSTAT_PB_NUM_IOREADS) - old_ioreads;

      tsc_getticks (&end_tick);
      tsc_elapsed_time_usec (&tv_diff, end_tick, start_tick);
      TSC_ADD_TIMEVAL (scan_id->scan_stats.bitmap_heap_time, tv_diff);
      scan_id->scan_stats.bitmap_heap_fetches += fetches;
      scan_id->scan_stats.bitmap_heap_ioreads += ioreads;
      /* scan_next_scan_local () adds this call's fixes to the scan's own: taken off here, they show on the heap step's
       * line only */
      scan_id->scan_stats.num_fetches -= fetches;
      scan_id->scan_stats.num_ioreads -= ioreads;
    }
  return status;
}

/*
 * scan_next_index_lookup_heap () - fetch heap record and evaluate data filter
 *   return: SCAN_CODE (S_SUCCESS, S_END, S_ERROR, S_DOESNT_EXIST)
 *   scan_id(in/out): Scan identifier
 *   isidp(in/out): Index scan identifier
 *   data_filter(in): data filter information
 *   isolation(in): transaction isolation level
 *   copy_recdes(in): the row in the copy of its page, which the snapshot sees (scan_bitmap_copy_home ()); NULL to
 *		      look it up on its page
 *
 * Note: If the tuple is not qualified for data filter, S_DOESNT_EXIST is returned.
 */
STATIC_INLINE SCAN_CODE
scan_next_index_lookup_heap (THREAD_ENTRY * thread_p, SCAN_ID * scan_id, INDX_SCAN_ID * isidp,
			     FILTER_INFO * data_filter, TRAN_ISOLATION isolation, RECDES * copy_recdes)
{
  SCAN_CODE sp_scan;
  DB_LOGICAL ev_res;
  RECDES recdes = RECDES_INITIALIZER;
  indx_info *indx_infop;
  BTID *btid;
  char *indx_name_p;
  char *class_name_p;
  QFILE_TUPLE_RECORD tplrec = QFILE_TUPLE_RECORD_INITIALIZER;

  assert (scan_id != NULL);
  assert (isidp != NULL);
  assert (isidp->curr_oidp != NULL && !OID_ISNULL (isidp->curr_oidp));

  if (scan_id->fixed == false)
    {
      recdes.data = NULL;
    }

  {
    UINT64 io_before = (thread_p != NULL) ? thread_p->pgbuf_io_read_cnt : 0;

    if (copy_recdes != NULL)
      {
	sp_scan =
	  heap_scan_get_visible_version (thread_p, isidp->curr_oidp, &isidp->scan_cache.node.class_oid, &recdes,
					 copy_recdes, &isidp->scan_cache, scan_id->fixed, NULL_CHN,
					 HEAP_RECDES_DONT_CONSUME_RAW_BYTES, true);
      }
    else
      {
	sp_scan =
	  heap_get_visible_version (thread_p, isidp->curr_oidp, NULL, &recdes, &isidp->scan_cache, scan_id->fixed,
				    NULL_CHN, HEAP_RECDES_DONT_CONSUME_RAW_BYTES);
      }
    if (unlikely (thread_p != NULL && thread_p->pgbuf_io_read_cnt != io_before) && isidp->nl_miss_notify != NULL)
      {
	isidp->nl_miss_notify (isidp->nl_miss_arg);
      }
  }
  if (sp_scan == S_SNAPSHOT_NOT_SATISFIED)
    {
      if (SCAN_IS_INDEX_COVERED (isidp))
	{
	  /* goto the next tuple */
	  if (!isidp->multi_range_opt.use)
	    {
	      if (qfile_scan_list_next (thread_p, isidp->indx_cov.lsid, &tplrec, PEEK) != S_SUCCESS)
		{
		  return S_ERROR;
		}
	    }
	}

      return S_DOESNT_EXIST;	/* not qualified, continue to the next tuple */
    }
  else if (sp_scan == S_ERROR)
    {
      ASSERT_ERROR ();
      return sp_scan;
    }
  else
    {
      assert (sp_scan == S_SUCCESS || sp_scan == S_SUCCESS_CHN_UPTODATE);
    }

  if (!scan_id->fixed && !isidp->bitmap_keep_page && isidp->scan_cache.page_watcher.pgptr != NULL)
    {
      /* the heap step of a bitmap heap scan got its page back from the lookup. The row is a copy, and a block that
       * keeps no page evaluates the filter below, which may wait, with no page held */
      pgbuf_ordered_unfix (thread_p, &isidp->scan_cache.page_watcher);
    }

  /* evaluate the predicates to see if the object qualifies */
  ev_res = eval_data_filter (thread_p, isidp->curr_oidp, &recdes, &isidp->scan_cache, data_filter);

  // no key filter evaluation is required here.

  ev_res = update_logical_result (thread_p, ev_res, (int *) &scan_id->qualification);
  if (ev_res == V_ERROR)
    {
      return S_ERROR;
    }
  else if (ev_res != V_TRUE)
    {
      return S_DOESNT_EXIST;
    }

  if (scan_id->mvcc_select_lock_needed)
    {
      UPDDEL_MVCC_COND_REEVAL upd_reev;
      MVCC_SCAN_REEV_DATA mvcc_sel_reev_data;
      MVCC_REEV_DATA mvcc_reev_data;

      upd_reev.init (*scan_id);
      mvcc_sel_reev_data.set_filters (upd_reev);
      mvcc_sel_reev_data.qualification = &scan_id->qualification;
      mvcc_reev_data.set_scan_reevaluation (mvcc_sel_reev_data);

      sp_scan = locator_lock_and_get_object_with_evaluation (thread_p, isidp->curr_oidp, NULL, &recdes,
							     &isidp->scan_cache, scan_id->fixed, NULL_CHN,
							     &mvcc_reev_data, LOG_WARNING_IF_DELETED,
							     scan_id->lock_ends_with_statement, true,
							     HEAP_RECDES_DONT_CONSUME_RAW_BYTES);
      if (sp_scan == S_SUCCESS)
	{
	  switch (mvcc_reev_data.filter_result)
	    {
	    case V_ERROR:
	      return S_ERROR;
	    case V_FALSE:
	      return S_DOESNT_EXIST;
	    default:
	      break;
	    }
	  if (scan_reread_locked_pred_values (thread_p, scan_id, &isidp->scan_pred, &isidp->pred_attrs, &isidp->cls_oid,
					      isidp->curr_oidp, &recdes) != NO_ERROR)
	    {
	      return S_ERROR;
	    }
	}
    }

  if (sp_scan == S_DOESNT_EXIST || er_errid () == ER_HEAP_UNKNOWN_OBJECT)
    {
      er_clear ();
      if (SCAN_IS_INDEX_COVERED (isidp))
	{
	  /* goto the next tuple */
	  if (!isidp->multi_range_opt.use)
	    {
	      if (qfile_scan_list_next (thread_p, isidp->indx_cov.lsid, &tplrec, PEEK) != S_SUCCESS)
		{
		  return S_ERROR;
		}
	    }
	}

      return S_DOESNT_EXIST;	/* not qualified, continue to the next tuple */
    }

  if (sp_scan != S_SUCCESS && sp_scan != S_SNAPSHOT_NOT_SATISFIED)
    {
      /* check end of scan */
      if (sp_scan == S_END)
	{
	  assert (false);	/* is impossible case */
	  return S_END;
	}

      indx_infop = isidp->indx_info;
      btid = &indx_infop->btid;
      indx_name_p = NULL;
      class_name_p = NULL;

      /* check scan error */
      if (er_errid () == NO_ERROR)
	{
	  (void) heap_get_indexinfo_of_btid (thread_p, &isidp->cls_oid, btid, NULL, NULL, NULL, NULL, &indx_name_p,
					     NULL);

	  if (heap_get_class_name (thread_p, &isidp->cls_oid, &class_name_p) != NO_ERROR)
	    {
	      /* ignore */
	      er_clear ();
	    }

	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LC_INCONSISTENT_BTREE_ENTRY_TYPE2, 11,
		  (indx_name_p) ? indx_name_p : "*UNKNOWN-INDEX*", (class_name_p) ? class_name_p : "*UNKNOWN-CLASS*",
		  isidp->cls_oid.volid, isidp->cls_oid.pageid, isidp->cls_oid.slotid, isidp->curr_oidp->volid,
		  isidp->curr_oidp->pageid, isidp->curr_oidp->slotid, btid->vfid.volid, btid->vfid.fileid,
		  btid->root_pageid);

	  if (class_name_p)
	    {
	      free_and_init (class_name_p);
	    }

	  if (indx_name_p)
	    {
	      free_and_init (indx_name_p);
	    }
	}

      return S_ERROR;
    }
  assert (OID_EQ (&isidp->cls_oid, &isidp->scan_cache.node.class_oid));
  if (!scan_id->mvcc_select_lock_needed && isidp->scan_cache.mvcc_disabled_class)
    {
      /* Data filter passed. If object should be locked and is not locked yet, lock it. */
      LOCK lock = NULL_LOCK;
      int tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
      TRAN_ISOLATION tran_isolation = logtb_find_isolation (tran_index);

      if (scan_id->scan_op_type == S_DELETE || scan_id->scan_op_type == S_UPDATE)
	{
	  lock = X_LOCK;
	}
      else if (oid_is_serial (&isidp->cls_oid))
	{
	  /* S_SELECT is currently handled only for serial, but may be extended to the other non-MVCC classes if
	   * needed */
	  lock = S_LOCK;
	}

      if (lock != NULL_LOCK)
	{
	  if (tran_isolation == TRAN_READ_COMMITTED && lock == S_LOCK)
	    {
	      if (lock_hold_object_instant (thread_p, isidp->curr_oidp, &isidp->cls_oid, lock) == LK_GRANTED)
		{
		  lock = NULL_LOCK;
		}
	    }
	  else
	    {
	      if (lock_object (thread_p, isidp->curr_oidp, &isidp->cls_oid, lock, LK_COND_LOCK) == LK_GRANTED)
		{
		  /* successfully locked */
		  lock = NULL_LOCK;
		}
	    }
	}

      if (lock != NULL_LOCK)
	{
	  if (isidp->scan_cache.page_watcher.pgptr != NULL)
	    {
	      pgbuf_ordered_unfix (thread_p, &isidp->scan_cache.page_watcher);
	    }

	  if (lock_object (thread_p, isidp->curr_oidp, &isidp->cls_oid, lock, LK_UNCOND_LOCK) != LK_GRANTED)
	    {
	      return S_ERROR;
	    }

	  if (!heap_does_exist (thread_p, NULL, isidp->curr_oidp))
	    {
	      /* not qualified, continue to the next tuple */
	      lock_unlock_object_donot_move_to_non2pl (thread_p, isidp->curr_oidp, &isidp->cls_oid, lock);
	      return S_DOESNT_EXIST;
	    }

	  if (tran_isolation == TRAN_READ_COMMITTED && lock == S_LOCK)
	    {
	      /* release acquired lock in RC */
	      lock_unlock_object_donot_move_to_non2pl (thread_p, isidp->curr_oidp, &isidp->cls_oid, lock);
	    }
	}
    }

  if (isidp->rest_regu_list)
    {
      /* read the rest of the values from the heap into the attribute cache */
      if (heap_attrinfo_read_dbvalues (thread_p, isidp->curr_oidp, &recdes, isidp->rest_attrs.attr_cache) != NO_ERROR)
	{
	  return S_ERROR;
	}

      /* fetch the rest of the values from the object instance */
      if (scan_id->val_list)
	{
	  if (fetch_val_list (thread_p, isidp->rest_regu_list, scan_id->vd, &isidp->cls_oid, isidp->curr_oidp, NULL,
			      PEEK) != NO_ERROR)
	    {
	      return S_ERROR;
	    }
	}
    }

  return S_SUCCESS;
}

/*
 * scan_next_index_key_info_scan () - Scans each key in index and obtains
 *				      information about that key.
 *
 * return	 : Scan code.
 * thread_p (in) : Thread entry.
 * scan_id (in)  : Scan data.
 */
static SCAN_CODE
scan_next_index_key_info_scan (THREAD_ENTRY * thread_p, SCAN_ID * scan_id)
{
  INDX_SCAN_ID *isidp = NULL;
  FILTER_INFO data_filter;
  SCAN_CODE sp_scan;
  DB_LOGICAL ev_res;

  isidp = &scan_id->s.isid;

  data_filter =
  {
  &isidp->scan_pred, NULL, NULL, NULL, scan_id->val_list, scan_id->vd, &isidp->cls_oid, NULL, NULL, NULL, 0, -1};

  while (true)
    {
      sp_scan =
	btree_get_next_key_info (thread_p, &isidp->indx_info->btid, &isidp->bt_scan, 1, &isidp->cls_oid,
				 isidp, isidp->key_info_values);
      if (sp_scan != S_SUCCESS)
	{
	  return (sp_scan == S_END) ? S_END : S_ERROR;
	}

      ev_res = eval_data_filter (thread_p, NULL, NULL, NULL, &data_filter);
      if (ev_res == V_ERROR)
	{
	  return S_ERROR;
	}
      else if (ev_res != V_TRUE)
	{
	  /* V_FALSE || V_UNKNOWN */
	  continue;
	}

      if (isidp->key_info_regu_list != NULL && scan_id->val_list != NULL)
	{
	  if (fetch_val_list (thread_p, isidp->key_info_regu_list, scan_id->vd, &isidp->cls_oid, NULL, NULL, PEEK) !=
	      NO_ERROR)
	    {
	      return S_ERROR;
	    }
	}

      return S_SUCCESS;
    }
}

/*
 * scan_next_index_node_info_scan () - Scans for nodes in b-tree and obtains
 *				       information about the nodes.
 *
 * return	 : Scan code.
 * thread_p (in) : Thread entry.
 * scan_id (in)	 : Scan data.
 */
static SCAN_CODE
scan_next_index_node_info_scan (THREAD_ENTRY * thread_p, SCAN_ID * scan_id)
{
  INDEX_NODE_SCAN_ID *insidp = NULL;
  FILTER_INFO data_filter;
  SCAN_CODE sp_scan;
  DB_LOGICAL ev_res;

  insidp = &scan_id->s.insid;

  data_filter =
  {
  &insidp->scan_pred, NULL, NULL, NULL, scan_id->val_list, scan_id->vd, NULL, NULL, NULL, NULL, 0, -1};

  while (true)
    {
      sp_scan = btree_get_next_node_info (thread_p, &insidp->indx_info->btid, &insidp->btns, insidp->node_info_values);
      if (sp_scan != S_SUCCESS)
	{
	  return (sp_scan == S_END) ? S_END : S_ERROR;
	}

      ev_res = eval_data_filter (thread_p, NULL, NULL, NULL, &data_filter);
      if (ev_res == V_ERROR)
	{
	  return S_ERROR;
	}
      else if (ev_res != V_TRUE)
	{
	  /* V_FALSE || V_UNKNOWN */
	  continue;
	}

      if (insidp->node_info_regu_list != NULL && scan_id->val_list != NULL)
	{
	  if (fetch_val_list (thread_p, insidp->node_info_regu_list, scan_id->vd, NULL, NULL, NULL, PEEK) != NO_ERROR)
	    {
	      return S_ERROR;
	    }
	}

      return S_SUCCESS;
    }
}

/*
 * scan_next_list_scan () - The scan is moved to the next list scan item.
 *   return: SCAN_CODE (S_SUCCESS, S_END, S_ERROR)
 *   scan_id(in/out): Scan identifier
 *
 * Note: If there are no more scan items, S_END is returned. If an error occurs, S_ERROR is returned.
 */
static SCAN_CODE
scan_next_list_scan (THREAD_ENTRY * thread_p, SCAN_ID * scan_id)
{
  LLIST_SCAN_ID *llsidp;
  SCAN_CODE qp_scan;
  DB_LOGICAL ev_res;
  QFILE_TUPLE_RECORD tplrec = QFILE_TUPLE_RECORD_INITIALIZER;

  llsidp = &scan_id->s.llsid;

  while ((qp_scan = qfile_scan_list_next (thread_p, &llsidp->lsid, &tplrec, PEEK)) == S_SUCCESS)
    {

      /* fetch the values for the predicate from the tuple */
      if (scan_id->val_list)
	{
	  if (fetch_val_list (thread_p, llsidp->scan_pred.regu_list, scan_id->vd, NULL, NULL, &tplrec, PEEK) !=
	      NO_ERROR)
	    {
	      return S_ERROR;
	    }
	}

      scan_id->scan_stats.read_rows++;

      /* evaluate the predicate to see if the tuple qualifies */
      ev_res = V_TRUE;
      if (llsidp->scan_pred.pr_eval_fnc && llsidp->scan_pred.pred_expr)
	{
	  ev_res = (*llsidp->scan_pred.pr_eval_fnc) (thread_p, llsidp->scan_pred.pred_expr, scan_id->vd, NULL);
	  if (ev_res == V_ERROR)
	    {
	      return S_ERROR;
	    }
	}

      if (scan_id->qualification == QPROC_QUALIFIED)
	{
	  if (ev_res != V_TRUE)	/* V_FALSE || V_UNKNOWN */
	    {
	      continue;		/* not qualified, continue to the next tuple */
	    }
	}
      else if (scan_id->qualification == QPROC_NOT_QUALIFIED)
	{
	  if (ev_res != V_FALSE)	/* V_TRUE || V_UNKNOWN */
	    {
	      continue;		/* qualified, continue to the next tuple */
	    }
	}
      else if (scan_id->qualification == QPROC_QUALIFIED_OR_NOT)
	{
	  if (ev_res == V_TRUE)
	    {
	      scan_id->qualification = QPROC_QUALIFIED;
	    }
	  else if (ev_res == V_FALSE)
	    {
	      scan_id->qualification = QPROC_NOT_QUALIFIED;
	    }
	  else			/* V_UNKNOWN */
	    {
	      /* nop */
	      ;
	    }
	}
      else
	{			/* invalid value; the same as QPROC_QUALIFIED */
	  if (ev_res != V_TRUE)	/* V_FALSE || V_UNKNOWN */
	    {
	      continue;		/* not qualified, continue to the next tuple */
	    }
	}

      scan_id->scan_stats.qualified_rows++;

      /* fetch the rest of the values from the tuple */
      if (scan_id->val_list)
	{
	  if (fetch_val_list (thread_p, llsidp->rest_regu_list, scan_id->vd, NULL, NULL, &tplrec, PEEK) != NO_ERROR)
	    {
	      return S_ERROR;
	    }
	}

      if (llsidp->tplrecp)
	{
	  qfile_slot_set_tuple_ptr_and_layout (llsidp->tplrecp, tplrec.tpl, tplrec.size, tplrec.type_list);	/* output record: carry the binding too */
	}

      return S_SUCCESS;
    }

  return qp_scan;
}

/*
 * scan_next_value_scan () - The scan is moved to the next value scan item.
 *   return: SCAN_CODE (S_SUCCESS, S_END, S_ERROR)
 *   scan_id(in/out): Scan identifier
 *
 * Note: If there are no more scan items, S_END is returned. If an error occurs, S_ERROR is returned.
 */
static SCAN_CODE
scan_next_value_scan (THREAD_ENTRY * thread_p, SCAN_ID * scan_id)
{
  REGU_VALUES_SCAN_ID *rvsidp;
  regu_variable_list_node *list_node;
  REGU_VALUE_LIST *regu_value_list;
  int i;

  rvsidp = &scan_id->s.rvsid;
  if (scan_id->position == S_BEFORE)
    {
      scan_id->position = S_ON;
    }
  else if (scan_id->position == S_ON)
    {
      for (i = 0, list_node = rvsidp->regu_list; list_node; ++i, list_node = list_node->next)
	{
	  regu_value_list = list_node->value.value.reguval_list;
	  if (regu_value_list == NULL)
	    {
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_INVALID_CRSPOS, 0);
	      return S_ERROR;
	    }

	  assert (regu_value_list->current_value != NULL);

	  regu_value_list->current_value = regu_value_list->current_value->next;

	  if (regu_value_list->current_value == NULL)
	    {
	      scan_id->position = S_AFTER;

	      if (i == 0)
		{
		  return S_END;
		}
	      else
		{
		  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_INVALID_CRSPOS, 0);
		  return S_ERROR;
		}
	    }
	}
    }
  else if (scan_id->position == S_AFTER)
    {
      return S_END;
    }
  else
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_UNKNOWN_CRSPOS, 0);
      return S_ERROR;
    }

  return S_SUCCESS;
}

/*
 * scan_next_showstmt_scan () - The scan is moved to the next value scan item.
 *   return: SCAN_CODE (S_SUCCESS, S_END, S_ERROR)
 *   scan_id(in/out): Scan identifier
 *
 * Note: If there are no more scan items, S_END is returned. If an error occurs, S_ERROR is returned.
 */
static SCAN_CODE
scan_next_showstmt_scan (THREAD_ENTRY * thread_p, SCAN_ID * scan_id)
{
  SHOWSTMT_SCAN_ID *stsidp;
  SCAN_CODE qp_scan;
  DB_LOGICAL ev_res;

  stsidp = &scan_id->s.stsid;

  if (scan_id->position == S_BEFORE)
    {
      scan_id->position = S_ON;
    }

  if (scan_id->position == S_ON)
    {
      while ((qp_scan = showstmt_next_scan (thread_p, scan_id)) == S_SUCCESS)
	{
	  /* evaluate the predicate to see if the tuple qualifies */
	  ev_res = V_TRUE;
	  if (stsidp->scan_pred.pr_eval_fnc && stsidp->scan_pred.pred_expr)
	    {
	      ev_res = (*stsidp->scan_pred.pr_eval_fnc) (thread_p, stsidp->scan_pred.pred_expr, scan_id->vd, NULL);
	      if (ev_res == V_ERROR)
		{
		  return S_ERROR;
		}
	    }

	  if (scan_id->qualification == QPROC_QUALIFIED)
	    {
	      if (ev_res != V_TRUE)	/* V_FALSE || V_UNKNOWN */
		{
		  continue;	/* not qualified, continue to the next tuple */
		}
	    }
	  else if (scan_id->qualification == QPROC_NOT_QUALIFIED)
	    {
	      if (ev_res != V_FALSE)	/* V_TRUE || V_UNKNOWN */
		{
		  continue;	/* qualified, continue to the next tuple */
		}
	    }
	  else if (scan_id->qualification == QPROC_QUALIFIED_OR_NOT)
	    {
	      if (ev_res == V_TRUE)
		{
		  scan_id->qualification = QPROC_QUALIFIED;
		}
	      else if (ev_res == V_FALSE)
		{
		  scan_id->qualification = QPROC_NOT_QUALIFIED;
		}
	      else		/* V_UNKNOWN */
		{
		  /* nop */
		  ;
		}
	    }
	  else
	    {			/* invalid value; the same as QPROC_QUALIFIED */
	      if (ev_res != V_TRUE)	/* V_FALSE || V_UNKNOWN */
		{
		  continue;	/* not qualified, continue to the next tuple */
		}
	    }

	  return S_SUCCESS;
	}

    }
  else if (scan_id->position == S_AFTER)
    {
      return S_END;
    }
  else
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_UNKNOWN_CRSPOS, 0);
      return S_ERROR;
    }

  return qp_scan;
}

/*
 * scan_next_set_scan () - The scan is moved to the next set scan item.
 *   return: SCAN_CODE (S_SUCCESS, S_END, S_ERROR)
 *   scan_id(in/out): Scan identifier
 *
 * Note: If there are no more scan items, S_END is returned. If an error occurs, S_ERROR is returned.
 */
static SCAN_CODE
scan_next_set_scan (THREAD_ENTRY * thread_p, SCAN_ID * scan_id)
{
  SET_SCAN_ID *ssidp;
  SCAN_CODE qp_scan;
  DB_LOGICAL ev_res;
  REGU_VARIABLE *func;
  regu_variable_list_node *ptr;
  int size;

  ssidp = &scan_id->s.ssid;

  /* if we are in the before position, fetch the set */
  if (scan_id->position == S_BEFORE)
    {
      func = ssidp->set_ptr;
      if (func->type == TYPE_FUNC && func->value.funcp->ftype == F_SEQUENCE)
	{
	  size = 0;
	  for (ptr = func->value.funcp->operand; ptr; ptr = ptr->next)
	    {
	      size++;
	    }
	  ssidp->operand = func->value.funcp->operand;
	  ssidp->set_card = size;
	}
      else
	{
	  pr_clear_value (&ssidp->set);
	  if (fetch_copy_dbval (thread_p, ssidp->set_ptr, scan_id->vd, NULL, NULL, NULL, &ssidp->set) != NO_ERROR)
	    {
	      return S_ERROR;
	    }
	}
    }

  /* evaluate set expression and put resultant set in DB_VALUE */
  while ((qp_scan = qproc_next_set_scan (thread_p, scan_id)) == S_SUCCESS)
    {
      assert (scan_id->val_list != NULL);
      assert (scan_id->val_list->val_cnt == 1);

      ev_res = V_TRUE;
      if (ssidp->scan_pred.pr_eval_fnc && ssidp->scan_pred.pred_expr)
	{
	  ev_res = (*ssidp->scan_pred.pr_eval_fnc) (thread_p, ssidp->scan_pred.pred_expr, scan_id->vd, NULL);
	  if (ev_res == V_ERROR)
	    {
	      return S_ERROR;
	    }
	}

      if (scan_id->qualification == QPROC_QUALIFIED)
	{
	  if (ev_res != V_TRUE)	/* V_FALSE || V_UNKNOWN */
	    {
	      continue;		/* not qualified, continue to the next tuple */
	    }
	}
      else if (scan_id->qualification == QPROC_NOT_QUALIFIED)
	{
	  if (ev_res != V_FALSE)	/* V_TRUE || V_UNKNOWN */
	    {
	      continue;		/* qualified, continue to the next tuple */
	    }
	}
      else if (scan_id->qualification == QPROC_QUALIFIED_OR_NOT)
	{
	  if (ev_res == V_TRUE)
	    {
	      scan_id->qualification = QPROC_QUALIFIED;
	    }
	  else if (ev_res == V_FALSE)
	    {
	      scan_id->qualification = QPROC_NOT_QUALIFIED;
	    }
	  else			/* V_UNKNOWN */
	    {
	      /* nop */
	      ;
	    }
	}
      else
	{			/* invalid value; the same as QPROC_QUALIFIED */
	  if (ev_res != V_TRUE)	/* V_FALSE || V_UNKNOWN */
	    {
	      continue;		/* not qualified, continue to the next tuple */
	    }
	}

      return S_SUCCESS;
    }				/* while ((qp_scan = ) == S_SUCCESS) */

  return qp_scan;
}

/*
 * scan_next_json_table_scan () - The scan is moved to the next json_table scan item.
 *   return: SCAN_CODE (S_SUCCESS, S_END, S_ERROR)
 *   scan_id(in/out): Scan identifier
 *
 * Note: If there are no more scan items, S_END is returned. If an error occurs, S_ERROR is returned.
 */
static SCAN_CODE
scan_next_json_table_scan (THREAD_ENTRY * thread_p, SCAN_ID * scan_id)
{
  int error_code = NO_ERROR;
  SCAN_CODE sc;

  // the status of the scan will be put in scan_id->status
  error_code = scan_id->s.jtid.next_scan (thread_p, *scan_id, sc);
  if (error_code != NO_ERROR)
    {
      ASSERT_ERROR ();
      return S_ERROR;
    }

  return sc;
}

/*
 * scan_next_method_scan () - The scan is moved to the next method scan item.
 *   return: SCAN_CODE (S_SUCCESS, S_END, S_ERROR)
 *   scan_id(in/out): Scan identifier
 *
 * Note: If there are no more scan items, S_END is returned. If an error occurs, S_ERROR is returned.
 */
static SCAN_CODE
scan_next_method_scan (THREAD_ENTRY * thread_p, SCAN_ID * scan_id)
{
  SCAN_CODE qp_scan;
  val_list_node vl;
  QPROC_DB_VALUE_LIST src_valp;
  QPROC_DB_VALUE_LIST dest_valp;

  /* execute method scan */
  qp_scan = scan_id->s.msid.next_scan (vl);
  if (qp_scan == S_SUCCESS)
    {
      /* copy the result into the value list of the scan ID */
      for (src_valp = vl.valp, dest_valp = scan_id->val_list->valp; src_valp && dest_valp;
	   src_valp = src_valp->next, dest_valp = dest_valp->next)
	{
	  if (DB_IS_NULL (src_valp->val))
	    {
	      pr_clear_value (dest_valp->val);
	    }
	  else if (DB_VALUE_DOMAIN_TYPE (src_valp->val) != DB_VALUE_DOMAIN_TYPE (dest_valp->val))
	    {
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_INVALID_DATATYPE, 0);
	      qp_scan = S_ERROR;
	      break;
	    }
	  else if (!qdata_copy_db_value (dest_valp->val, src_valp->val))
	    {
	      qp_scan = S_ERROR;
	      break;
	    }

	  pr_clear_value (src_valp->val);
	}
    }
  else if (qp_scan == S_END)
    {
      scan_id->position = S_AFTER;
    }

  /* clear */
  for (src_valp = vl.valp; src_valp; src_valp = src_valp->next)
    {
      pr_clear_value (src_valp->val);
      db_private_free_and_init (thread_p, src_valp->val);
    }

  return qp_scan;
}

/*
 * scan_next_dblink_scan () - The scan is moved to the next dblink scan item.
 *   return: SCAN_CODE (S_SUCCESS, S_END, S_ERROR)
 *   scan_id(in/out): Scan identifier
 *
 * Note: If there are no more scan items, S_END is returned. If an error occurs, S_ERROR is returned.
 */
static SCAN_CODE
scan_next_dblink_scan (THREAD_ENTRY * thread_p, SCAN_ID * scan_id)
{
  DBLINK_SCAN_ID *vaidp;
  SCAN_CODE qp_scan;
  DB_LOGICAL ev_res;
  QFILE_TUPLE_RECORD tplrec = QFILE_TUPLE_RECORD_INITIALIZER;

  vaidp = &scan_id->s.dblid;

  /* execute dblink scan */

  while ((qp_scan = dblink_scan_next (&vaidp->scan_info, scan_id->val_list)) == S_SUCCESS)
    {
      /* evaluate the predicate to see if the tuple qualifies */
      ev_res = V_TRUE;
      if (vaidp->scan_pred.pr_eval_fnc && vaidp->scan_pred.pred_expr)
	{
	  ev_res = (*vaidp->scan_pred.pr_eval_fnc) (thread_p, vaidp->scan_pred.pred_expr, scan_id->vd, NULL);
	  if (ev_res == V_ERROR)
	    {
	      return S_ERROR;
	    }
	}

      if (scan_id->qualification == QPROC_QUALIFIED)
	{
	  if (ev_res != V_TRUE)	/* V_FALSE || V_UNKNOWN */
	    {
	      continue;		/* not qualified, continue to the next tuple */
	    }
	}
      else if (scan_id->qualification == QPROC_NOT_QUALIFIED)
	{
	  if (ev_res != V_FALSE)	/* V_TRUE || V_UNKNOWN */
	    {
	      continue;		/* qualified, continue to the next tuple */
	    }
	}
      else if (scan_id->qualification == QPROC_QUALIFIED_OR_NOT)
	{
	  if (ev_res == V_TRUE)
	    {
	      scan_id->qualification = QPROC_QUALIFIED;
	    }
	  else if (ev_res == V_FALSE)
	    {
	      scan_id->qualification = QPROC_NOT_QUALIFIED;
	    }
	  else			/* V_UNKNOWN */
	    {
	      /* nop */
	      ;
	    }
	}
      else
	{			/* invalid value; the same as QPROC_QUALIFIED */
	  if (ev_res != V_TRUE)	/* V_FALSE || V_UNKNOWN */
	    {
	      continue;		/* not qualified, continue to the next tuple */
	    }
	}

      return S_SUCCESS;
    }

  /* scan error or end of scan */
  if (qp_scan == S_END)
    {
      scan_id->position = S_AFTER;
      return S_END;
    }
  else
    {
      return S_ERROR;
    }
}

/*
 * scan_handle_single_scan () -
 *   return: SCAN_CODE (S_SUCCESS, S_END, S_ERROR)
 *   scan_id(in/out): Scan identifier
 *
 * Note: This second order function applies the given next-scan function,
 * then enforces the single_fetch , null_fetch semantics.
 * Note that when "single_fetch", "null_fetch" is asserted, at least one
 * qualified scan item, the NULL row, is returned.
 */
static SCAN_CODE
scan_handle_single_scan (THREAD_ENTRY * thread_p, SCAN_ID * s_id, QP_SCAN_FUNC next_scan)
{
  SCAN_CODE result = S_ERROR;

  if (s_id->scan_immediately_stop == true)
    {
      result = S_END;
      goto end;
    }

  switch (s_id->single_fetch)
    {
    case QPROC_NO_SINGLE_INNER:
      result = (*next_scan) (thread_p, s_id);

      if (result == S_ERROR)
	{
	  goto exit_on_error;
	}
      break;

    case QPROC_SINGLE_OUTER:
      /* already returned a row? */
      /* if scan works in a single_fetch mode and first qualified scan item has already been fetched, return
       * end_of_scan. */
      if (s_id->single_fetched)
	{
	  result = S_END;
	}
      else
	/* if it is known that scan has no qualified items, return the NULL row, without searching. */
      if (s_id->join_dbval && DB_IS_NULL (s_id->join_dbval))
	{
	  qdata_set_value_list_to_null (s_id->val_list);
	  s_id->single_fetched = true;
	  result = S_SUCCESS;
	}
      else
	{
	  result = (*next_scan) (thread_p, s_id);

	  if (result == S_ERROR)
	    {
	      goto exit_on_error;
	    }

	  if (result == S_END)
	    {
	      if (s_id->type == S_INDX_SCAN && s_id->s.isid.nl_deferred)
		{
		  return S_END;
		}
	      qdata_set_value_list_to_null (s_id->val_list);
	      result = S_SUCCESS;
	    }

	  s_id->single_fetched = true;
	}
      break;

    case QPROC_SINGLE_INNER:	/* NL SEMI/ANTI JOIN inner: fetch at most one qualifying row (first-match) */
      /* already returned a row? */
      /* if scan works in a single_fetch mode and first qualified scan item has already been fetched, return
       * end_of_scan. */
      if (s_id->single_fetched)
	{
	  result = S_END;
	}
      /* if it is known that scan has no qualified items, return the NULL row, without searching. */
      else if (s_id->join_dbval && DB_IS_NULL (s_id->join_dbval))
	{
	  result = S_END;
	}
      else
	{
	  result = (*next_scan) (thread_p, s_id);

	  if (result == S_ERROR)
	    {
	      goto exit_on_error;
	    }

	  if (result == S_SUCCESS)
	    {
	      s_id->single_fetched = true;
	    }
	}
      break;

    case QPROC_NO_SINGLE_OUTER:
      /* already returned a NULL row? if scan works in a left outer join mode and a NULL row has already fetched,
       * return end_of_scan. */
      if (s_id->null_fetched)
	{
	  result = S_END;
	}
      else
	{
	  result = (*next_scan) (thread_p, s_id);

	  if (result == S_ERROR)
	    {
	      goto exit_on_error;
	    }

	  if (result == S_END)
	    {
	      if (s_id->type == S_INDX_SCAN && s_id->s.isid.nl_deferred)
		{
		  return S_END;
		}
	      if (!s_id->single_fetched)
		{
		  /* no qualified items, return a NULL row */
		  qdata_set_value_list_to_null (s_id->val_list);
		  s_id->null_fetched = true;
		  result = S_SUCCESS;
		}
	    }

	  if (result == S_SUCCESS)
	    {
	      s_id->single_fetched = true;
	    }
	}
      break;
    }

end:
  /* maintain what is apparently supposed to be an invariant-- S_END implies position is "after" the scan */
  if (result == S_END)
    {
      if (s_id->type == S_INDX_SCAN && s_id->s.isid.nl_deferred)
	{
	  return S_END;
	}
      /* a fixed heap scan that stopped at its first match still holds its page: release it before the outer scans
       * of the chain move. So does a list scan that stopped at its first match: the list of a correlated derived
       * table is destroyed when the outer row ends (qexec_clear_all_lists ()) */
      if (s_id->type == S_HEAP_SCAN && s_id->s.hsid.scan_cache.page_watcher.pgptr != NULL)
	{
	  pgbuf_ordered_unfix (thread_p, &s_id->s.hsid.scan_cache.page_watcher);
	}
      else if (s_id->type == S_LIST_SCAN && s_id->s.llsid.lsid.curr_pgptr != NULL)
	{
	  qfile_end_scan_fix (thread_p, &s_id->s.llsid.lsid);
	}
      if (s_id->direction != S_BACKWARD)
	{
	  s_id->position = S_AFTER;
	}
      else
	{
	  s_id->position = S_BEFORE;
	}
    }

  return result;

exit_on_error:

  return S_ERROR;
}

/*
 * scan_batch_open () - open a page batch over a sequential heap scan
 *   return: the batch state: 1 active, 2 declined (the row path serves the scan)
 *   scan_id(in/out): the started heap scan
 *   spec(in): its access spec (the regu lists that map value-list slots to attributes)
 *   xasl(in): the consumer's block: a hash join's runtime filter on it is looked up by the
 *	       plan itself, as its last filter term, since the rows the batch keeps never pass the row loop's check
 *   agg_list(in): the aggregate list the consumer accumulates
 *   vd(in): the execution's value descriptor
 *   gby(in): a hash GROUP BY's mapping, or NULL
 *   proj(in): a projecting block's output list, its program settled for this execution, or NULL
 *
 * The consumer calls it once the scan is started (its attribute caches are up); the plan it
 * builds lives as long as the execution: scan_end_scan () parks it on the spec and the scan's
 * next open takes it back when it is built from the same inputs (SCAN_BATCH_KEEP).  The
 * compiled filter and the operand program are settled here, before any row, the way the row
 * path settles them on its first row, so the batch reads the forms this execution would use.
 */
int
scan_batch_open (THREAD_ENTRY * thread_p, SCAN_ID * scan_id, ACCESS_SPEC_TYPE * spec, XASL_NODE * xasl,
		 cubxasl::aggregate_list_node * agg_list, val_descr * vd, const EXPR_BATCH_GBY_MAP * gby,
		 const valptr_list_node * proj, const EXPR_BATCH_HBUILD_MAP * hbuild)
{
  return scan_batch_open_internal (thread_p, scan_id, spec, xasl, agg_list, vd, gby, proj, hbuild, false);
}

/* The heap scan's data filter compiled as its first row compiles it (eval_data_filter ()).  The row path compiles
 * the filter before the row reaches the block's programs (its projection, its aggregate operands), and they read
 * the values the filter computed (expr_prog_share_current ()): a page batch settles those programs before any row,
 * so it compiles the filter first, for the programs to be the ones the row path would run. */
void
scan_batch_settle_filter (THREAD_ENTRY * thread_p, SCAN_ID * scan_id)
{
  HEAP_SCAN_ID *hsidp;
  FILTER_INFO data_filter;

  if (scan_id == NULL || scan_id->type != S_HEAP_SCAN || scan_id->s.hsid.scan_pred.pred_expr == NULL)
    {
      return;
    }
  hsidp = &scan_id->s.hsid;
  data_filter =
  {
  &hsidp->scan_pred, &hsidp->pred_attrs, NULL, NULL, scan_id->val_list, scan_id->vd, &hsidp->cls_oid, NULL, NULL,
      NULL, 0, -1};
  eval_data_filter_ensure_prog (thread_p, &data_filter);
}

/* scan_batch_open (); cached_ok: a filter iterator opens the scan (scan_batch_open_filter (), _rows ()), whose rows
 * go on to the row loop: it fixes the page itself for each chunk, so the scan may read its pages in any mode.  xasl
 * brings the block's runtime filters (in.rtf_list) to either. */
static int
scan_batch_open_internal (THREAD_ENTRY * thread_p, SCAN_ID * scan_id, ACCESS_SPEC_TYPE * spec,
			  XASL_NODE * xasl, cubxasl::aggregate_list_node * agg_list, val_descr * vd,
			  const EXPR_BATCH_GBY_MAP * gby, const valptr_list_node * proj,
			  const EXPR_BATCH_HBUILD_MAP * hbuild, bool cached_ok)
{
  HEAP_SCAN_ID *hsidp = &scan_id->s.hsid;
  SCAN_BATCH_KEEP *keep = (spec != NULL) ? spec->batch_keep : NULL;
  EXPR_BATCH_INPUTS in;
  int err_before;
  bool reads_copy;

  if (hsidp->batch_state != 0)
    {
      return hsidp->batch_state;
    }
  hsidp->batch_state = 2;
  if (scan_id->type != S_HEAP_SCAN || scan_id->grouped || scan_id->direction != S_FORWARD
      || hsidp->recordinfo_regu_list != NULL)
    {
      hsidp->batch_why_not = "grouped, backward or record-info scan";
      return hsidp->batch_state;
    }
  if (!hsidp->scancache_inited)
    {
      hsidp->batch_why_not = "scan not started";
      return hsidp->batch_state;
    }
  /* a class without MVCC has no snapshot to judge its rows by: heap_page_collect_visible () relies on this refusal */
  if (scan_id->mvcc_select_lock_needed || scan_id->scan_op_type != S_SELECT || hsidp->scan_cache.mvcc_disabled_class)
    {
      hsidp->batch_why_not = "locking or non-SELECT scan";
      return hsidp->batch_state;
    }
  if (scan_id->single_fetch != QPROC_NO_SINGLE_INNER)
    {
      hsidp->batch_why_not = "single-fetch scan";
      return hsidp->batch_state;
    }
  if (scan_id->qualification != QPROC_QUALIFIED)
    {
      hsidp->batch_why_not = "non-qualifying scan";
      return hsidp->batch_state;
    }
  /* A consumer (an aggregate, a projection, a hash GROUP BY, a hash join's build) reads the chunk's rows where the
   * walk found them and hands some of them to the row path, so they must stay as they are until the chunk is done: a
   * fixed scan holds its page for it, and a cached scan reads a copy of the page (heap_page_collect_visible ()) that
   * stays as it is until the scan copies its next page, holding no latch -- a block that may start another statement
   * while a row is evaluated (qexec_execute_mainblock_internal (): a subquery, a catalog or serial read, or compiled
   * so) opens its scan so (qexec_is_cached_scan_eligible ()).  A parallel worker's scan takes both flags from the
   * leader's open.  A scan that is neither -- a cached one that could not allocate its copy reads in COPY mode -- lets
   * its page go between rows, and a consumer is not run on it.  Should a fixed scan's page still be let go and fixed
   * again under a chunk, expr_batch_run () hands that chunk back.  The filter iterators (cached_ok) copy the rows they
   * keep out of the page before those rows go out, so they are not held to it. */
  reads_copy = HEAP_SCAN_IS_LOCAL_CACHE_READ (&hsidp->scan_cache);
  if (!cached_ok && !scan_id->fixed && !reads_copy)
    {
      hsidp->batch_why_not = "scan lets its page go between rows";
      return hsidp->batch_state;
    }

  /* the filter's compiled form, now instead of on the first row */
  scan_batch_settle_filter (thread_p, scan_id);

  memset (&in, 0, sizeof (in));
  in.pred_attr_cache = hsidp->pred_attrs.attr_cache;
  in.rest_attr_cache = hsidp->rest_attrs.attr_cache;
  in.pred_has_regu_list = (hsidp->pred_attrs.attr_cache != NULL && hsidp->scan_pred.regu_list != NULL);
  in.spec = spec;
  in.has_filter = (hsidp->scan_pred.pred_expr != NULL);
  in.scan_pred_compiled = (in.has_filter && hsidp->scan_pred.pred_expr->scan_prog_state == 1)
    ? hsidp->scan_pred.pred_expr->scan_prog : NULL;
  in.agg_list = agg_list;
  in.gby = gby;
  in.hbuild = hbuild;
  in.proj = proj;
  in.pred_expr = hsidp->scan_pred.pred_expr;
  in.vd = vd;
  in.is_peeking = true;		/* the batch holds the page or its copy: its records are peeked whatever the scan's own
				 * mode */
  in.page_is_copy = reads_copy;
  in.scan_val_list = scan_id->val_list;
  in.xasl = xasl;
  in.rtf_list = (xasl != NULL && xasl->rtf_list != NULL && xasl->rtf_list->count > 0) ? xasl->rtf_list : NULL;
  if (in.rtf_list != NULL)
    {
      for (int i = 0; i < in.rtf_list->count; i++)
	{
	  in.rtf_list->entries[i].in_batch = false;
	}
    }

  if (keep != NULL && keep->plan != NULL)
    {
      if (scan_batch_keep_matches (keep, hsidp, &in, !cached_ok)
	  && expr_batch_plan_rebind_rtfs (keep->plan, in.rtf_list))
	{
	  hsidp->batch_plan = keep->plan;
	  hsidp->batch = keep->batch;
	  hsidp->batch_copy = keep->copy;
	  hsidp->batch_copy_cap = keep->copy_cap;
	  keep->plan = NULL;
	  keep->batch = NULL;
	  keep->copy = NULL;
	  keep->copy_cap = 0;
	  hsidp->batch->page_watcher = reads_copy ? NULL : &hsidp->scan_cache.page_watcher;
	  hsidp->batch_spec = spec;
	  VPID_SET_NULL (&hsidp->batch_vpid);
	  hsidp->batch_started = false;
	  hsidp->batch_rowmode = false;
	  hsidp->batch_state = 1;
	  return hsidp->batch_state;
	}
      scan_batch_keep_drop (thread_p, keep);
    }
  if (keep != NULL && keep->declined_why != NULL)
    {
      if (scan_batch_keep_matches (keep, hsidp, &in, !cached_ok))
	{
	  hsidp->batch_why_not = keep->declined_why;
	  return hsidp->batch_state;
	}
      keep->declined_why = NULL;
    }

  err_before = er_errid_if_has_error ();
  hsidp->batch_plan = expr_batch_plan_build (thread_p, &in, &hsidp->batch_why_not);
  if (hsidp->batch_plan == NULL)
    {
      if (in.rtf_list != NULL)
	{
	  for (int i = 0; i < in.rtf_list->count; i++)
	    {
	      in.rtf_list->entries[i].in_batch = false;
	    }
	}
      if (spec != NULL && er_errid_if_has_error () == err_before && hsidp->batch_why_not != NULL
	  && strstr (hsidp->batch_why_not, "memory") == NULL)
	{
	  keep = scan_batch_keep_for (thread_p, spec, keep);
	  if (keep != NULL)
	    {
	      scan_batch_keep_note (keep, hsidp, &in, !cached_ok);
	      keep->declined_why = hsidp->batch_why_not;
	    }
	}
      if (err_before == NO_ERROR && er_errid_if_has_error () != NO_ERROR)
	{
	  er_clear ();
	}
      return hsidp->batch_state;
    }
  hsidp->batch = (EXPR_BATCH *) db_private_alloc (thread_p, sizeof (EXPR_BATCH));
  if (hsidp->batch == NULL)
    {
      if (in.rtf_list != NULL)
	{
	  for (int i = 0; i < in.rtf_list->count; i++)
	    {
	      in.rtf_list->entries[i].in_batch = false;
	    }
	}
      expr_batch_plan_free (thread_p, hsidp->batch_plan);
      hsidp->batch_plan = NULL;
      hsidp->batch_why_not = "out of memory";
      if (err_before == NO_ERROR && er_errid_if_has_error () != NO_ERROR)
	{
	  er_clear ();
	}
      return hsidp->batch_state;
    }
  if (expr_batch_init (hsidp->batch_plan, hsidp->batch) != NO_ERROR)
    {
      if (in.rtf_list != NULL)
	{
	  for (int i = 0; i < in.rtf_list->count; i++)
	    {
	      in.rtf_list->entries[i].in_batch = false;
	    }
	}
      db_private_free_and_init (thread_p, hsidp->batch);
      expr_batch_plan_free (thread_p, hsidp->batch_plan);
      hsidp->batch_plan = NULL;
      hsidp->batch_why_not = "out of memory";
      if (err_before == NO_ERROR && er_errid_if_has_error () != NO_ERROR)
	{
	  er_clear ();
	}
      return hsidp->batch_state;
    }
  /* the chunks' rows point into the page this watcher holds (scan_batch_collect_chunk ()): a chunk under which the
   * page was let go and fixed again is handed back by expr_batch_run ().  A cached scan's rows point into the page's
   * copy, which no fix changes: no watcher to look at */
  hsidp->batch->page_watcher = reads_copy ? NULL : &hsidp->scan_cache.page_watcher;
  VPID_SET_NULL (&hsidp->batch_vpid);
  hsidp->batch_started = false;
  hsidp->batch_rowmode = false;
  hsidp->batch_state = 1;

  if (spec != NULL)
    {
      keep = scan_batch_keep_for (thread_p, spec, keep);
    }
  if (keep != NULL)
    {
      scan_batch_keep_note (keep, hsidp, &in, !cached_ok);
      hsidp->batch_spec = spec;
    }
  return hsidp->batch_state;
}

/* the spec's keep, made when it has none (no memory for it: NULL, the batch runs all the same and scan_end_scan ()
 * frees the plan as it would without a keep) */
static SCAN_BATCH_KEEP *
scan_batch_keep_for (THREAD_ENTRY * thread_p, ACCESS_SPEC_TYPE * spec, SCAN_BATCH_KEEP * keep)
{
  if (keep == NULL)
    {
      keep = (SCAN_BATCH_KEEP *) db_private_alloc (thread_p, sizeof (SCAN_BATCH_KEEP));
      if (keep == NULL)
	{
	  er_clear ();
	  return NULL;
	}
      memset (keep, 0, sizeof (*keep));
      spec->batch_keep = keep;
    }
  return keep;
}

/* what a plan, or a decline, was built from (scan_batch_keep_matches () compares the next open's with it) */
static void
scan_batch_keep_note (SCAN_BATCH_KEEP * keep, const HEAP_SCAN_ID * hsidp, const EXPR_BATCH_INPUTS * in,
		      bool for_consumer)
{
  COPY_OID (&keep->class_oid, &hsidp->cls_oid);
  keep->scan_prog = in->scan_pred_compiled;
  keep->pred_expr = hsidp->scan_pred.pred_expr;
  keep->agg_list = in->agg_list;
  keep->proj = in->proj;
  keep->proj_prog = (in->proj != NULL && in->proj->eval_prog_state == 1) ? in->proj->eval_prog : NULL;
  keep->has_gby = (in->gby != NULL);
  keep->gby_prog = (in->gby != NULL) ? in->gby->proj_prog : NULL;
  keep->gby_n_aggs = (in->gby != NULL) ? in->gby->n_aggs : 0;
  keep->gby_n_keys = (in->gby != NULL) ? in->gby->n_keys : 0;
  keep->has_hbuild = (in->hbuild != NULL);
  keep->hbuild_key_cnt = (in->hbuild != NULL) ? in->hbuild->key_cnt : 0;
  keep->for_consumer = for_consumer;
  keep->page_is_copy = in->page_is_copy;
  keep->pred_attr_cache = in->pred_attr_cache;
  keep->rest_attr_cache = in->rest_attr_cache;
  keep->vd = in->vd;
  keep->has_rtf = (in->rtf_list != NULL);
  keep->declined_why = NULL;
}

static bool
scan_batch_keep_matches (const SCAN_BATCH_KEEP * keep, const HEAP_SCAN_ID * hsidp, const EXPR_BATCH_INPUTS * in,
			 bool for_consumer)
{
  const void *cur_proj_prog = (in->proj != NULL && in->proj->eval_prog_state == 1) ? in->proj->eval_prog : NULL;
  return (OID_EQ (&keep->class_oid, &hsidp->cls_oid) && keep->scan_prog == in->scan_pred_compiled
	  && keep->pred_expr == in->pred_expr && keep->agg_list == in->agg_list && keep->proj == in->proj
	  && keep->proj_prog == cur_proj_prog && keep->has_gby == (in->gby != NULL)
	  && (in->gby == NULL
	      || (keep->gby_prog == in->gby->proj_prog && keep->gby_n_aggs == in->gby->n_aggs
		  && keep->gby_n_keys == in->gby->n_keys))
	  && keep->has_hbuild == (in->hbuild != NULL)
	  && (in->hbuild == NULL || keep->hbuild_key_cnt == in->hbuild->key_cnt)
	  && keep->for_consumer == for_consumer && keep->page_is_copy == in->page_is_copy
	  && keep->pred_attr_cache == in->pred_attr_cache && keep->rest_attr_cache == in->rest_attr_cache
	  && keep->vd == in->vd && !keep->has_rtf && in->rtf_list == NULL);
}

/* the keep's objects, not the keep: the next open fills it again */
static void
scan_batch_keep_drop (THREAD_ENTRY * thread_p, SCAN_BATCH_KEEP * keep)
{
  if (keep->batch != NULL)
    {
      expr_batch_final (keep->batch);
      db_private_free_and_init (thread_p, keep->batch);
    }
  db_private_free_and_init (thread_p, keep->copy);
  keep->copy_cap = 0;
  if (keep->plan != NULL)
    {
      expr_batch_plan_free (thread_p, keep->plan);
      keep->plan = NULL;
    }
  keep->declined_why = NULL;
}

/* scan_end_scan (): the plan, the chunk and the buffers go to the spec's keep with their per-scan state cleared --
 * the trace's counts were read before the scan ended (the parallel worker's expr_batch_dump (), the serial scan's
 * own scan_stats) -- or, without a keep to go to, are freed */
static void
scan_batch_park (THREAD_ENTRY * thread_p, HEAP_SCAN_ID * hsidp)
{
  SCAN_BATCH_KEEP *keep = (hsidp->batch_spec != NULL) ? hsidp->batch_spec->batch_keep : NULL;

  if (hsidp->batch_plan != NULL && thread_is_on_trace (thread_p))
    {
      /* the trace is written after the scan ends, when the plan is parked or freed: its shape stays on the scan for
       * the plan section (qdump_print_plan_detail_text ()) */
      expr_batch_plan_shape (hsidp->batch_plan, &hsidp->batch_shape);
    }
  if (keep != NULL && hsidp->batch_plan != NULL)
    {
      assert (keep->plan == NULL);
      expr_batch_plan_reset_scan (hsidp->batch_plan);
      expr_batch_reset (hsidp->batch);
      keep->plan = hsidp->batch_plan;
      keep->batch = hsidp->batch;
      keep->copy = hsidp->batch_copy;
      keep->copy_cap = hsidp->batch_copy_cap;
    }
  else
    {
      if (hsidp->batch != NULL)
	{
	  expr_batch_final (hsidp->batch);
	  db_private_free_and_init (thread_p, hsidp->batch);
	}
      db_private_free_and_init (thread_p, hsidp->batch_copy);
      if (hsidp->batch_plan != NULL)
	{
	  expr_batch_plan_free (thread_p, hsidp->batch_plan);
	}
    }
  hsidp->batch_plan = NULL;
  hsidp->batch = NULL;
  hsidp->batch_copy = NULL;
  hsidp->batch_copy_cap = 0;
  hsidp->batch_spec = NULL;
  hsidp->batch_rtf_xasl = NULL;
}

/*
 * scan_batch_keep_free () - the spec's kept plan, and what its scan still holds of the batch, for good
 *   spec(in/out): the access spec, at the end of the execution (qexec_clear_access_spec_list ())
 *
 * The scan ended before this (scan_end_scan () parked its plan), unless a teardown skipped it: what is still on
 * the scan goes too, so nothing of the batch outlives the execution.  On the thread that executed the clone (the
 * leader, a parallel worker for its own clone, the aptr task for its block): the plan's arrays are on its heap.
 */
void
scan_batch_keep_free (THREAD_ENTRY * thread_p, ACCESS_SPEC_TYPE * spec)
{
  if (spec->s_id.type == S_HEAP_SCAN || spec->s_id.type == S_HEAP_SCAN_RECORD_INFO)
    {
      HEAP_SCAN_ID *hsidp = &spec->s_id.s.hsid;

      if (hsidp->batch_plan != NULL || hsidp->batch != NULL || hsidp->batch_copy != NULL)
	{
	  hsidp->batch_spec = NULL;
	  scan_batch_park (thread_p, hsidp);
	  hsidp->batch_state = 0;
	}
    }
  if (spec->batch_keep != NULL)
    {
      scan_batch_keep_drop (thread_p, spec->batch_keep);
      db_private_free_and_init (thread_p, spec->batch_keep);
    }
}

/*
 * scan_batch_collect_chunk () - the next rows of the page the scan cache holds, into the batch
 *   return: S_SUCCESS (the batch holds a chunk -- full, or ended before a record the page does not answer for --
 *           and the page may have more), S_END (the batch holds the page's last rows, maybe none),
 *           S_DOESNT_FIT (nothing collected: the plan gave up, or the next record is one the page does not
 *           answer for -- the page is the row path's from the chunk's first slot, as a chunk the batch handed
 *           back), or S_ERROR
 *   scan_id(in/out): the heap scan
 *   vpid(in): the page, fixed in the scan cache's watcher (or fixed here)
 *   slot(in/out): the walk's position in the page, 0 before its first chunk
 *
 * heap_page_collect_visible (): the walk the row path makes over one page, slot by slot with
 * the same visibility decision, made a chunk (EXPR_BATCH_CHUNK_BYTES) at a time; the rows are peeked, so they
 * are valid while the page stays fixed, which the caller guarantees -- or, for a cached scan, until the scan
 * copies its next page: the rows point into the page's copy, and the page is let go once a row was collected.
 * A record whose visible version is elsewhere -- relocated, in overflow pages, or in the log for this snapshot --
 * or whose representation the plan does not decode ends the chunk before it, and the row path takes the page from
 * that record, so the rows keep the heap's order and such a record is read from the page under its latch, never
 * from the chunk's bytes.  A representation the plan does not decode yet is learned where the walk met it
 * (expr_batch_plan_learn_repr ()): when it reads as the plan's, the walk goes on through that record as a row.
 */
SCAN_CODE
scan_batch_collect_chunk (THREAD_ENTRY * thread_p, SCAN_ID * scan_id, const VPID * vpid, PGSLOTID * slot)
{
  HEAP_SCAN_ID *hsidp = &scan_id->s.hsid;
  EXPR_BATCH *batch = hsidp->batch;
  SCAN_CODE code;
  int rc;

  batch->n_rows = 0;
  batch->n_sel = 0;
  hsidp->batch_vpid = *vpid;
  hsidp->batch_off_page = false;
  if (expr_batch_plan_gave_up (hsidp->batch_plan))
    {
      /* the row path kept taking this scan's pages (expr_batch_plan_note_page ()): this one goes to it untried, and
       * the trace's last cause says so (the chunk loop sets it only for a chunk it ran) */
      hsidp->batch_why_not = expr_batch_fallback_why (hsidp->batch_plan);
      return S_DOESNT_FIT;
    }
  for (;;)
    {
      REPR_ID unknown_repid = NULL_REPRID;
      const REPR_ID *repids;
      int n_repids = 0;

      repids = expr_batch_plan_repids (hsidp->batch_plan, &n_repids);
      code =
	heap_page_collect_visible (thread_p, vpid, &hsidp->cls_oid, &hsidp->scan_cache, slot, batch->rows, batch->cap,
				   &batch->n_rows, repids, n_repids, &unknown_repid);
      if (code == S_ERROR)
	{
	  batch->n_rows = 0;
	  return S_ERROR;
	}
      if (unknown_repid == NULL_REPRID || code != S_DOESNT_FIT)
	{
	  /* with rows collected, their records are peeked from the page the scan holds, and learning reads the class
	   * record (heap_classrepr_get ()), whose ordered fix may let that page go and fix it again: the chunk goes
	   * out as it is, and the next call meets the record first, with nothing collected, and learns it then */
	  if (code == S_DOESNT_FIT)
	    {
	      /* nothing collected: the walk stopped at a record whose visible version is not on the page -- the
	       * heap's layout, not the plan's decline (scan_batch_note_page ()) */
	      hsidp->batch_off_page = true;
	      hsidp->batch_why_not = EXPR_BATCH_WHY_OFF_PAGE;
	    }
	  return code;
	}
      /* the walk stopped, nothing collected, at a record of a representation the plan has not met: learned now
       * when its columns and keys read as the plan's do, else remembered as one the row path keeps (no error either
       * way, but an interrupt the class record's fix met) */
      rc = expr_batch_plan_learn_repr (thread_p, hsidp->batch_plan, unknown_repid);
      if (rc == ER_INTERRUPTED)
	{
	  batch->n_rows = 0;
	  return S_ERROR;
	}
      if (rc != NO_ERROR)
	{
	  hsidp->batch_why_not = "unsupported record representation";
	  return code;
	}
      /* learned with nothing collected yet: the walk goes on from that record, now a row */
    }
}


/*
 * scan_batch_next_page () - the serial walk: step to the heap's next page
 *   return: S_SUCCESS (the page is held: hsidp->batch_vpid; its rows come by
 *           scan_batch_collect_chunk ()), S_END past the last page, S_ERROR
 *   scan_id(in/out): the heap scan
 *
 * A scan that follows the page links takes the pages in the order heap_next () takes them: the
 * header page first, then the chain (heap_vpid_next ()), the next page fixed before the held one
 * is released so that it cannot be deallocated in between (OLD_PAGE_PREVENT_DEALLOC, as
 * heap_next_internal ()).  A sector-based scan takes the pages of its page bitmap in file order:
 * the held page is released first, the next one is fixed with OLD_PAGE_MAYBE_DEALLOCATED and a
 * page deallocated since the bitmap is skipped (heap_page_list_fix_next ()).  Either way the page
 * stays fixed until the next step or the scan's end, whatever the scan's own fix mode -- but for a
 * cached scan, which lets it go once a chunk's rows are collected from the page's copy
 * (heap_page_collect_visible ()), so that its consumer may start another statement under a chunk;
 * the next step fixes it again to find its successor.
 */
SCAN_CODE
scan_batch_next_page (THREAD_ENTRY * thread_p, SCAN_ID * scan_id)
{
  HEAP_SCAN_ID *hsidp = &scan_id->s.hsid;
  HEAP_SCANCACHE *scan_cache = &hsidp->scan_cache;
  VPID vpid;
  int rc;

  if (hsidp->sector_order)
    {
      SCAN_CODE code;

      if (hsidp->batch_started && VPID_ISNULL (&hsidp->batch_vpid))
	{
	  /* past the last page already */
	  assert (scan_cache->page_watcher.pgptr == NULL);
	  scan_id->position = S_AFTER;
	  return S_END;
	}
      /* the next page comes from the page bitmap, not from the held page's link */
      code = scan_heap_next_listed_page (thread_p, hsidp, &vpid);
      if (code == S_ERROR)
	{
	  return S_ERROR;
	}
      hsidp->batch_started = true;
      if (code == S_END)
	{
	  OID_SET_NULL (&hsidp->curr_oid);
	  VPID_SET_NULL (&hsidp->batch_vpid);
	  scan_id->position = S_AFTER;
	  return S_END;
	}
      scan_id->position = S_ON;
      hsidp->batch_vpid = vpid;
      return S_SUCCESS;
    }

  if (!hsidp->batch_started)
    {
      vpid.volid = hsidp->hfid.vfid.volid;
      vpid.pageid = hsidp->hfid.hpgid;
      if (scan_cache->page_watcher.pgptr != NULL)
	{
	  pgbuf_ordered_unfix (thread_p, &scan_cache->page_watcher);
	}
      rc = pgbuf_ordered_fix (thread_p, &vpid, OLD_PAGE_PREVENT_DEALLOC, PGBUF_LATCH_READ, &scan_cache->page_watcher);
      if (rc != NO_ERROR)
	{
	  return S_ERROR;
	}
      hsidp->batch_started = true;
      scan_id->position = S_ON;	/* as the row path's first row does */
    }
  else if (VPID_ISNULL (&hsidp->batch_vpid))
    {
      /* past the last page already: the scan block ended; a second ask is the same answer */
      assert (scan_cache->page_watcher.pgptr == NULL);
      scan_id->position = S_AFTER;
      return S_END;
    }
  else
    {
      PGBUF_WATCHER old_page_watcher;

      if (scan_cache->page_watcher.pgptr == NULL)
	{
	  /* The page was let go: a previous-version walk released it (heap_get_visible_version_from_log ()), or
	   * its last rows were copied out and it was unfixed (scan_batch_iter_next (), scan_batch_rows_consume ()
	   * for a cached scan, or a cached scan's row path), or a cached scan collected its rows from the page's copy
	   * (heap_page_collect_visible ()).  A row this snapshot sees was on it, so vacuum cannot
	   * have deallocated it: it is fixed again only to find its successor, as the row path finds it from its
	   * last OID. */
	  rc = pgbuf_ordered_fix (thread_p, &hsidp->batch_vpid, OLD_PAGE_PREVENT_DEALLOC, PGBUF_LATCH_READ,
				  &scan_cache->page_watcher);
	  if (rc != NO_ERROR)
	    {
	      return S_ERROR;
	    }
	}
      PGBUF_INIT_WATCHER (&old_page_watcher, PGBUF_ORDERED_HEAP_NORMAL, &hsidp->hfid);
      if (heap_vpid_next (thread_p, &hsidp->hfid, scan_cache->page_watcher.pgptr, &vpid) != NO_ERROR)
	{
	  return S_ERROR;
	}
      if (VPID_ISNULL (&vpid))
	{
	  pgbuf_ordered_unfix (thread_p, &scan_cache->page_watcher);
	  OID_SET_NULL (&hsidp->curr_oid);
	  VPID_SET_NULL (&hsidp->batch_vpid);
	  /* the invariant scan_handle_single_scan () keeps for the row path: S_END means the scan
	   * is past its block, so qexec_next_scan_block_iterations () does not open it again */
	  scan_id->position = S_AFTER;
	  return S_END;
	}
      pgbuf_replace_watcher (thread_p, &scan_cache->page_watcher, &old_page_watcher);
      rc = pgbuf_ordered_fix (thread_p, &vpid, OLD_PAGE_PREVENT_DEALLOC, PGBUF_LATCH_READ, &scan_cache->page_watcher);
      pgbuf_ordered_unfix (thread_p, &old_page_watcher);
      if (rc != NO_ERROR)
	{
	  return S_ERROR;
	}
    }
  hsidp->batch_vpid = vpid;
  return S_SUCCESS;
}

/*
 * scan_batch_project_consume () - the projection node of a chunk chain (expr_batch.h)
 *   return: NO_ERROR, or the error the row path raises at that row
 *   node(in): its state is a SCAN_BATCH_PROJECT
 *   plan(in), batch(in): the chunk, its filter run (the selection is the rows it kept)
 *
 * For each row kept, in row order, what scan_next_heap_scan () does once eval_data_filter ()
 * accepted it: the predicate columns into the value list (eval_data_filter ()'s fetch after a
 * TRUE row, their attribute cache armed for the row as the filter arms it), then the rest of
 * the columns (heap_attrinfo_read_dbvalues () and fetch_val_list () over rest_regu_list); then
 * the row goes to emit.  The records are peeked from the page the scan holds, as the row
 * path's are, so the values are read while it stays fixed.
 */
int
scan_batch_project_consume (THREAD_ENTRY * thread_p, EXPR_CHUNK_NODE * node, EXPR_BATCH_PLAN * plan, EXPR_BATCH * batch)
{
  SCAN_BATCH_PROJECT *st = (SCAN_BATCH_PROJECT *) node->state;
  HEAP_SCAN_ID *hsidp = &st->scan_id->s.hsid;
  bool needs_values;
  int j, rc;

  if (!expr_batch_proj_active (plan) || st->outptr == NULL)
    {
      for (j = 0; j < batch->n_sel; j++)
	{
	  rc = scan_batch_project_row (thread_p, st, &batch->rows[batch->sel[j]]);
	  if (rc != NO_ERROR)
	    {
	      return rc;
	    }
	}
      return NO_ERROR;
    }
  /* the output columns the chunk computed as vectors: each row's elements packed into the values the list's
   * evaluation reads, the record decoded into the value list only for a column the row path evaluates */
  needs_values = expr_batch_proj_needs_values (plan);
  for (j = 0; j < batch->n_sel; j++)
    {
      EXPR_BATCH_ROW *row = &batch->rows[batch->sel[j]];

      if (needs_values)
	{
	  rc = scan_batch_row_values (thread_p, st->scan_id, row);
	}
      else
	{
	  hsidp->curr_oid = row->oid;
	  rc = NO_ERROR;
	}
      if (rc == NO_ERROR && !expr_batch_proj_row (plan, batch->sel[j], st->outptr, !needs_values) && !needs_values)
	{
	  /* the list's program is not the one the plan computes: the row as the row path reads it */
	  rc = scan_batch_row_values (thread_p, st->scan_id, row);
	}
      if (rc == NO_ERROR)
	{
	  rc = st->emit (thread_p, st->emit_arg);
	}
      st->outptr->eval_prog_row_external = false;
      if (rc != NO_ERROR)
	{
	  return rc;
	}
    }
  return NO_ERROR;
}

/*
 * scan_batch_rows_consume () - the rows node (scan_manager.h): copies first, then the rows one by one
 *   return: NO_ERROR, or the error a row raised
 */
int
scan_batch_rows_consume (THREAD_ENTRY * thread_p, EXPR_CHUNK_NODE * node, EXPR_BATCH_PLAN * plan, EXPR_BATCH * batch)
{
  SCAN_BATCH_PROJECT *st = (SCAN_BATCH_PROJECT *) node->state;
  int j, rc;

  if (batch->n_sel == 0)
    {
      return NO_ERROR;
    }
  rc = scan_batch_copy_kept (thread_p, st->scan_id);
  if (rc != NO_ERROR)
    {
      return rc;
    }
  if (st->scan_id->cached_scan && st->scan_id->s.hsid.scan_cache.page_watcher.pgptr != NULL)
    {
      /* a cached scan holds no page while its rows are out (heap_next_1page ()): the next chunk fixes it again */
      pgbuf_ordered_unfix (thread_p, &st->scan_id->s.hsid.scan_cache.page_watcher);
    }
  for (j = 0; j < batch->n_sel; j++)
    {
      rc = scan_batch_project_row (thread_p, st, &batch->rows[batch->sel[j]]);
      if (rc != NO_ERROR)
	{
	  return rc;
	}
    }
  return NO_ERROR;
}

/*
 * scan_batch_project_row () - one row through the projection's tail (scan_batch_project_consume ())
 *   return: NO_ERROR, or the error the row path raises at the row
 */
int
scan_batch_project_row (THREAD_ENTRY * thread_p, SCAN_BATCH_PROJECT * st, EXPR_BATCH_ROW * row)
{
  if (scan_batch_row_values (thread_p, st->scan_id, row) != NO_ERROR)
    {
      return ER_FAILED;
    }
  return st->emit (thread_p, st->emit_arg);
}

/*
 * scan_batch_row_values () - what scan_next_heap_scan () leaves for a row the filter accepted: the row's OID, the
 *			       predicate columns in the value list (eval_data_filter ()'s fetch after a TRUE row,
 *			       their attribute cache armed for the row), then the rest of the columns
 *   return: NO_ERROR, or the error the read raises
 */
static int
scan_batch_row_values (THREAD_ENTRY * thread_p, SCAN_ID * scan_id, EXPR_BATCH_ROW * row)
{
  HEAP_SCAN_ID *hsidp = &scan_id->s.hsid;

  hsidp->curr_oid = row->oid;
  if (hsidp->batch_plan != NULL)
    {
      /* the values the filter computed for the row and shares with the row path's programs, back into its slots */
      expr_batch_row_restore_shared (hsidp->batch_plan, (int) (row - hsidp->batch->rows));
    }
  if (hsidp->scan_pred.regu_list != NULL && scan_id->val_list != NULL)
    {
      if (hsidp->pred_attrs.attr_cache != NULL
	  && heap_attrinfo_read_dbvalues_lazy (thread_p, &row->oid, &row->recdes,
					       hsidp->pred_attrs.attr_cache) != NO_ERROR)
	{
	  return ER_FAILED;
	}
      if (fetch_val_list (thread_p, hsidp->scan_pred.regu_list, scan_id->vd, &hsidp->cls_oid, &row->oid, NULL, PEEK)
	  != NO_ERROR)
	{
	  return ER_FAILED;
	}
    }
  if (hsidp->rest_regu_list != NULL)
    {
      if (heap_attrinfo_read_dbvalues (thread_p, &row->oid, &row->recdes, hsidp->rest_attrs.attr_cache) != NO_ERROR)
	{
	  return ER_FAILED;
	}
      if (scan_id->val_list != NULL
	  && fetch_val_list (thread_p, hsidp->rest_regu_list, scan_id->vd, &hsidp->cls_oid, &row->oid, NULL,
			     PEEK) != NO_ERROR)
	{
	  return ER_FAILED;
	}
    }
  return NO_ERROR;
}

/*
 * scan_batch_open_filter () - the filter iterator over a heap scan whose rows go on one by one
 *   return: true when scan_next_scan () runs the filter a chunk at a time from now on
 *
 * A block that does more per row than the page batch takes -- a join's inner scans, subqueries, row numbers --
 * still reads its driving heap scan row by row, but the filter need not run so: scan_next_scan () collects a
 * chunk of the page, runs the filter over it as arrays (expr_batch_run ()), copies the records of the rows it kept
 * and lets the page go before it hands those rows out one per call, their values read from the copies as the row
 * path reads them (scan_batch_row_values ()).  So no page is held while the caller works on a row -- what the row
 * path itself does unless the block chose a fixed scan -- and the next chunk fixes the page again where the walk
 * left it, as the row path fixes it again from its last OID.  A chunk the batch hands back sends the rest of its
 * page to the row path (scan_batch_page_rowmode ()).
 */
bool
scan_batch_open_filter (THREAD_ENTRY * thread_p, SCAN_ID * scan_id, ACCESS_SPEC_TYPE * spec, XASL_NODE * xasl,
			val_descr * vd)
{
  HEAP_SCAN_ID *hsidp = &scan_id->s.hsid;
  bool has_rtf = (xasl != NULL && xasl->rtf_list != NULL && xasl->rtf_list->count > 0);

  if (scan_id->type != S_HEAP_SCAN || (hsidp->scan_pred.pred_expr == NULL && !has_rtf))
    {
      return false;
    }
  if (scan_batch_open_internal (thread_p, scan_id, spec, xasl, NULL, vd, NULL, NULL, NULL, true) != 1)
    {
      return false;
    }
  hsidp->batch_iter = true;
  hsidp->batch_page_more = false;
  hsidp->batch_pos = 0;
  hsidp->batch_slot = 0;
  hsidp->batch_last_slot = 0;
  hsidp->batch_rtf_xasl = xasl;
  hsidp->batch->n_sel = 0;
  return true;
}

/* A consumer's open the batch declined (scan_batch_open () returned 2) leaves no plan: the scan may be opened again
 * as a filter iterator, its rows going on one by one.  True when it may (its state back to untried); false when the
 * scan is not a heap scan or holds a plan.  A scan the batch declines for itself (grouped, backward) declines the
 * iterator again on the same checks. */
bool
scan_batch_retry_as_filter (SCAN_ID * scan_id)
{
  HEAP_SCAN_ID *hsidp = &scan_id->s.hsid;

  if (scan_id->type != S_HEAP_SCAN || hsidp->batch_state != 2 || hsidp->batch_plan != NULL)
    {
      return false;
    }
  hsidp->batch_state = 0;
  hsidp->batch_why_not = NULL;
  return true;
}

bool
scan_batch_open_rows (THREAD_ENTRY * thread_p, SCAN_ID * scan_id, ACCESS_SPEC_TYPE * spec, XASL_NODE * xasl,
		      val_descr * vd)
{
  bool has_rtf = (xasl != NULL && xasl->rtf_list != NULL && xasl->rtf_list->count > 0);
  if (scan_id->type != S_HEAP_SCAN || (scan_id->s.hsid.scan_pred.pred_expr == NULL && !has_rtf))
    {
      return false;
    }
  if (scan_batch_open_internal (thread_p, scan_id, spec, xasl, NULL, vd, NULL, NULL, NULL, true) != 1)
    {
      return false;
    }
  scan_id->s.hsid.batch_rtf_xasl = xasl;
  return true;
}

/* the kept rows' records copied out of the page, the rows pointed at the copies.  Only each row's RECDES.data moves:
 * the chunk's record layouts (batch->layout) and the pointed column vectors (EB_VK_PTR) still point into the page, so
 * after the page is let go a row is read through its RECDES only -- the row path's fetch, which derives its own
 * layout -- never through the chunk's vectors */
static int
scan_batch_copy_kept (THREAD_ENTRY * thread_p, SCAN_ID * scan_id)
{
  HEAP_SCAN_ID *hsidp = &scan_id->s.hsid;
  EXPR_BATCH *batch = hsidp->batch;
  size_t need = 0, off = 0;
  int j;

  for (j = 0; j < batch->n_sel; j++)
    {
      need += DB_ALIGN (batch->rows[batch->sel[j]].recdes.length, MAX_ALIGNMENT);
    }
  if (need > hsidp->batch_copy_cap)
    {
      size_t cap = MAX (need, hsidp->batch_copy_cap * 2);
      char *copy = (char *) db_private_realloc (thread_p, hsidp->batch_copy, cap);

      if (copy == NULL)
	{
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
      hsidp->batch_copy = copy;
      hsidp->batch_copy_cap = cap;
    }
  for (j = 0; j < batch->n_sel; j++)
    {
      RECDES *rec = &batch->rows[batch->sel[j]].recdes;

      memcpy (hsidp->batch_copy + off, rec->data, rec->length);
      rec->data = hsidp->batch_copy + off;
      rec->area_size = rec->length;
      off += DB_ALIGN (rec->length, MAX_ALIGNMENT);
    }
  return NO_ERROR;
}

/*
 * scan_batch_iter_next () - the filter iterator's next row (scan_batch_open_filter ())
 *   return: S_SUCCESS (a kept row, its values read), S_END, S_ERROR, or S_DOESNT_FIT: the rest of the held page
 *	     goes to the row path (scan_batch_page_rowmode () is on)
 *
 * A chunk's rows go out from their copies.  A record the page does not answer for ended the chunk before it
 * (heap_page_collect_visible ()), and the next collection hands the page to the row path from that record
 * (S_DOESNT_FIT), so the rows go out in the heap's order.
 */
static SCAN_CODE
scan_batch_iter_next (THREAD_ENTRY * thread_p, SCAN_ID * scan_id)
{
  HEAP_SCAN_ID *hsidp = &scan_id->s.hsid;
  HEAP_SCANCACHE *scan_cache = &hsidp->scan_cache;
  EXPR_BATCH *batch = hsidp->batch;

  for (;;)
    {
      PGSLOTID slot, chunk_start;
      SCAN_CODE chunk;
      int rc;

      if (hsidp->batch_pos < batch->n_sel)
	{
	  EXPR_BATCH_ROW *row = &batch->rows[batch->sel[hsidp->batch_pos++]];

	  hsidp->batch_last_slot = row->oid.slotid;
	  if (scan_batch_row_values (thread_p, scan_id, row) != NO_ERROR)
	    {
	      return S_ERROR;
	    }
	  return S_SUCCESS;
	}

      if (!hsidp->batch_page_more)
	{
	  SCAN_CODE page = scan_batch_next_page (thread_p, scan_id);

	  if (page != S_SUCCESS)
	    {
	      return page;
	    }
	  hsidp->batch_slot = 0;
	  hsidp->batch_page_more = true;
	}
      else if (scan_cache->page_watcher.pgptr == NULL && !HEAP_SCAN_IS_LOCAL_CACHE_READ (scan_cache))
	{
	  /* the page the walk is in, fixed again after the rows of its last chunk went out; a cached scan reads the
	   * page's next chunk from the copy its first chunk took (heap_page_collect_visible ()) */
	  if (pgbuf_ordered_fix (thread_p, &hsidp->batch_vpid, OLD_PAGE_PREVENT_DEALLOC, PGBUF_LATCH_READ,
				 &scan_cache->page_watcher) != NO_ERROR)
	    {
	      return S_ERROR;
	    }
	}

      slot = (PGSLOTID) hsidp->batch_slot;
      chunk_start = slot;
      chunk = scan_batch_collect_chunk (thread_p, scan_id, &hsidp->batch_vpid, &slot);
      hsidp->batch_slot = slot;
      batch->n_sel = 0;
      hsidp->batch_pos = 0;
      if (chunk == S_ERROR)
	{
	  return S_ERROR;
	}
      hsidp->batch_page_more = (chunk == S_SUCCESS);
      if (batch->n_rows > 0)
	{
	  rc = expr_batch_run (hsidp->batch_plan, batch, thread_p, scan_id->vd);
	  if (rc == NO_ERROR)
	    {
	      scan_id->scan_stats.read_rows += batch->n_rows;
	      scan_id->scan_stats.qualified_rows += batch->n_sel;
	      if (hsidp->batch_rtf_xasl != NULL && hsidp->batch_rtf_xasl->rtf_list != NULL)
		{
		  unsigned int off_mask =
		    hjoin_rtf_list_account_batch (hsidp->batch_rtf_xasl, batch->rtf_rows, batch->rtf_dropped);
		  if (off_mask != 0)
		    {
		      expr_batch_plan_rtf_off_mask (hsidp->batch_plan, off_mask);
		    }
		}
	    }
	  else if (rc == EXPR_BATCH_FALLBACK)
	    {
	      hsidp->batch_why_not = expr_batch_fallback_why (hsidp->batch_plan);
	      batch->n_sel = 0;
	      /* the row path walks the page from the chunk's first slot */
	      chunk = S_DOESNT_FIT;
	    }
	  else
	    {
	      return S_ERROR;
	    }
	}
      if (chunk == S_DOESNT_FIT)
	{
	  if (scan_cache->page_watcher.pgptr == NULL
	      && pgbuf_ordered_fix (thread_p, &hsidp->batch_vpid, OLD_PAGE_PREVENT_DEALLOC, PGBUF_LATCH_READ,
				    &scan_cache->page_watcher) != NO_ERROR)
	    {
	      return S_ERROR;
	    }
	  scan_batch_note_page (scan_id, true);
	  hsidp->batch_page_more = false;
	  /* a local copy of the page the scan read earlier is not this walk's */
	  VPID_SET_NULL (&scan_cache->local_cache_vpid);
	  scan_batch_page_rowmode (scan_id, true, chunk_start);
	  return S_DOESNT_FIT;
	}
      if (!hsidp->batch_page_more)
	{
	  scan_batch_note_page (scan_id, false);
	}
      if (batch->n_sel > 0)
	{
	  /* the rows go out with copies of their records, the page let go meanwhile */
	  if (scan_batch_copy_kept (thread_p, scan_id) != NO_ERROR)
	    {
	      return S_ERROR;
	    }
	  if (scan_cache->page_watcher.pgptr != NULL)
	    {
	      pgbuf_ordered_unfix (thread_p, &scan_cache->page_watcher);
	    }
	}
    }
}

/*
 * scan_batch_release_page () - the page the batch holds (HEAP_SCAN_ID.batch_vpid): with cache_last_fix_page the
 *				scan cache lets it go (heap_scancache_end ()); without it the batch must, here --
 *				never both (the scan cache's end asserts a clean watcher)
 */
static void
scan_batch_release_page (THREAD_ENTRY * thread_p, HEAP_SCAN_ID * hsidp)
{
  if (hsidp->scan_cache.page_watcher.pgptr != NULL && !hsidp->scan_cache.cache_last_fix_page)
    {
      pgbuf_ordered_unfix (thread_p, &hsidp->scan_cache.page_watcher);
    }
}

/*
 * scan_batch_rewind () - the batch walk starts over from the heap's first page
 *   scan_id(in/out): the heap scan, reset for a new scan block (scan_reset_scan_block ())
 *
 * A join's outer scan is read again for each block combination of the scans after it, and the row path reads it
 * again from a null OID; the walk (scan_batch_next_page ()) keeps its own place -- the page, the slot, the chunk
 * still going out -- and, left there, would answer the new pass with its old end.
 */
static void
scan_batch_rewind (THREAD_ENTRY * thread_p, SCAN_ID * scan_id)
{
  HEAP_SCAN_ID *hsidp = &scan_id->s.hsid;

  scan_batch_release_page (thread_p, hsidp);
  hsidp->batch_started = false;
  VPID_SET_NULL (&hsidp->batch_vpid);
  hsidp->batch_rowmode = false;
  hsidp->batch_page_more = false;
  hsidp->batch_pos = 0;
  hsidp->batch_slot = 0;
  hsidp->batch_last_slot = 0;
  if (hsidp->batch != NULL)
    {
      hsidp->batch->n_sel = 0;
    }
  if (hsidp->batch_plan != NULL)
    {
      expr_batch_plan_reset_consts (hsidp->batch_plan);
    }
}

/*
 * scan_batch_page_rowmode () - walk the rest of the held page row by row through scan_next_scan ()
 *   scan_id(in/out): the heap scan
 *   on(in): true before the first row, false after the page's S_END
 *   after_slot(in): on: the walk resumes after this slot (0: at the page's first slot)
 *
 * A chunk the batch hands back (expr_batch_run () declined it), or the record a chunk ended before
 * because the page does not answer for it (heap_page_collect_visible ()), is served by the row path
 * from there to the end of its page -- the chunks before it were accumulated -- every row going
 * through the same filter, fetch and retry the row path always made.
 */
void
scan_batch_page_rowmode (SCAN_ID * scan_id, bool on, PGSLOTID after_slot)
{
  HEAP_SCAN_ID *hsidp = &scan_id->s.hsid;

  hsidp->batch_rowmode = on;
  OID_SET_NULL (&hsidp->curr_oid);
  if (on && after_slot > 0)
    {
      hsidp->curr_oid.volid = hsidp->batch_vpid.volid;
      hsidp->curr_oid.pageid = hsidp->batch_vpid.pageid;
      hsidp->curr_oid.slotid = after_slot;
    }
}

/*
 * scan_batch_note_page () - a page the walk is done with, for the trace and the plan's give-up
 *   return: none
 *   scan_id(in/out): the heap scan (the consumer's, the filter iterator's, a parallel worker's)
 *   rowpath(in): the page went to the row path from a chunk's first slot -- the plan declined the chunk, it gave
 *                up, or the walk stopped at a record of the page (scan_batch_collect_chunk ())
 *
 * The walk stopped, nothing collected, at a record whose visible version is not on the page (batch_off_page): the
 * rows before it were taken, and the record is the heap's layout, not something the plan declined.  The trace
 * counts such pages apart, and the plan leaves them out of its give-up (expr_batch_plan_note_page ()).
 */
void
scan_batch_note_page (SCAN_ID * scan_id, bool rowpath)
{
  HEAP_SCAN_ID *hsidp = &scan_id->s.hsid;
  bool off_page = rowpath && hsidp->batch_off_page;

  if (!rowpath)
    {
      scan_id->scan_stats.batch_pages++;
    }
  else
    {
      scan_id->scan_stats.batch_pages_rowpath++;
      scan_id->scan_stats.batch_pages_offpage += off_page ? 1 : 0;
    }
  expr_batch_plan_note_page (hsidp->batch_plan, rowpath, off_page);
}

/*
 * scan_next_scan () -
 *   return: SCAN_CODE (S_SUCCESS, S_END, S_ERROR)
 *   scan_id(in/out): Scan identifier
 */
SCAN_CODE
scan_next_scan (THREAD_ENTRY * thread_p, SCAN_ID * s_id)
{
  return scan_handle_single_scan (thread_p, s_id, scan_next_scan_local);
}

/*
 * scan_prev_scan_local () - The scan is moved to the previous scan item.
 *   return: SCAN_CODE (S_SUCCESS, S_END, S_ERROR)
 *   scan_id(in/out): Scan identifier
 *
 * Note: If there are no more scan items, S_END is returned.
 * If an error occurs, S_ERROR is returned. This routine currently supports only LIST FILE scans.
 */
static SCAN_CODE
scan_prev_scan_local (THREAD_ENTRY * thread_p, SCAN_ID * scan_id)
{
  LLIST_SCAN_ID *llsidp;
  SCAN_CODE qp_scan;
  DB_LOGICAL ev_res;
  QFILE_TUPLE_RECORD tplrec = QFILE_TUPLE_RECORD_INITIALIZER;

  switch (scan_id->type)
    {
    case S_LIST_SCAN:
      llsidp = &scan_id->s.llsid;

      while ((qp_scan = qfile_scan_list_prev (thread_p, &llsidp->lsid, &tplrec, PEEK)) == S_SUCCESS)
	{
	  /* fetch the values for the predicate from the tuple */
	  if (scan_id->val_list)
	    {
	      if (fetch_val_list (thread_p, llsidp->scan_pred.regu_list, scan_id->vd, NULL, NULL, &tplrec, PEEK) !=
		  NO_ERROR)
		{
		  return S_ERROR;
		}
	    }

	  /* evaluate the predicate to see if the tuple qualifies */
	  ev_res = V_TRUE;
	  if (llsidp->scan_pred.pr_eval_fnc && llsidp->scan_pred.pred_expr)
	    {
	      ev_res = (*llsidp->scan_pred.pr_eval_fnc) (thread_p, llsidp->scan_pred.pred_expr, scan_id->vd, NULL);
	      if (ev_res == V_ERROR)
		{
		  return S_ERROR;
		}
	    }

	  if (scan_id->qualification == QPROC_QUALIFIED)
	    {
	      if (ev_res != V_TRUE)	/* V_FALSE || V_UNKNOWN */
		{
		  continue;	/* not qualified, continue to the next tuple */
		}
	    }
	  else if (scan_id->qualification == QPROC_NOT_QUALIFIED)
	    {
	      if (ev_res != V_FALSE)	/* V_TRUE || V_UNKNOWN */
		{
		  continue;	/* qualified, continue to the next tuple */
		}
	    }
	  else if (scan_id->qualification == QPROC_QUALIFIED_OR_NOT)
	    {
	      if (ev_res == V_TRUE)
		{
		  scan_id->qualification = QPROC_QUALIFIED;
		}
	      else if (ev_res == V_FALSE)
		{
		  scan_id->qualification = QPROC_NOT_QUALIFIED;
		}
	      else		/* V_UNKNOWN */
		{
		  /* nop */
		  ;
		}
	    }
	  else
	    {			/* invalid value; the same as QPROC_QUALIFIED */
	      if (ev_res != V_TRUE)	/* V_FALSE || V_UNKNOWN */
		{
		  continue;	/* not qualified, continue to the next tuple */
		}
	    }

	  /* fetch the rest of the values from the tuple */
	  if (scan_id->val_list)
	    {
	      if (fetch_val_list (thread_p, llsidp->rest_regu_list, scan_id->vd, NULL, NULL, &tplrec, PEEK) != NO_ERROR)
		{
		  return S_ERROR;
		}
	    }

	  if (llsidp->tplrecp)
	    {
	      qfile_slot_set_tuple_ptr_and_layout (llsidp->tplrecp, tplrec.tpl, tplrec.size, tplrec.type_list);	/* output record: carry the binding too */
	    }

	  return S_SUCCESS;
	}

      if (qp_scan == S_END)
	{
	  scan_id->position = S_BEFORE;
	}

      return qp_scan;

    default:
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_INVALID_XASLNODE, 0);
      return S_ERROR;
    }				/* switch (scan_id->type) */
}

/*
 * scan_prev_scan () - The scan is moved to the previous scan item.
 *   return: SCAN_CODE (S_SUCCESS, S_END, S_ERROR)
 *   scan_id(in/out): Scan identifier
 *
 * Note: If there are no more scan items, S_END is returned.
 * If an error occurs, S_ERROR is returned. This routine currently supports only LIST FILE scans.
 */
SCAN_CODE
scan_prev_scan (THREAD_ENTRY * thread_p, SCAN_ID * s_id)
{
  return scan_handle_single_scan (thread_p, s_id, scan_prev_scan_local);
}

/*
 * scan_save_scan_pos () - Save current scan position information.
 *   return:
 *   scan_id(in/out): Scan identifier
 *   scan_pos(in/out): Set to contain current scan position
 *
 * Note: This routine currently assumes only LIST FILE scans.
 */
void
scan_save_scan_pos (SCAN_ID * s_id, SCAN_POS * scan_pos)
{
  scan_pos->status = s_id->status;
  scan_pos->position = s_id->position;
  qfile_save_current_scan_tuple_position (&s_id->s.llsid.lsid, &scan_pos->ls_tplpos);
}

/*
 * scan_jump_scan_pos () - Jump to the given scan position and move the scan
 *                         from that point on in the forward direction.
 *   return: SCAN_CODE (S_SUCCESS, S_END, S_ERROR)
 *   scan_id(in/out): Scan identifier
 *   scan_pos(in/out): Set to contain current scan position
 *
 * Note: This routine currently assumes only LIST FILE scans.
 */
SCAN_CODE
scan_jump_scan_pos (THREAD_ENTRY * thread_p, SCAN_ID * s_id, SCAN_POS * scan_pos)
{
  LLIST_SCAN_ID *llsidp;
  DB_LOGICAL ev_res;
  QFILE_TUPLE_RECORD tplrec = QFILE_TUPLE_RECORD_INITIALIZER;
  SCAN_CODE qp_scan;

  llsidp = &s_id->s.llsid;

  /* put back saved scan position */
  s_id->status = scan_pos->status;
  s_id->position = scan_pos->position;

  /* jump to the previouslt saved scan position and continue from that point on forward */
  qp_scan = qfile_jump_scan_tuple_position (thread_p, &llsidp->lsid, &scan_pos->ls_tplpos, &tplrec, PEEK);
  if (qp_scan != S_SUCCESS)
    {
      if (qp_scan == S_END)
	{
	  s_id->position = S_AFTER;
	}
      return qp_scan;
    }

  do
    {
      /* fetch the value for the predicate from the tuple */
      if (s_id->val_list)
	{
	  if (fetch_val_list (thread_p, llsidp->scan_pred.regu_list, s_id->vd, NULL, NULL, &tplrec, PEEK) != NO_ERROR)
	    {
	      return S_ERROR;
	    }
	}

      /* evaluate the predicate to see if the tuple qualifies */
      ev_res = V_TRUE;
      if (llsidp->scan_pred.pr_eval_fnc && llsidp->scan_pred.pred_expr)
	{
	  ev_res = (*llsidp->scan_pred.pr_eval_fnc) (thread_p, llsidp->scan_pred.pred_expr, s_id->vd, NULL);
	  if (ev_res == V_ERROR)
	    {
	      return S_ERROR;
	    }
	}

      if (s_id->qualification == QPROC_QUALIFIED)
	{
	  if (ev_res == V_TRUE)
	    {
	      /* nop */ ;
	    }
	  /* qualified, return it */
	}
      else if (s_id->qualification == QPROC_NOT_QUALIFIED)
	{
	  if (ev_res == V_FALSE)
	    {
	      ev_res = V_TRUE;	/* not qualified, return it */
	    }
	}
      else if (s_id->qualification == QPROC_QUALIFIED_OR_NOT)
	{
	  if (ev_res == V_TRUE)
	    {
	      s_id->qualification = QPROC_QUALIFIED;
	    }
	  else if (ev_res == V_FALSE)
	    {
	      s_id->qualification = QPROC_NOT_QUALIFIED;
	    }
	  else			/* V_UNKNOWN */
	    {
	      /* nop */
	      ;
	    }
	  ev_res = V_TRUE;	/* return it */
	}
      else
	{			/* invalid value; the same as QPROC_QUALIFIED */
	  if (ev_res == V_TRUE)
	    {
	      /* nop */ ;
	    }
	  /* qualified, return it */
	}

      if (ev_res == V_TRUE)
	{
	  /* fetch the rest of the values from the tuple */
	  if (s_id->val_list)
	    {
	      if (fetch_val_list (thread_p, llsidp->rest_regu_list, s_id->vd, NULL, NULL, &tplrec, PEEK) != NO_ERROR)
		{
		  return S_ERROR;
		}
	    }

	  if (llsidp->tplrecp)
	    {
	      qfile_slot_set_tuple_ptr_and_layout (llsidp->tplrecp, tplrec.tpl, tplrec.size, tplrec.type_list);	/* output record: carry the binding too */
	    }
	  return S_SUCCESS;
	}

    }
  while ((qp_scan = qfile_scan_list_next (thread_p, &llsidp->lsid, &tplrec, PEEK)) == S_SUCCESS);

  if (qp_scan == S_END)
    {
      s_id->position = S_AFTER;
    }
  return qp_scan;
}

/*
 * scan_initialize () - initialize scan management routine
 *   return: NO_ERROR if all OK, ER status otherwise
 */
int
scan_initialize (void)
{
  BTREE_ISCAN_OID_LIST *new_oid_list = NULL;
  int error_code = NO_ERROR;
  int i = 0;

  /* Initialize */
  scan_Iscan_oid_buf_list = NULL;
  scan_Iscan_oid_buf_list_count = 0;

  /* Allocate oid buffer list. */
  for (i = 0; i < SCAN_ISCAN_OID_BUF_LIST_DEFAULT_SIZE; i++)
    {
      /* Allocate new entry. */
      new_oid_list = NULL;
      error_code = scan_alloc_oid_list (&new_oid_list);
      if (error_code != NO_ERROR)
	{
	  ASSERT_ERROR ();
	  /* Free what was already allocated. */
	  scan_finalize ();

	  /* Return error. */
	  return error_code;
	}
      /* Safe guard. */
      assert (new_oid_list->oidp != NULL);
      assert (new_oid_list->capacity > 0);

      /* Save new buffer to buffer list. */
      new_oid_list->next_list = scan_Iscan_oid_buf_list;
      scan_Iscan_oid_buf_list = new_oid_list;
      scan_Iscan_oid_buf_list_count++;
    }
  /* Success. */
  return NO_ERROR;
}

/*
 * scan_finalize () - finalize scan management routine
 *   return:
 */
void
scan_finalize (void)
{
  BTREE_ISCAN_OID_LIST *oid_list_p;

  while (scan_Iscan_oid_buf_list != NULL)
    {
      /* Save current. */
      oid_list_p = scan_Iscan_oid_buf_list;

      /* Advance to next. */
      scan_Iscan_oid_buf_list = oid_list_p->next_list;

      /* Free current. */
      scan_free_oid_list (oid_list_p);
    }

  /* Reset count. */
  scan_Iscan_oid_buf_list_count = 0;
}

/*
 * reverse_key_list () - reverses the key list
 *   return: number of keys, -1 for error
 *   key_vals (in): pointer to array of KEY_VAL_RANGE structure
 *   key_cnt (in): number of keys; size of key_vals
 */
static int
reverse_key_list (KEY_VAL_RANGE * key_vals, int key_cnt, const DOMAIN_KEY_RANGES * ranges)
{
  int i, j;
  KEY_VAL_RANGE temp;

  for (i = 0, j = key_cnt - 1; i < j; i++, j--)
    {
      temp = key_vals[i];
      key_vals[i] = key_vals[j];
      key_vals[j] = temp;
    }

  return key_cnt;
}

/*
 * scan_sort_keys_in_analytic_order () - put the keys of a key list in the order of the analytic sort the scan skips
 *   return:
 *   key_vals(in/out): the keys, sorted ascending (check_key_vals)
 *   key_cnt(in): number of the keys
 *   indx_info(in): analytic_sort_cols and analytic_desc_cols tell the order
 *
 * NOTE: Two keys are ordered by the first column they differ at, in the direction the sort has on it. A column all
 * the keys have the same value at, as one an equality or a single range gives, does not order them, whatever its
 * direction; so the order follows the values the keys have, which only execution knows (a multi-column IN). The
 * keys of a key list do not overlap, so their lower bounds order them.
 */
static void
scan_sort_keys_in_analytic_order (KEY_VAL_RANGE * key_vals, int key_cnt, const INDX_INFO * indx_info)
{
  const DOMAIN_KEY_RANGES *ranges = indx_info->key_ranges_compares;
  const int sort_cols = indx_info->analytic_sort_cols;
  const int desc_cols = indx_info->analytic_desc_cols;

  /* *INDENT-OFF* */
  std::stable_sort (key_vals, key_vals + key_cnt,
		    [ranges, sort_cols, desc_cols] (const KEY_VAL_RANGE & a, const KEY_VAL_RANGE & b)
  {
    int column;
    int rc = scan_key_compare_column (const_cast < DB_VALUE * >(&a.key1), a.key1_bound,
				      const_cast < DB_VALUE * >(&b.key1), b.key1_bound, a.num_index_term, ranges,
				      &column);

    if (rc != DB_LT && rc != DB_GT)
      {
	return false;
      }
    if (column < sort_cols && (desc_cols & (1 << column)) != 0)
      {
	return rc == DB_GT;
      }
    return rc == DB_LT;
  });
  /* *INDENT-ON* */
}

/*
 * scan_init_multi_range_optimization () - initialize structure for multiple range optimization
 *
 *   return: error code
 *
 * multi_range_opt(in): multiple range optimization structure
 * use_range_opt(in): to use or not optimization
 * max_size(in): size of arrays for the top N values
 */
static int
scan_init_multi_range_optimization (THREAD_ENTRY * thread_p, MULTI_RANGE_OPT * multi_range_opt, bool use_range_opt,
				    int max_size)
{
  int err = NO_ERROR;

  if (multi_range_opt == NULL)
    {
      return ER_FAILED;
    }

  memset ((void *) (multi_range_opt), 0, sizeof (MULTI_RANGE_OPT));
  multi_range_opt->use = use_range_opt;
  multi_range_opt->cnt = 0;

  if (use_range_opt)
    {
      multi_range_opt->size = max_size;
      /* we don't have sort information here, just set an invalid value */
      multi_range_opt->sort_att_idx = NULL;
      multi_range_opt->is_desc_order = NULL;
      multi_range_opt->num_attrs = 0;

      multi_range_opt->top_n_items =
	(RANGE_OPT_ITEM **) db_private_alloc (thread_p, max_size * sizeof (RANGE_OPT_ITEM *));
      if (multi_range_opt->top_n_items == NULL)
	{
	  err = ER_OUT_OF_VIRTUAL_MEMORY;
	  goto exit_on_error;
	}
      multi_range_opt->buffer = (RANGE_OPT_ITEM **) db_private_alloc (thread_p, max_size * sizeof (RANGE_OPT_ITEM *));
      if (multi_range_opt->buffer == NULL)
	{
	  err = ER_OUT_OF_VIRTUAL_MEMORY;
	  goto exit_on_error;
	}
      memset (multi_range_opt->top_n_items, 0, max_size * sizeof (RANGE_OPT_ITEM *));

      multi_range_opt->tplrec = QFILE_TUPLE_RECORD_INITIALIZER;

      perfmon_inc_stat (thread_p, PSTAT_BT_NUM_MULTI_RANGE_OPT);
    }

  return err;

exit_on_error:

  if (multi_range_opt->top_n_items != NULL)
    {
      db_private_free_and_init (thread_p, multi_range_opt->top_n_items);
    }
  if (multi_range_opt->buffer != NULL)
    {
      db_private_free_and_init (thread_p, multi_range_opt->buffer);
    }

  return err;
}

/*
 * scan_dump_key_into_tuple () - outputs the value stored in 'key' into the tuple 'tplrec'
 *
 *   return: error code
 *   iscan_id(in):
 *   key(in): MIDXKEY key (as it is retreived from index)
 *   oid(in): oid (required if objects are stored in 'key')
 *   tplrec(out):
 *
 *  Note : this function is used by multiple range search optimization;
 *	   although not required here, the key should be a MIDXKEY value,
 *	   when multiple range search optimization is enabled.
 */
static int
scan_dump_key_into_tuple (THREAD_ENTRY * thread_p, INDX_SCAN_ID * iscan_id, DB_VALUE * key, OID * oid,
			  QFILE_TUPLE_RECORD * tplrec)
{
  int error;
  regu_variable_list_node *p;

  if (iscan_id == NULL || iscan_id->indx_cov.val_descr == NULL || iscan_id->indx_cov.output_val_list == NULL
      || iscan_id->rest_attrs.attr_cache == NULL)
    {
      return ER_FAILED;
    }

  error = btree_attrinfo_read_dbvalues (thread_p, key, NULL, iscan_id->bt_attr_ids, iscan_id->bt_num_attrs,
					iscan_id->rest_attrs.attr_cache, iscan_id->indx_cov.func_index_col_id, NULL);
  if (error != NO_ERROR)
    {
      return error;
    }

  for (p = iscan_id->rest_regu_list; p; p = p->next)
    {
      pr_clear_value (p->value.vfetch_to);
    }

  error = fetch_val_list (thread_p, iscan_id->rest_regu_list, iscan_id->indx_cov.val_descr, NULL, oid, NULL, PEEK);
  if (error != NO_ERROR)
    {
      return error;
    }

  error = qdata_copy_valptr_list_to_tuple (thread_p, iscan_id->indx_cov.output_val_list, iscan_id->indx_cov.val_descr,
					   &iscan_id->indx_cov.list_id->type_list, tplrec);
  if (error != NO_ERROR)
    {
      return error;
    }

  return NO_ERROR;
}


/*
 * scan_add_oos_read_stats () - add to total the OOS reads counted between two readings of the same counters
 */
void
scan_add_oos_read_stats (OOS_READ_STATS * total, const OOS_READ_STATS * since, const OOS_READ_STATS * now)
{
  struct timeval since_elapsed = since->elapsed;
  struct timeval now_elapsed = now->elapsed;

  perfmon_add_timeval (&total->elapsed, &since_elapsed, &now_elapsed);
  total->fetches += now->fetches - since->fetches;
  total->ioreads += now->ioreads - since->ioreads;
}

/*
 * scan_bound_oos_read_time () - keep a scan's OOS read time within the scan's time
 *
 * A parallel scan adds its longest worker's OOS read time to the leader's scan statistics, but the scan's time
 * is only the leader's time inside the scan. With row-by-row gather the leader does not wait for the workers
 * while it is outside the scan, so a worker can spend longer reading OOS values than the leader spends in the
 * scan (CBRD-28074). No more than the scan's time can have gone to OOS reads, so the OOS time stops there.
 */
void
scan_bound_oos_read_time (OOS_READ_STATS * oos_reads, const struct timeval *elapsed_scan)
{
  struct timeval scan_time = *elapsed_scan;

  perfmon_update_min_timeval (&oos_reads->elapsed, &scan_time);
}

#if defined (SERVER_MODE)
/*
 * scan_print_stats_json () -
 * return:
 * scan_id(in):
 */
void
scan_print_stats_json (SCAN_ID * scan_id, trace_json_t * scan_stats)
{
  trace_json_t *scan, *lookup;

  if (scan_id == NULL || scan_stats == NULL)
    {
      return;
    }

  /* the heap step of a scan through a bitmap is shown as a scan of its own ("bitmap heap lookup") */
  scan = trace_json_pack ("{s:i, s:I, s:I}", "time",
			  TO_MSEC (scan_id->scan_stats.elapsed_scan) - TO_MSEC (scan_id->scan_stats.bitmap_heap_time),
			  "fetch", scan_id->scan_stats.num_fetches, "ioread", scan_id->scan_stats.num_ioreads);

  switch (scan_id->type)
    {
    case S_HEAP_SCAN:
    case S_LIST_SCAN:
    case S_PARALLEL_HEAP_SCAN:
    case S_PARALLEL_LIST_SCAN:
      trace_json_object_set_new (scan, "readrows", trace_json_integer (scan_id->scan_stats.read_rows));
      trace_json_object_set_new (scan, "rows", trace_json_integer (scan_id->scan_stats.qualified_rows));

      if (scan_id->type == S_HEAP_SCAN || scan_id->type == S_PARALLEL_HEAP_SCAN)
	{
	  if (scan_id->scan_stats.agl)
	    {
	      SCAN_AGL *agl;
	      char *agl_index;
	      int len = 0;

	      for (agl = scan_id->scan_stats.agl; agl; agl = agl->next)
		{
		  len += strlen (agl->agg_index_name) + 2;	/* for ", " */
		}

	      agl_index = (char *) db_private_alloc (NULL, len);
	      if (agl_index == NULL)
		{
		  trace_json_decref (scan);
		  return;
		}

	      *agl_index = '\0';
	      for (agl = scan_id->scan_stats.agl; agl; agl = agl->next)
		{
		  if (*agl_index)
		    {
		      sprintf (agl_index + strlen (agl_index), ", %s", agl->agg_index_name);
		    }
		  else
		    {
		      sprintf (agl_index, "%s", agl->agg_index_name);
		    }
		}
	      trace_json_object_set_new (scan, "agl", trace_json_string (agl_index));
	      db_private_free (NULL, agl_index);
	    }

	  if (scan_id->type == S_HEAP_SCAN
	      && (scan_id->scan_stats.batch_pages > 0 || scan_id->scan_stats.batch_pages_rowpath > 0
		  || scan_id->s.hsid.batch_why_not != NULL))
	    {
	      /* the page batch, as the text trace shows it (scan_print_stats_text ()) */
	      if (scan_id->scan_stats.batch_pages > 0 || scan_id->scan_stats.batch_pages_rowpath > 0)
		{
		  trace_json_object_set_new (scan, "batch_pages", trace_json_integer (scan_id->scan_stats.batch_pages));
		  trace_json_object_set_new (scan, "batch_pages_rowpath",
					     trace_json_integer (scan_id->scan_stats.batch_pages_rowpath));
		  if (scan_id->scan_stats.batch_pages_offpage > 0)
		    {
		      trace_json_object_set_new (scan, "batch_pages_offpage",
						 trace_json_integer (scan_id->scan_stats.batch_pages_offpage));
		    }
		  if (scan_id->s.hsid.batch_why_not != NULL && scan_id->scan_stats.batch_pages_rowpath > 0)
		    {
		      trace_json_object_set_new (scan, "batch_rowpath_last",
						 trace_json_string (scan_id->s.hsid.batch_why_not));
		    }
		}
	      else
		{
		  trace_json_object_set_new (scan, "batch_why_not", trace_json_string (scan_id->s.hsid.batch_why_not));
		}
	    }

	  if (scan_id->scan_stats.noscan)
	    {
	      trace_json_object_set_new (scan_stats, "noscan", scan);
	    }
	  else
	    {
	      trace_json_object_set_new (scan_stats, "heap", scan);
	    }
	}
      else
	{
	  trace_json_object_set_new (scan_stats, "temp", scan);
	}
      break;

    case S_INDX_SCAN:
    case S_PARALLEL_INDEX_SCAN:
      if (scan_id->scan_stats.read_ahead_pages != 0)
	{
	  trace_json_object_set_new (scan, "readahead", trace_json_integer (scan_id->scan_stats.read_ahead_pages));
	}
      trace_json_object_set_new (scan, "readkeys", trace_json_integer (scan_id->scan_stats.read_keys));
      trace_json_object_set_new (scan, "filteredkeys", trace_json_integer (scan_id->scan_stats.qualified_keys));
      trace_json_object_set_new (scan, "rows", trace_json_integer (scan_id->scan_stats.key_qualified_rows));
      trace_json_object_set_new (scan_stats, "btree", scan);

      if (scan_id->scan_stats.covered_index == true)
	{
	  trace_json_object_set_new (scan_stats, "covered", trace_json_true ());
	}
      else if (scan_id->scan_stats.bitmap_heap != 0)
	{
	  trace_json_t *heap;

	  heap = trace_json_pack ("{s:i, s:I, s:I, s:I, s:I}", "time", TO_MSEC (scan_id->scan_stats.bitmap_heap_time),
				  "fetch", scan_id->scan_stats.bitmap_heap_fetches,
				  "ioread", scan_id->scan_stats.bitmap_heap_ioreads,
				  "pages", scan_id->scan_stats.bitmap_heap_pages,
				  "rows", scan_id->scan_stats.data_qualified_rows);
	  trace_json_object_set_new (scan_stats, "bitmap heap lookup", heap);
	}
      else
	{
	  lookup = trace_json_pack ("{s:i, s:i}", "time", TO_MSEC (scan_id->scan_stats.elapsed_lookup), "rows",
				    scan_id->scan_stats.data_qualified_rows);

	  trace_json_object_set_new (scan_stats, "lookup", lookup);
	}

      if (scan_id->scan_stats.multi_range_opt == true)
	{
	  trace_json_object_set_new (scan_stats, "mro", trace_json_true ());
	}

      if (scan_id->scan_stats.index_skip_scan == true)
	{
	  trace_json_object_set_new (scan_stats, "iss", trace_json_true ());
	  trace_json_object_set_new (scan_stats, "skips", trace_json_integer (scan_id->scan_stats.iss_skips));
	}

      if (scan_id->scan_stats.loose_index_scan == true)
	{
	  trace_json_object_set_new (scan_stats, "loose", trace_json_true ());
	}
      break;

    case S_SHOWSTMT_SCAN:
      trace_json_object_set_new (scan_stats, "show", scan);
      break;

    case S_SET_SCAN:
      trace_json_object_set_new (scan_stats, "set", scan);
      break;

    case S_METHOD_SCAN:
      trace_json_object_set_new (scan_stats, "method", scan);
      break;

    case S_DBLINK_SCAN:
      trace_json_object_set_new (scan_stats, "dblink", scan);
      break;

    case S_CLASS_ATTR_SCAN:
      trace_json_object_set_new (scan_stats, "class_attr", scan);
      break;

    default:
      trace_json_object_set_new (scan_stats, "noscan", scan);
      break;
    }

  if (scan_id->scan_stats.oos_reads.fetches > 0)
    {
      /* only a scan that read OOS values shows it, as a part of the figures above */
      trace_json_object_set_new (scan_stats, "oos",
				 trace_json_pack ("{s:i, s:I, s:I}", "time",
						  TO_MSEC (scan_id->scan_stats.oos_reads.elapsed), "fetch",
						  scan_id->scan_stats.oos_reads.fetches, "ioread",
						  scan_id->scan_stats.oos_reads.ioreads));
    }
}

/*
 * scan_print_bitmap_heap_stats_text () - the heap step of an index scan that read the heap through a bitmap of the
 *					  rows the index found: the second scan of the two the trace shows
 *   return: void
 *   fp(in):
 *   scan_id(in): the index scan
 */
void
scan_print_bitmap_heap_stats_text (FILE * fp, SCAN_ID * scan_id)
{
  fprintf (fp, "(heap time: %d, fetch: %llu, ioread: %llu, pages: %llu, rows: %llu",
	   TO_MSEC (scan_id->scan_stats.bitmap_heap_time),
	   (unsigned long long int) scan_id->scan_stats.bitmap_heap_fetches,
	   (unsigned long long int) scan_id->scan_stats.bitmap_heap_ioreads,
	   (unsigned long long int) scan_id->scan_stats.bitmap_heap_pages,
	   (unsigned long long int) scan_id->scan_stats.data_qualified_rows);
  fprintf (fp, ")");
}

/*
 * scan_print_stats_text () -
 * return:
 * scan_id(in):
 */
void
scan_print_stats_text (FILE * fp, SCAN_ID * scan_id)
{
  if (scan_id == NULL)
    {
      return;
    }

  switch (scan_id->type)
    {
    case S_HEAP_SCAN:
    case S_PARALLEL_HEAP_SCAN:
      if (scan_id->scan_stats.noscan)
	{
	  fprintf (fp, "(noscan");	/* aggregate optimization is not a scan */
	}
      else
	{
	  fprintf (fp, "(heap");
	}
      break;

    case S_PARALLEL_LIST_SCAN:
      fprintf (fp, "(temp");
      break;

    case S_PARALLEL_INDEX_SCAN:
      fprintf (fp, "(btree");
      break;

    case S_INDX_SCAN:
      fprintf (fp, "(btree");
      break;

    case S_LIST_SCAN:
      if (scan_id->s.llsid.hlsid.hash_list_scan_type == HASH_METH_IN_MEM)
	{
	  fprintf (fp, "(hash temp(m), build time: %d,", TO_MSEC (scan_id->scan_stats.elapsed_hash_build));
	}
      else if (scan_id->s.llsid.hlsid.hash_list_scan_type == HASH_METH_HYBRID)
	{
	  fprintf (fp, "(hash temp(h), build time: %d,", TO_MSEC (scan_id->scan_stats.elapsed_hash_build));
	}
      else if (scan_id->s.llsid.hlsid.hash_list_scan_type == HASH_METH_HASH_FILE)
	{
	  fprintf (fp, "(hash temp(f), build time: %d,", TO_MSEC (scan_id->scan_stats.elapsed_hash_build));
	}
      else
	{
	  fprintf (fp, "(temp");
	}
      break;

    case S_SHOWSTMT_SCAN:
      fprintf (fp, "(show");
      break;

    case S_SET_SCAN:
      fprintf (fp, "(set");
      break;

    case S_METHOD_SCAN:
      fprintf (fp, "(method");
      break;

    case S_DBLINK_SCAN:
      fprintf (fp, "(dblink");
      break;

    case S_CLASS_ATTR_SCAN:
      fprintf (fp, "(class_attr");
      break;

    default:
      fprintf (fp, "(noscan");
      break;
    }

  fprintf (fp, " time: %d, fetch: %llu, ioread: %llu",
	   TO_MSEC (scan_id->scan_stats.elapsed_scan) - TO_MSEC (scan_id->scan_stats.bitmap_heap_time),
	   (unsigned long long int) scan_id->scan_stats.num_fetches,
	   (unsigned long long int) scan_id->scan_stats.num_ioreads);

  switch (scan_id->type)
    {
    case S_HEAP_SCAN:
    case S_PARALLEL_HEAP_SCAN:
    case S_PARALLEL_LIST_SCAN:
    case S_LIST_SCAN:
      fprintf (fp, ", readrows: %llu, rows: %llu", (unsigned long long int) scan_id->scan_stats.read_rows,
	       (unsigned long long int) scan_id->scan_stats.qualified_rows);
      if (scan_id->scan_stats.agl)
	{
	  SCAN_AGL *agl;

	  fprintf (fp, ", agl: ");
	  for (agl = scan_id->scan_stats.agl; agl; agl = agl->next)
	    {
	      fprintf (fp, "%s", agl->agg_index_name);
	      if (agl->next)
		{
		  fprintf (fp, ", ");
		}
	    }
	}
      fprintf (fp, ")");
      if (scan_id->type == S_HEAP_SCAN
	  && (scan_id->scan_stats.batch_pages > 0 || scan_id->scan_stats.batch_pages_rowpath > 0
	      || scan_id->s.hsid.batch_why_not != NULL))
	{
	  /* the page batch (expr_batch.h): the pages it took and handed back are counted as the scan runs, so they are
	   * in the default trace, in a group of their own after the scan's -- the scan's own figures end the line as
	   * they do without it.  A parallel scan's workers count theirs on their own line, per worker
	   * (accumulative_trace_storage::dump_stats_text ()); the parent's counters stay 0.  The cause of the row path
	   * (last:, batch skipped:) is printed by default too, as a runtime diagnosis of the scan: so a trace-carrying
	   * answer changes when the batch's coverage changes, which a coverage commit re-blesses (CBRD-28184) */
	  if (scan_id->scan_stats.batch_pages > 0 || scan_id->scan_stats.batch_pages_rowpath > 0)
	    {
	      /* the last chunk's cause for the row path, kept on the scan (the plan is gone by now) */
	      const char *why = scan_id->s.hsid.batch_why_not;

	      fprintf (fp, " (batch pages: %llu (row path: %llu",
		       (unsigned long long int) scan_id->scan_stats.batch_pages,
		       (unsigned long long int) scan_id->scan_stats.batch_pages_rowpath);
	      if (scan_id->scan_stats.batch_pages_offpage > 0)
		{
		  /* of those, the pages handed over at a record whose visible version is not on the page */
		  fprintf (fp, ", at records off the page: %llu",
			   (unsigned long long int) scan_id->scan_stats.batch_pages_offpage);
		}
	      fprintf (fp, "%s%s))", (why != NULL && scan_id->scan_stats.batch_pages_rowpath > 0) ? ", last: " : "",
		       (why != NULL && scan_id->scan_stats.batch_pages_rowpath > 0) ? why : "");
	    }
	  else
	    {
	      fprintf (fp, " (batch skipped: %s)", scan_id->s.hsid.batch_why_not);
	    }
	}
      break;

    case S_INDX_SCAN:
    case S_PARALLEL_INDEX_SCAN:
      if (scan_id->scan_stats.read_ahead_pages != 0)
	{
	  fprintf (fp, ", readahead: %llu", (unsigned long long int) scan_id->scan_stats.read_ahead_pages);
	}
      fprintf (fp, ", readkeys: %llu, filteredkeys: %llu, rows: %llu",
	       (unsigned long long int) scan_id->scan_stats.read_keys,
	       (unsigned long long int) scan_id->scan_stats.qualified_keys,
	       (unsigned long long int) scan_id->scan_stats.key_qualified_rows);

      if (scan_id->scan_stats.covered_index == true)
	{
	  fprintf (fp, ", covered: true");
	}

      if (scan_id->scan_stats.min_max_only_scan == true)
	{
	  fprintf (fp, ", min_max_only: true");
	}

      if (scan_id->s.isid.need_count_only == true)
	{
	  fprintf (fp, ", count_only: true");
	}

      if (scan_id->scan_stats.multi_range_opt == true)
	{
	  fprintf (fp, ", mro: true");
	}

      if (scan_id->scan_stats.index_skip_scan == true)
	{
	  fprintf (fp, ", iss: true, skips: %llu", (unsigned long long int) scan_id->scan_stats.iss_skips);
	}

      if (scan_id->scan_stats.loose_index_scan == true)
	{
	  fprintf (fp, ", loose: true");
	}
      fprintf (fp, ")");

      if (scan_id->scan_stats.covered_index == false && scan_id->scan_stats.bitmap_heap == 0)
	{
	  fprintf (fp, " (lookup time: %d, rows: %llu)", TO_MSEC (scan_id->scan_stats.elapsed_lookup),
		   (unsigned long long int) scan_id->scan_stats.data_qualified_rows);
	}
      break;

    default:
      fprintf (fp, ")");
      break;
    }

  if (scan_id->scan_stats.oos_reads.fetches > 0)
    {
      /* only a scan that read OOS values shows it, as a part of the figures above */
      fprintf (fp, " (oos time: %d, fetch: %llu, ioread: %llu)", TO_MSEC (scan_id->scan_stats.oos_reads.elapsed),
	       (unsigned long long int) scan_id->scan_stats.oos_reads.fetches,
	       (unsigned long long int) scan_id->scan_stats.oos_reads.ioreads);
    }
}
#endif /* SERVER_MODE */

/*
 * scan_build_hash_list_scan () - build hash table from list
 *   return: SCAN_CODE (S_SUCCESS, S_END, S_ERROR)
 *   scan_id(in/out): Scan identifier
 *
 * Note: If an error occurs, S_ERROR is returned.
 */
static SCAN_CODE
scan_build_hash_list_scan (THREAD_ENTRY * thread_p, SCAN_ID * scan_id)
{
  LLIST_SCAN_ID *llsidp;
  SCAN_CODE qp_scan;
  QFILE_TUPLE_RECORD tplrec = QFILE_TUPLE_RECORD_INITIALIZER;
  HASH_SCAN_KEY *key;
  unsigned int hash_key;
  MHT_HLS_ENTRY *entry;
  TFTID tftid;

  llsidp = &scan_id->s.llsid;
  key = llsidp->hlsid.temp_key;

  while ((qp_scan = qfile_scan_list_next (thread_p, &llsidp->lsid, &tplrec, PEEK)) == S_SUCCESS)
    {
      /* fetch the values for the predicate from the tuple */
      if (scan_id->val_list)
	{
	  if (fetch_val_list (thread_p, llsidp->scan_pred.regu_list, scan_id->vd, NULL, NULL, &tplrec, PEEK) !=
	      NO_ERROR)
	    {
	      return S_ERROR;
	    }
	}
      scan_id->scan_stats.read_rows++;

      /* build key: XASL generation put the key pair's values in the domain they hash alike in */
      if (qdata_build_hscan_key (thread_p, scan_id->vd, llsidp->hlsid.build_regu_list, key) != NO_ERROR)
	{
	  return S_ERROR;
	}

      /* make hash key */
      hash_key = qdata_hash_scan_key (key, llsidp->hlsid.hash_list_scan_type);

      switch (llsidp->hlsid.hash_list_scan_type)
	{
	case HASH_METH_IN_MEM:
	  {
	    /* store the tuple in the table obstack */
	    entry = qdata_alloc_hscan_value (thread_p, llsidp->hlsid.memory.hash_table->heap_id, tplrec.tpl);
	    if (entry == NULL)
	      {
		return S_ERROR;
	      }
	    /* add to hash table */
	    if (mht_put_hls (llsidp->hlsid.memory.hash_table, (void *) &hash_key, entry) == NULL)
	      {
		return S_ERROR;
	      }
	  }
	  break;
	case HASH_METH_HYBRID:
	  {
	    /* store the tuple position in the table obstack */
	    entry = qdata_alloc_hscan_value_OID (thread_p, llsidp->hlsid.memory.hash_table->heap_id, &llsidp->lsid);
	    if (entry == NULL)
	      {
		return S_ERROR;
	      }
	    /* add to hash table */
	    if (mht_put_hls (llsidp->hlsid.memory.hash_table, (void *) &hash_key, entry) == NULL)
	      {
		return S_ERROR;
	      }
	  }
	  break;
	case HASH_METH_HASH_FILE:
	  /* curr_offset is int and tftid.offset is short. */
	  /* the offset is a position within a page(16K), so it can be stored as a short type. */
	  SET_TFTID (tftid, llsidp->lsid.curr_vpid.volid, llsidp->lsid.curr_vpid.pageid, llsidp->lsid.curr_offset);
	  /* add to hash table */
	  if (fhs_insert (thread_p, llsidp->hlsid.file.hash_table, (void *) &hash_key, &tftid) == NULL)
	    {
	      return S_ERROR;
	    }
	  break;
	default:
	  return S_ERROR;
	}
    }

  return qp_scan;
}

/*
 * scan_next_hash_list_scan () - The scan is moved to the next hash list scan item.
 *   return: SCAN_CODE (S_SUCCESS, S_END, S_ERROR)
 *   scan_id(in/out): Scan identifier
 *
 * Note: If there are no more scan items, S_END is returned. If an error occurs, S_ERROR is returned.
 */
static SCAN_CODE
scan_next_hash_list_scan (THREAD_ENTRY * thread_p, SCAN_ID * scan_id)
{
  LLIST_SCAN_ID *llsidp;
  SCAN_CODE qp_scan;
  DB_LOGICAL ev_res;
  QFILE_TUPLE_RECORD tplrec = QFILE_TUPLE_RECORD_INITIALIZER;
  QFILE_TUPLE tpl = NULL;

  llsidp = &scan_id->s.llsid;

  /* the probed tuples are copies of list_id tuples; retarget the slot only through the setter */
  qfile_slot_set_layout (&tplrec, &llsidp->list_id->type_list);

  while ((qp_scan = scan_hash_probe_next (thread_p, scan_id, &tpl)) == S_SUCCESS)
    {
      qfile_slot_set_tuple_ptr (&tplrec, tpl, 0);

      /* fetch the values for the predicate from the tuple */
      if (scan_id->val_list)
	{
	  if (fetch_val_list (thread_p, llsidp->scan_pred.regu_list, scan_id->vd, NULL, NULL, &tplrec, PEEK) !=
	      NO_ERROR)
	    {
	      return S_ERROR;
	    }
	}

      scan_id->scan_stats.read_rows++;

      /* evaluate the predicate to see if the tuple qualifies */
      ev_res = V_TRUE;
      if (llsidp->scan_pred.pr_eval_fnc && llsidp->scan_pred.pred_expr)
	{
	  ev_res = (*llsidp->scan_pred.pr_eval_fnc) (thread_p, llsidp->scan_pred.pred_expr, scan_id->vd, NULL);
	  if (ev_res == V_ERROR)
	    {
	      return S_ERROR;
	    }
	}

      if (scan_id->qualification == QPROC_QUALIFIED)
	{
	  if (ev_res != V_TRUE)	/* V_FALSE || V_UNKNOWN */
	    {
	      continue;		/* not qualified, continue to the next tuple */
	    }
	}
      else if (scan_id->qualification == QPROC_NOT_QUALIFIED)
	{
	  if (ev_res != V_FALSE)	/* V_TRUE || V_UNKNOWN */
	    {
	      continue;		/* qualified, continue to the next tuple */
	    }
	}
      else if (scan_id->qualification == QPROC_QUALIFIED_OR_NOT)
	{
	  if (ev_res == V_TRUE)
	    {
	      scan_id->qualification = QPROC_QUALIFIED;
	    }
	  else if (ev_res == V_FALSE)
	    {
	      scan_id->qualification = QPROC_NOT_QUALIFIED;
	    }
	  else			/* V_UNKNOWN */
	    {
	      /* nop */
	      ;
	    }
	}
      else
	{			/* invalid value; the same as QPROC_QUALIFIED */
	  if (ev_res != V_TRUE)	/* V_FALSE || V_UNKNOWN */
	    {
	      continue;		/* not qualified, continue to the next tuple */
	    }
	}

      scan_id->scan_stats.qualified_rows++;

      /* fetch the rest of the values from the tuple */
      if (scan_id->val_list)
	{
	  if (fetch_val_list (thread_p, llsidp->rest_regu_list, scan_id->vd, NULL, NULL, &tplrec, PEEK) != NO_ERROR)
	    {
	      return S_ERROR;
	    }
	}

      if (llsidp->tplrecp)
	{
	  qfile_slot_set_tuple_ptr_and_layout (llsidp->tplrecp, tplrec.tpl, tplrec.size, tplrec.type_list);	/* output record: carry the binding too */
	}

      return S_SUCCESS;
    }

  return qp_scan;
}

/*
 * scan_hash_probe_next () - The scan is moved to the next hash list scan item.
 *   return: SCAN_CODE (S_SUCCESS, S_END, S_ERROR)
 *   scan_id(in/out): Scan identifier
 *
 * Note: If there are no more scan items, S_END is returned. If an error occurs, S_ERROR is returned.
 */
static SCAN_CODE
scan_hash_probe_next (THREAD_ENTRY * thread_p, SCAN_ID * scan_id, QFILE_TUPLE * tuple)
{
  LLIST_SCAN_ID *llsidp;
  QFILE_LIST_SCAN_ID *scan_id_p;
  HASH_SCAN_KEY *key;
  unsigned int hash_key;
  MHT_HLS_ENTRY *entry;
  QFILE_TUPLE_SIMPLE_POS *simple_pos;
  QFILE_TUPLE_POSITION tuple_pos;
  QFILE_TUPLE_RECORD tplrec = QFILE_TUPLE_RECORD_INITIALIZER;
  EH_SEARCH eh_search;
  TFTID result;

  llsidp = &scan_id->s.llsid;
  key = llsidp->hlsid.temp_key;
  scan_id_p = &llsidp->lsid;

  if (scan_id_p->position == S_BEFORE)
    {
      /* build key */
      if (qdata_build_hscan_key (thread_p, scan_id->vd, llsidp->hlsid.probe_regu_list, key) != NO_ERROR)
	{
	  return S_ERROR;
	}
      /* make hash key */
      hash_key = qdata_hash_scan_key (key, llsidp->hlsid.hash_list_scan_type);
      llsidp->hlsid.curr_hash_key = hash_key;

      switch (llsidp->hlsid.hash_list_scan_type)
	{
	case HASH_METH_IN_MEM:
	case HASH_METH_HYBRID:
	  /* init curr_hash_entry */
	  llsidp->hlsid.memory.curr_hash_entry = NULL;
	  /* get value from hash table */
	  entry =
	    mht_get_hls (llsidp->hlsid.memory.hash_table, (void *) &hash_key, &llsidp->hlsid.memory.curr_hash_entry);
	  if (entry == NULL)
	    {
	      return S_END;
	    }
	  if (llsidp->hlsid.hash_list_scan_type == HASH_METH_IN_MEM)
	    {
	      *tuple = (QFILE_TUPLE) MHT_HLS_ENTRY_PAYLOAD (entry);
	    }
	  else if (llsidp->hlsid.hash_list_scan_type == HASH_METH_HYBRID)
	    {
	      simple_pos = (QFILE_TUPLE_SIMPLE_POS *) MHT_HLS_ENTRY_PAYLOAD (entry);
	      MAKE_TUPLE_POSTION (tuple_pos, simple_pos, scan_id_p);
	      if (qfile_jump_scan_tuple_position (thread_p, scan_id_p, &tuple_pos, &tplrec, PEEK) != S_SUCCESS)
		{
		  return S_ERROR;
		}
	      *tuple = tplrec.tpl;
	    }
	  else
	    {
	      return S_ERROR;
	    }
	  scan_id_p->position = S_ON;
	  return S_SUCCESS;

	case HASH_METH_HASH_FILE:
	  /* init curr_oid and get value from hash table */
	  eh_search = fhs_search (thread_p, &llsidp->hlsid, &result);
	  switch (eh_search)
	    {
	    case EH_KEY_FOUND:
	      MAKE_TFTID_TO_TUPLE_POSTION (tuple_pos, result, scan_id_p);
	      if (qfile_jump_scan_tuple_position (thread_p, scan_id_p, &tuple_pos, &tplrec, PEEK) != S_SUCCESS)
		{
		  return S_ERROR;
		}
	      *tuple = tplrec.tpl;
	      scan_id_p->position = S_ON;
	      return S_SUCCESS;
	    case EH_KEY_NOTFOUND:
	      return S_END;
	    case EH_ERROR_OCCURRED:
	    default:
	      return S_ERROR;
	    }
	  break;
	default:
	  return S_ERROR;
	}
    }
  else if (scan_id_p->position == S_ON)
    {
      switch (llsidp->hlsid.hash_list_scan_type)
	{
	case HASH_METH_IN_MEM:
	case HASH_METH_HYBRID:
	  entry =
	    mht_get_next_hls (llsidp->hlsid.memory.hash_table,
			      (void *) &llsidp->hlsid.curr_hash_key, &llsidp->hlsid.memory.curr_hash_entry);
	  if (entry == NULL)
	    {
	      if (llsidp->hlsid.hash_list_scan_type == HASH_METH_HYBRID)
		{
		  qmgr_free_old_page_and_init (thread_p, scan_id_p->curr_pgptr, scan_id_p->list_id.tfile_vfid);
		}
	      scan_id_p->position = S_AFTER;
	      return S_END;
	    }
	  if (llsidp->hlsid.hash_list_scan_type == HASH_METH_IN_MEM)
	    {
	      *tuple = (QFILE_TUPLE) MHT_HLS_ENTRY_PAYLOAD (entry);
	    }
	  else if (llsidp->hlsid.hash_list_scan_type == HASH_METH_HYBRID)
	    {
	      simple_pos = (QFILE_TUPLE_SIMPLE_POS *) MHT_HLS_ENTRY_PAYLOAD (entry);
	      MAKE_TUPLE_POSTION (tuple_pos, simple_pos, scan_id_p);
	      if (qfile_jump_scan_tuple_position (thread_p, scan_id_p, &tuple_pos, &tplrec, PEEK) != S_SUCCESS)
		{
		  return S_ERROR;
		}
	      *tuple = tplrec.tpl;
	    }
	  else
	    {
	      return S_ERROR;
	    }
	  return S_SUCCESS;

	case HASH_METH_HASH_FILE:
	  eh_search = fhs_search_next (thread_p, &llsidp->hlsid, &result);
	  switch (eh_search)
	    {
	    case EH_KEY_FOUND:
	      MAKE_TFTID_TO_TUPLE_POSTION (tuple_pos, result, scan_id_p);
	      if (qfile_jump_scan_tuple_position (thread_p, scan_id_p, &tuple_pos, &tplrec, PEEK) != S_SUCCESS)
		{
		  return S_ERROR;
		}
	      *tuple = tplrec.tpl;
	      return S_SUCCESS;
	    case EH_KEY_NOTFOUND:
	      qmgr_free_old_page_and_init (thread_p, scan_id_p->curr_pgptr, scan_id_p->list_id.tfile_vfid);
	      scan_id_p->position = S_AFTER;
	      return S_END;
	    case EH_ERROR_OCCURRED:
	    default:
	      return S_ERROR;
	    }
	  return S_END;
	default:
	  return S_ERROR;
	}
    }
  else if (scan_id_p->position == S_AFTER)
    {
      return S_END;
    }
  else
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_UNKNOWN_CRSPOS, 0);
      return S_ERROR;
    }

  /* Can't reach here */
  return S_ERROR;
}

/*
 * check_hash_list_scan () - Check if hash list scan is possible
 *   return: int  1: in-memory 2: hybrid in-memory
 *   llsidp (in): list scan id pointer
 *   node :
 *      1. count of tuple of list file > 0
 *      2. list file size check
 *      3. regu_list_build, regu_list_probe is not null
 *      4. The number of probe regu_var and build regu match
 *      5. XASL generation found a domain each key pair hashes alike in (pt_decide_hash_list_keys)
 *      6. list file from dptr is not allowed
*/
static HASH_METHOD
check_hash_list_scan (THREAD_ENTRY * thread_p, LLIST_SCAN_ID * llsidp, int *val_cnt, int hash_list_scan_yn)
{
  int build_cnt;
  regu_variable_list_node *build, *probe;
  UINT64 mem_limit = prm_get_bigint_value (PRM_ID_MAX_HASH_LIST_SCAN_SIZE);
  HASH_METHOD method;

  assert (hash_list_scan_yn == 0 || hash_list_scan_yn == 1);
  /* no_hash_list_scan sql hint check, or key pairs XASL generation found no domain for */
  if (hash_list_scan_yn == 0)
    {
      return HASH_METH_NOT_USE;
    }

  /* regu_list_build, regu_list_probe is not null */
  if (llsidp->hlsid.build_regu_list == NULL || llsidp->hlsid.probe_regu_list == NULL)
    {
      return HASH_METH_NOT_USE;
    }

  build = llsidp->hlsid.build_regu_list;
  probe = llsidp->hlsid.probe_regu_list;

  for (build_cnt = 0; build && probe; build_cnt++)
    {
      build = build->next;
      probe = probe->next;
    }
  /* The number of probe regu_var and build regu match */
  if (build != NULL || probe != NULL)
    {
      return HASH_METH_NOT_USE;
    }
  *val_cnt = build_cnt;

  /* 6. list file from dptr is not allowed */
  /* Since dptr is searched after scan_open_scan, it is checked when llsidp->list_id->tuple_cnt <= 0 */

  /* list file size check */
  if (mem_limit == 0)
    {
      return HASH_METH_NOT_USE;
    }

  {
    workmem_query_account_t *acc = (thread_p != NULL) ? rtmem_heap_get_account (thread_p->private_heap_id) : NULL;
    const QFILE_LIST_ID *list_id = llsidp->list_id;
    UINT64 want_bytes = mem_limit;
    if (list_id != NULL && list_id->tuple_cnt > 0 && list_id->tuple_cnt <= INT_MAX)
      {
	/* the size of the table is known: no more than the largest of the methods takes */
	want_bytes = MIN (want_bytes, (UINT64) mht_hls_slot_count ((int) list_id->tuple_cnt) * sizeof (MHT_HLS_SLOT)
			  + qdata_hash_scan_heap_bytes (list_id, HASH_METH_IN_MEM));
      }
    size_t grant_bytes = workmem_area_acquire (&llsidp->hlsid.wm_area, true, true, 0, (size_t) want_bytes, acc);
    /* With grant_bytes == 0, qdata_hash_scan_method selects HASH_METH_HASH_FILE (no work memory needed). */
    method = qdata_hash_scan_method (llsidp->list_id, (UINT64) grant_bytes);
    if (method == HASH_METH_NOT_USE || method == HASH_METH_HASH_FILE)
      {
	workmem_area_release (&llsidp->hlsid.wm_area);
      }
    return method;
  }
}
