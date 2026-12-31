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
 * XASL (eXtented Access Specification Language) interpreter internal
 * definitions.
 * For a brief description of ASL principles see "Access Path Selection in a
 * Relational Database Management System" by P. Griffiths Selinger et al
 */

#ifndef _QUERY_EXECUTOR_H_
#define _QUERY_EXECUTOR_H_

#ident "$Id$"

#if !defined (SERVER_MODE) && !defined (SA_MODE)
#error Belongs to server module
#endif /* !defined (SERVER_MODE) && !defined (SA_MODE) */

#include "dbtype_def.h"
#include "query_list.h"
#include "system.h"
#include "thread_compat.hpp"

#include <time.h>

// forward definitions
struct buildlist_proc_node;
struct DOMAIN_COMPARE;
struct func_pred;
struct function_node;
struct pred_expr_with_context;
struct qfile_list_id;
struct qfile_tuple_record;
class regu_variable_node;
struct tp_domain;
struct valptr_list_node;
struct xasl_node;
struct xasl_state;
struct access_spec_node;
struct qdata_class_stats_memo;
using XASL_STATE = xasl_state;

#define QEXEC_NULL_COMMAND_ID   -1	/* Invalid command identifier */

typedef enum
{
  TOPN_SUCCESS,
  TOPN_OVERFLOW,
  TOPN_FAILURE
} TOPN_STATUS;

struct topn_tuples;
typedef struct topn_tuples TOPN_TUPLES;

typedef struct upddel_class_instances_lock_info UPDDEL_CLASS_INSTANCE_LOCK_INFO;
struct upddel_class_instances_lock_info
{
  OID class_oid;
  bool instances_locked;
};

typedef struct val_descr VAL_DESCR;
struct val_descr
{
  const DB_VALUE *dbval_ptr;	/* Array of values; the server neither copies nor changes a bound value (CBRD-27583, design 5) */
  int dbval_cnt;		/* Value Count */
  DB_DATETIME sys_datetime;
  DB_TIMESTAMP sys_epochtime;
  int sys_tz_offset_mins;	/* db_sys_timezone () of this execution, once sys_tz_offset_set */
  bool sys_tz_offset_set;	/* set by the first TZ_OFFSET this vd evaluates (fetch_op_tz_offset ()): written while
				 * the query runs, so a vd that threads share read-only must not reach TZ_OFFSET; a
				 * worker that evaluates it has its own copy (qexec_deep_copy_xasl_state ()) */
  long lrand;
  double drand;
  XASL_STATE *xasl_state;	/* XASL_STATE pointer */
  bool evaluating_default = false;	/* a DEFAULT is being evaluated (qexec_eval_default_expr): a clock it reads is
					 * the statement clock */
  qdata_class_stats_memo *class_stats_memo;	/* the class statistics this execution read, by class */
};				/* Value Descriptor */

// XASL_STATE
typedef struct xasl_state XASL_STATE;
struct xasl_state
{
  VAL_DESCR vd;			/* Value Descriptor */
  QUERY_ID query_id;		/* Query associated with XASL */
  struct rtmem_query_ctx *qctx;	/* the context of query_id, alive as long as the state; NULL when it has none */
  int qp_xasl_line;		/* Error line */
  xasl_node *xasl;		/* the root of the XASL tree run under this state, whose CTEs a parallel scan's workers
				 * read (parallel_scan::pre_execution_info::capture_cte_lists ()) */
  struct qfile_list_cache_holder **sub_cache_holders;	/* the result-cache entries of QUERY_CACHE subqueries this
							 * execution started to use; the list of qexec_execute_query (),
							 * shared by every copy of the state, ended when it ends */
};

extern bool qexec_set_internal_lob_stream_output (xasl_node * xasl, bool to_client);
extern qfile_list_id *qexec_execute_query (THREAD_ENTRY * thread_p, xasl_node * xasl, int dbval_cnt,
					   const DB_VALUE * dbval_ptr, QUERY_ID query_id);
extern void qexec_set_expr_share_spec (xasl_node * xasl, access_spec_node * spec);
extern int qexec_execute_mainblock (THREAD_ENTRY * thread_p, xasl_node * xasl, xasl_state * xstate,
				    UPDDEL_CLASS_INSTANCE_LOCK_INFO * p_class_instance_lock_info);
extern int qexec_execute_subquery_for_result_cache (THREAD_ENTRY * thread_p, xasl_node * xasl, xasl_state * xstate);
extern int qexec_start_mainblock_iterations (THREAD_ENTRY * thread_p, xasl_node * xasl, xasl_state * xstate);
extern int qexec_clear_xasl (THREAD_ENTRY * thread_p, xasl_node * xasl, bool is_final, bool for_parallel_aptr);
extern void qexec_clear_worker_xasl (THREAD_ENTRY * thread_p, xasl_node * xasl_tree, xasl_node * xasl);
extern void qexec_clear_topn_items (THREAD_ENTRY * thread_p, xasl_node * xasl);
extern int qexec_clear_pred_context (THREAD_ENTRY * thread_p, pred_expr_with_context * pred_filter,
				     bool dealloc_dbvalues);
extern int qexec_clear_func_pred (THREAD_ENTRY * thread_p, func_pred * pred_filter);
extern int qexec_clear_partition_expression (THREAD_ENTRY * thread_p, regu_variable_node * expr, bool dealloc_dbvalues);
extern int qexec_clear_xasl_for_parallel_aptr (THREAD_ENTRY * thread_p, xasl_node * xasl, bool is_final);
#if defined (SERVER_MODE)
extern void qexec_end_scans_after_exception (THREAD_ENTRY * thread_p, xasl_node * xasl);
extern void qexec_end_jobs_after_exception (THREAD_ENTRY * thread_p, xasl_node * xasl);
#endif /* SERVER_MODE */
extern qfile_list_id *qexec_get_xasl_list_id (xasl_node * xasl);
/* merge join primitives shared with the parallel merge (px_merge_join) */
extern DB_VALUE_COMPARE_RESULT qexec_cmp_tpl_vals_merge (THREAD_ENTRY * thread_p, QFILE_TUPLE_RECORD * left,
							 int *left_ind, tp_domain ** left_dom,
							 QFILE_TUPLE_RECORD * rght, int *rght_ind,
							 tp_domain ** rght_dom, int tval_cnt,
							 const DOMAIN_COMPARE * compares, const VAL_DESCR * vd);

/* one input side (outer or inner) of an inner merge */
typedef struct qexec_merge_side QEXEC_MERGE_SIDE;
struct qexec_merge_side
{
  QFILE_LIST_ID *list_id;
  QFILE_LIST_SCAN_ID sid;
  QFILE_TUPLE_RECORD tplrec;
  int *indp;			/* merge column positions, borrowed from QFILE_LIST_MERGE_INFO */
  tp_domain **domp;
  char **valp;
  int *lenp;			/* 0 == NULL */
  int nvals;
  SCAN_CODE scan;		/* result of the last scan move */
};

extern int qexec_merge_side_init (THREAD_ENTRY * thread_p, QEXEC_MERGE_SIDE * side, QFILE_LIST_ID * list_id, int *indp,
				  int nvals);
extern void qexec_merge_side_clear (THREAD_ENTRY * thread_p, QEXEC_MERGE_SIDE * side);
extern void qexec_merge_side_pvals (QEXEC_MERGE_SIDE * side);
extern SCAN_CODE qexec_merge_side_next (THREAD_ENTRY * thread_p, QEXEC_MERGE_SIDE * side);
extern SCAN_CODE qexec_merge_side_prev (THREAD_ENTRY * thread_p, QEXEC_MERGE_SIDE * side);
extern SCAN_CODE qexec_merge_side_jump (THREAD_ENTRY * thread_p, QEXEC_MERGE_SIDE * side, QFILE_TUPLE_POSITION * pos);
extern SCAN_CODE qexec_merge_side_skip_null_keys (THREAD_ENTRY * thread_p, QEXEC_MERGE_SIDE * side);
extern DB_VALUE_COMPARE_RESULT qexec_merge_side_cmp (THREAD_ENTRY * thread_p, QEXEC_MERGE_SIDE * outer,
						     QEXEC_MERGE_SIDE * inner,
						     const DOMAIN_COMPARE * compares, const VAL_DESCR * vd);
extern SCAN_CODE qexec_merge_group_forward (THREAD_ENTRY * thread_p, QFILE_LIST_ID * list_idp,
					    QFILE_LIST_MERGE_INFO * merge_infop, QFILE_TUPLE_RECORD * tplrec,
					    QEXEC_MERGE_SIDE * outer, QEXEC_MERGE_SIDE * inner, int group_cnt,
					    int *cnt_out, DB_VALUE_COMPARE_RESULT * val_cmp,
					    const DOMAIN_COMPARE * compares, const VAL_DESCR * vd);
extern int qexec_merge_group_backward (THREAD_ENTRY * thread_p, QFILE_LIST_ID * list_idp,
				       QFILE_LIST_MERGE_INFO * merge_infop, QFILE_TUPLE_RECORD * tplrec,
				       QEXEC_MERGE_SIDE * outer, QEXEC_MERGE_SIDE * inner, int group_cnt);

/* optional caller hooks of qexec_merge_inner_loop; NULL hooks == the plain serial merge */
typedef struct qexec_merge_hooks QEXEC_MERGE_HOOKS;
struct qexec_merge_hooks
{
  /* called right after a side moved to a new tuple outside a key-group walk; S_END ends the merge normally,
   * S_ERROR aborts it */
  SCAN_CODE (*after_advance) (THREAD_ENTRY * thread_p, QEXEC_MERGE_SIDE * side, void *arg);
  /* polled at the top of every loop iteration; true aborts the merge */
  bool (*should_stop) (THREAD_ENTRY * thread_p, void *arg);
  void *arg;
};

extern int qexec_merge_inner_loop (THREAD_ENTRY * thread_p, QFILE_LIST_ID * list_idp,
				   QFILE_LIST_MERGE_INFO * merge_infop, QFILE_TUPLE_RECORD * tplrec,
				   QEXEC_MERGE_SIDE * outer, QEXEC_MERGE_SIDE * inner,
				   const DOMAIN_COMPARE * compares, const VAL_DESCR * vd,
				   const QEXEC_MERGE_HOOKS * hooks);
extern xasl_state *qexec_deep_copy_xasl_state (THREAD_ENTRY * thread_p, xasl_state * xasl_state);
extern void qexec_free_xasl_state (THREAD_ENTRY * thread_p, xasl_state * xasl_state);
extern int qexec_check_limit_clause (THREAD_ENTRY * thread_p, xasl_node * xasl, xasl_state * xasl_state,
				     bool * empty_result);
extern void qexec_clear_function_tmp_obj (function_node * funcp);
#if defined(CUBRID_DEBUG)
extern void get_xasl_dumper_linked_in ();
#endif

extern int qexec_clear_list_cache_by_class (THREAD_ENTRY * thread_p, const OID * class_oid);

#if defined(CUBRID_DEBUG)
extern bool qdump_check_xasl_tree (xasl_node * xasl);
#endif /* CUBRID_DEBUG */

extern int qexec_get_tuple_column_value (QFILE_TUPLE_RECORD * tplrec, int index, DB_VALUE * valp, tp_domain * domain);
extern int qexec_insert_tuple_into_list (THREAD_ENTRY * thread_p, qfile_list_id * list_id,
					 valptr_list_node * outptr_list, val_descr * vd, qfile_tuple_record * tplrec);
extern void qexec_replace_prior_regu_vars_prior_expr (THREAD_ENTRY * thread_p, regu_variable_node * regu,
						      xasl_node * xasl, xasl_node * connect_by_ptr);
extern SCAN_CODE qexec_execute_scan_ptr (THREAD_ENTRY * thread_p, xasl_node * xasl, XASL_STATE * xasl_state,
					 void *scan_func_ptr);
extern bool qexec_block_waits_per_row (const xasl_node * xasl);
extern SCAN_CODE qexec_reset_sa_inner_scan_block (THREAD_ENTRY * thread_p, xasl_node * inner);
extern void qexec_nl_batch_arm_worker (THREAD_ENTRY * thread_p, xasl_node * xasl, xasl_state * xasl_state);
extern bool qexec_nl_batch_flush_worker (xasl_node * xasl);
extern bool qexec_nl_batch_holds_across (const xasl_node * xasl);
extern void qexec_nl_batch_free_chain (THREAD_ENTRY * thread_p, xasl_node * xasl);
extern void qexec_nl_batch_arm_phase2 (THREAD_ENTRY * thread_p, xasl_node * root, xasl_node * stage,
				       xasl_state * xasl_state);
extern void qexec_nl_batch_note_miss (void *arg);
extern int qexec_execute_dptr_list (THREAD_ENTRY * thread_p, xasl_node * dptr_list, xasl_state * xstate, bool truncate);
extern int qexec_execute_obj_fetch (THREAD_ENTRY * thread_p, xasl_node * xasl, xasl_state * xasl_state,
				    SCAN_OPERATION_TYPE scan_operation_type);
extern DB_LOGICAL qexec_eval_instnum_pred (THREAD_ENTRY * thread_p, xasl_node * xasl, xasl_state * xasl_state);
extern int qexec_end_one_iteration (THREAD_ENTRY * thread_p, xasl_node * xasl, xasl_state * xasl_state,
				    QFILE_TUPLE_RECORD * tplrec);
extern int qexec_update_connect_by_lists (THREAD_ENTRY * thread_p, xasl_node * xasl, xasl_state * xasl_state,
					  QFILE_TUPLE_RECORD * tplrec);
extern int qexec_analytic_eval_in_processing (THREAD_ENTRY * thread_p, xasl_node * xasl, xasl_state * xasl_state);
extern SCAN_CODE qexec_execute_scan_public (THREAD_ENTRY * thread_p, xasl_node * xasl, xasl_state * xasl_state,
					    QFILE_TUPLE_RECORD * ignore, void *next_scan_fnc_void);
extern int qexec_reopen_scan_for_hash_phase2 (THREAD_ENTRY * thread_p, xasl_node * xasl, access_spec_node * spec,
					      xasl_state * xasl_state);
extern void qexec_close_scan_for_hash_phase2 (THREAD_ENTRY * thread_p, access_spec_node * spec);
extern void qexec_clear_scan_all_lists (THREAD_ENTRY * thread_p, xasl_node * xasl_list);
extern int qexec_alloc_agg_hash_context_buildlist_xasl (THREAD_ENTRY * thread_p, xasl_node * xasl,
							XASL_STATE * xasl_state, bool not_use_membuf);
/* GROUP BY skip in a parallel scan (CBRD-27664): a worker's partial aggregates, handed to the leader's merge */
extern int qexec_gby_skip_open_worker (THREAD_ENTRY * thread_p, xasl_node * xasl, XASL_STATE * xasl_state);
extern int qexec_gby_skip_worker_row (THREAD_ENTRY * thread_p, xasl_node * xasl, XASL_STATE * xasl_state);
extern int qexec_gby_skip_end_worker (THREAD_ENTRY * thread_p, xasl_node * xasl, QFILE_LIST_ID *** runs, int *run_cnt,
				      INT64 * rows);
extern int qexec_gby_skip_adopt_runs (THREAD_ENTRY * thread_p, xasl_node * xasl, QFILE_LIST_ID ** runs, int run_cnt,
				      INT64 rows);
extern bool qexec_gby_skip_is_stopped (const xasl_node * xasl);
extern int qexec_hash_gby_agg_tuple_public (THREAD_ENTRY * thread_p, xasl_node * xasl, XASL_STATE * xasl_state,
					    QFILE_TUPLE_RECORD * tplrec, QFILE_TUPLE_DESCRIPTOR * tpldesc,
					    QFILE_LIST_ID * groupby_list, bool * output_tuple);
extern int qexec_setup_topn_proc (THREAD_ENTRY * thread_p, xasl_node * xasl, VAL_DESCR * vd);
extern TOPN_STATUS qexec_add_tuple_to_topn (THREAD_ENTRY * thread_p, TOPN_TUPLES * topn_items,
					    QFILE_TUPLE_DESCRIPTOR * tpldescr);
extern int qexec_topn_tuples_to_list_id (THREAD_ENTRY * thread_p, xasl_node * xasl, XASL_STATE * xasl_state,
					 bool is_final, QFILE_LIST_ID * merged_results);
extern bool qexec_batch_eligible (const xasl_node * xasl);

/* the hash GROUP BY of a BUILDLIST block as a page batch's blocking node (expr_batch.h) */
struct expr_chunk_node;
struct expr_batch_plan;
struct expr_batch;
struct expr_batch_gby_map;
struct scan_batch_project;
typedef struct qexec_batch_gby QEXEC_BATCH_GBY;
extern struct expr_batch_gby_map *qexec_batch_gby_map_create (THREAD_ENTRY * thread_p, xasl_node * xasl,
							      val_descr * vd, const char **why_not);
extern void qexec_batch_gby_map_destroy (THREAD_ENTRY * thread_p, struct expr_batch_gby_map *map);
/* can the block's heap scan run its filter a chunk at a time while its rows go on one by one? */
extern bool qexec_batch_filter_eligible (const xasl_node * xasl);
extern QEXEC_BATCH_GBY *qexec_batch_gby_create (THREAD_ENTRY * thread_p, xasl_node * xasl, val_descr * vd,
						const struct scan_batch_project *row,
						QFILE_LIST_ID * (*list) (void *arg), void (*sync) (void *arg),
						void *arg);
extern void qexec_batch_gby_destroy (THREAD_ENTRY * thread_p, QEXEC_BATCH_GBY * gby);
extern int qexec_batch_gby_consume (THREAD_ENTRY * thread_p, struct expr_chunk_node *node,
				    struct expr_batch_plan *plan, struct expr_batch *batch);

#endif /* _QUERY_EXECUTOR_H_ */
