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
 * px_scan_checker.cpp - module that checks whether parallel scan is possible.
 */

#include "px_scan_checker.hpp"
#include "px_scan_instnum.hpp"
#include "px_sp_eligibility.hpp"

#include "dbtype_def.h"
#include "error_manager.h"
#include "regu_var.hpp"
#include "storage_common.h"
#include "xasl_predicate.hpp"
#include "xasl.h"
#include "xasl_aggregate.hpp"
#include "xasl_analytic.hpp"
#include <unordered_map>
#include <unordered_set>

// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

namespace parallel_scan
{
  /* modes: list_merge (fast, workers merge partial lists) | row_by_row (fallback) | buildvalue_opt (agg-only selects; blocked by ROWNUM in row_by_row). */

  using possible_flags = uint32_t;
  const possible_flags CANNOT_PARALLEL_SCAN = 0x1 << 0;
  const possible_flags CANNOT_LIST_MERGE = 0x1 << 1;
  const possible_flags CANNOT_BUILDVALUE_OPT = 0x1 << 2;
  /* the checked part calls an SP not declared PARALLEL_ENABLE or a method: a px worker cannot
   * run it, since its callbacks to the client are never answered (CBRD-27596) */
  const possible_flags CANNOT_RUN_IN_WORKER = 0x1 << 3;
  /* survives a subquery boundary: a subquery that reads or writes the session state keeps the
   * scan serial as the same access in the block itself does */
  const possible_flags SESSION_STATE_ACCESS = 0x1 << 4;
  const possible_flags SUBQUERY_BLOCKERS = CANNOT_RUN_IN_WORKER | SESSION_STATE_ACCESS;
  /* set with CANNOT_LIST_MERGE by every reason for it but one: an SP not declared PARALLEL_ENABLE written in the
   * output list. A worker with a helper connection can call that one, so a block with CANNOT_LIST_MERGE alone has
   * its list built and merged by the workers when they have helper connections
   * (ACCESS_SPEC_FLAG_PARALLEL_HELPER_MERGES). */
  const possible_flags CANNOT_LIST_MERGE_WITH_HELPER = 0x1 << 5;
  const possible_flags NEVER_LIST_MERGE = CANNOT_LIST_MERGE | CANNOT_LIST_MERGE_WITH_HELPER;
  /* The helper connections are worth taking for an SP of the output list or of an aggregate argument only when
   * the scan is expected to give it this many rows. They take time to come, and a statement that the SP runs
   * cannot take any while this scan holds them: with a few rows the thread that opened the scan calls the SP, as
   * before. As QO_PARALLEL_DRIVE_MIN_ROWS (query_planner.c). */
  const double HELPER_MERGES_MIN_ROWS = 256.0;

  static bool
  is_buildvalue_opt_supported_function (FUNC_CODE function)
  {
    switch (function)
      {
      case PT_COUNT_STAR:
      case PT_COUNT:
      case PT_MIN:
      case PT_MAX:
      case PT_SUM:
      case PT_AVG:
      case PT_STDDEV:
      case PT_STDDEV_POP:
      case PT_STDDEV_SAMP:
      case PT_VARIANCE:
      case PT_VAR_POP:
      case PT_VAR_SAMP:
      case PT_AGG_BIT_AND:
      case PT_AGG_BIT_OR:
      case PT_AGG_BIT_XOR:
      case PT_JSON_ARRAYAGG:
      case PT_JSON_OBJECTAGG:
      case PT_GROUP_CONCAT:
      case PT_MEDIAN:
      case PT_PERCENTILE_CONT:
      case PT_PERCENTILE_DISC:
      case PT_CUME_DIST:
      case PT_PERCENT_RANK:
	return true;
      default:
	return false;
      }
  }

  /* thread-local cache: memoizes check results and breaks circular XASL refs. */
  thread_local std::unordered_map<XASL_NODE *, possible_flags> xasl_check_cache[2];

  /* An SP not declared PARALLEL_ENABLE keeps a scan serial, because a worker cannot answer its callbacks. One place
   * is left to the server: the predicates of the block's own scan that its workers evaluate (where_pred of its
   * spec: the data filter of a heap or index scan, the predicate of a list scan; and if_pred of the block). With
   * a helper connection for each worker they can, so there the SP does not set CANNOT_PARALLEL_SCAN and the block
   * is noted in xasl_needs_helper, for ACCESS_SPEC_FLAG_PARALLEL_NEEDS_HELPER. Anywhere else (an aggregate
   * argument, the output list, a key filter, a subquery of the predicate, the scans the block joins) nothing
   * changes.
   *   spec_owner_block: the block whose specs are being checked
   *   spec_pred_block: that block, while one of those predicates is being checked */
  thread_local XASL_NODE *spec_owner_block = nullptr;
  thread_local XASL_NODE *spec_pred_block = nullptr;
  thread_local std::unordered_set<XASL_NODE *> xasl_needs_helper;
  /* An SP not declared PARALLEL_ENABLE in an aggregate argument of a BUILDVALUE block keeps the workers from
   * aggregating (ACCESS_SPEC_FLAG_BUILDVALUE_OPT). With helper connections they can call it, so such a block is
   * noted in xasl_helper_aggregates when nothing else keeps them from it, for
   * ACCESS_SPEC_FLAG_PARALLEL_HELPER_MERGES.
   *   agg_arg_sp: where to note such an SP, while the aggregate arguments of a block are being checked */
  thread_local bool *agg_arg_sp = nullptr;
  thread_local std::unordered_set<XASL_NODE *> xasl_helper_aggregates;
  /* An SP not declared PARALLEL_ENABLE in the data filter of a scan the block joins (a scan of its scan_ptr chain)
   * is called by the thread that runs that scan: a worker of the block's own scan when the workers build the list
   * or the value, the thread that opened the block when it gathers their rows one by one. With helper connections
   * the workers can call it, so such a block is noted in xasl_needs_helper as above and in xasl_helper_joins: its
   * scan goes parallel only in a mode where the workers run the joined scans. The same for if_pred of a joined
   * scan.
   *   joined_scan_block: the block, while the scans it joins are being checked
   *   spec_pred_joined: spec_pred_block is set for the data filter of a joined scan */
  thread_local XASL_NODE *joined_scan_block = nullptr;
  thread_local bool spec_pred_joined = false;
  thread_local std::unordered_set<XASL_NODE *> xasl_helper_joins;
  /* A correlated subquery is run at every row by the thread that evaluates the expression it is written in. An SP
   * not declared PARALLEL_ENABLE in it counts as one written in that expression, and a worker with a helper
   * connection can call it as well. So where such an SP is left to the workers (the predicate of the block's own
   * scan, the data filter of a joined scan, the output list, an aggregate argument), a correlated subquery of the
   * block is too, if only such SPs keep it from a worker. To tell, it is checked once more with with_helper set,
   * under which they count for nothing. The results of the two checks are cached apart.
   *   checked_block: the block that check (XASL_NODE *) is checking */
  thread_local bool with_helper = false;
  thread_local XASL_NODE *checked_block = nullptr;

  /* the subquery is one that the block, or a scan it joins, runs at every row */
  static bool
  is_correlated_subquery_of (const XASL_NODE *block, const XASL_NODE *subquery)
  {
    for (const XASL_NODE *xaslp1 = block; xaslp1 != nullptr; xaslp1 = xaslp1->scan_ptr)
      {
	for (const XASL_NODE *xaslp2 = xaslp1->dptr_list; xaslp2 != nullptr; xaslp2 = xaslp2->next)
	  {
	    if (xaslp2 == subquery)
	      {
		return true;
	      }
	  }
      }
    return false;
  }

  /* the node is a scan that joined_scan_block joins itself, not a subquery under one */
  static bool
  is_joined_scan (const XASL_NODE *xasl)
  {
    if (joined_scan_block == nullptr)
      {
	return false;
      }
    for (XASL_NODE *xaslp = joined_scan_block->scan_ptr; xaslp != nullptr; xaslp = xaslp->scan_ptr)
      {
	if (xaslp == xasl)
	  {
	    return true;
	  }
      }
    return false;
  }

  /* the spec is one of such a scan */
  static bool
  is_joined_scan_spec (const ACCESS_SPEC_TYPE *spec)
  {
    if (joined_scan_block == nullptr)
      {
	return false;
      }
    for (XASL_NODE *xaslp = joined_scan_block->scan_ptr; xaslp != nullptr; xaslp = xaslp->scan_ptr)
      {
	for (ACCESS_SPEC_TYPE *specp = xaslp->spec_list; specp != nullptr; specp = specp->next)
	  {
	    if (specp == spec)
	      {
		return true;
	      }
	  }
      }
    return false;
  }

  /* cycle guard for the process_* recursion. */
  thread_local std::unordered_set<XASL_NODE *> xasl_processing_set;

  /* sibling_check results, one map per (is_outptr_list, leader_builds). A nested subquery is reached through
   * its regu and through its parent's aptr / dptr link, so without the cache deep nesting costs 2^depth. */
  thread_local std::unordered_map<XASL_NODE *, possible_flags> xasl_sibling_check_cache[8];

  static void set_flag (possible_flags &flags, possible_flags flag)
  {
    flags |= flag;
  }
  static bool is_flag_set (possible_flags flags, possible_flags flag)
  {
    return (flags & flag) != 0;
  }

  static bool
  has_nonlinked_dptr (const XASL_NODE *xasl)
  {
    for (const XASL_NODE *dptr = xasl->dptr_list; dptr != nullptr; dptr = dptr->next)
      {
	if (!XASL_IS_FLAGED (dptr, XASL_LINK_TO_REGU_VARIABLE))
	  {
	    return true;
	  }
      }
    return false;
  }


  using rv_list_node = struct regu_variable_list_node;

  /* prototypes */
  template <typename T, bool is_outptr_list>
  possible_flags check (T *arg);

  template <bool is_outptr_list>
  possible_flags check (REGU_VARIABLE *arg);
  template <bool is_outptr_list>
  possible_flags check (PRED_EXPR *arg);
  template <bool is_outptr_list>
  possible_flags check (rv_list_node *arg);
  template <bool is_outptr_list>
  possible_flags check (ARITH_TYPE *arg);
  template <bool is_outptr_list>
  possible_flags check (AGGREGATE_TYPE *arg);
  template <bool is_outptr_list>
  possible_flags check (PRED *arg);
  template <bool is_outptr_list>
  possible_flags check (EVAL_TERM *arg);
  template <bool is_outptr_list>
  possible_flags check (COMP_EVAL_TERM *arg);
  template <bool is_outptr_list>
  possible_flags check (ALSM_EVAL_TERM *arg);
  template <bool is_outptr_list>
  possible_flags check (LIKE_EVAL_TERM *arg);
  template <bool is_outptr_list>
  possible_flags check (RLIKE_EVAL_TERM *arg);
  template <bool is_outptr_list>
  possible_flags check (ACCESS_SPEC_TYPE *arg);
  template <bool is_outptr_list>
  possible_flags check (XASL_NODE *arg);
  template <bool is_outptr_list>
  possible_flags sibling_check (XASL_NODE *sibling, bool leader_builds = false);
  template <bool is_outptr_list>
  possible_flags sibling_check (ACCESS_SPEC_TYPE *arg);

  bool dptr_subtree_worker_safe (XASL_NODE *arg, bool is_scan_level);

  void process_xasl_node_recursive (XASL_NODE *arg);
  void process_xasl_node_recursive_force_cannot_parallel (XASL_NODE *arg, bool serialize_nested_parallel = false);

  /* the aggregates qdata_aggregate_accumulator_to_accumulator () combines */
  static bool
  is_combinable_function (FUNC_CODE function)
  {
    switch (function)
      {
      case PT_COUNT_STAR:
      case PT_COUNT:
      case PT_MIN:
      case PT_MAX:
      case PT_SUM:
      case PT_AVG:
      case PT_AGG_BIT_AND:
      case PT_AGG_BIT_OR:
      case PT_AGG_BIT_XOR:
      case PT_JSON_ARRAYAGG:
      case PT_JSON_OBJECTAGG:
      case PT_STDDEV:
      case PT_STDDEV_POP:
      case PT_STDDEV_SAMP:
      case PT_VARIANCE:
      case PT_VAR_POP:
      case PT_VAR_SAMP:
	return true;
      default:
	return false;
      }
  }

  /* a GROUP BY skip runs in parallel (CBRD-27664) when its workers' partial aggregates combine in the leader's key
   * order merge: every aggregate combines, its inputs are computable in a worker, and no group count stops the scan
   * (groupby_num, which runs serially and stops early). The scan direction does not matter: a worker's run ends when
   * its key goes back, and the merge compares keys in the GROUP BY order. */
  static bool
  is_groupby_skip_parallel (XASL_NODE *arg)
  {
    if (arg->type != BUILDLIST_PROC || arg->spec_list == nullptr || arg->spec_list->indexptr == nullptr
	|| !arg->spec_list->indexptr->groupby_skip)
      {
	return false;
      }
    const BUILDLIST_PROC_NODE &buildlist = arg->proc.buildlist;
    if (buildlist.groupby_list == nullptr || buildlist.g_grbynum_pred != nullptr)
      {
	return false;
      }
    possible_flags flags = check<false> (buildlist.g_scan_regu_list);
    for (AGGREGATE_TYPE *agg = buildlist.g_agg_list; agg != nullptr; agg = agg->next)
      {
	if (agg->option == Q_DISTINCT || !is_combinable_function (agg->function))
	  {
	    return false;
	  }
	flags |= check<false> (agg);
      }
    return !is_flag_set (flags, CANNOT_PARALLEL_SCAN) && !is_flag_set (flags, CANNOT_RUN_IN_WORKER);
  }

  /* the list keeps the scan order as its result order: the planner dropped ORDER BY, or the executor skips its sort
   * because after_iscan_list covers it. GROUP BY and DISTINCT sort anyway. */
  static bool
  is_scan_order_result (XASL_NODE *arg)
  {
    if (arg->type != BUILDLIST_PROC || arg->after_iscan_list == nullptr || arg->proc.buildlist.groupby_list != nullptr
	|| arg->option == Q_DISTINCT)
      {
	return false;
      }
    return arg->orderby_list == nullptr || qfile_is_sort_list_covered (arg->after_iscan_list, arg->orderby_list);
  }

  template <bool is_outptr_list>
  possible_flags check (REGU_VARIABLE *arg)
  {
    possible_flags result = 0, temp = 0;
    if (!arg)
      {
	return result;
      }

    if (arg->xasl)
      {
	/* a subquery of the predicate is not the predicate itself, nor is one of an aggregate argument the argument */
	XASL_NODE *saved_spec_pred_block = spec_pred_block;
	bool *saved_agg_arg_sp = agg_arg_sp;

	bool runs_with_helper = false;

	spec_pred_block = nullptr;
	agg_arg_sp = nullptr;
	temp = sibling_check<is_outptr_list> (arg->xasl);
	if (is_flag_set (temp, CANNOT_RUN_IN_WORKER) && !with_helper
	    && (saved_spec_pred_block != nullptr || saved_agg_arg_sp != nullptr || is_outptr_list)
	    && checked_block != nullptr && is_correlated_subquery_of (checked_block, arg->xasl))
	  {
	    with_helper = true;
	    possible_flags temp_with_helper = sibling_check<is_outptr_list> (arg->xasl);
	    with_helper = false;
	    if (!is_flag_set (temp_with_helper, CANNOT_RUN_IN_WORKER))
	      {
		/* only SPs keep it from a worker: as one written where the subquery is */
		temp = temp_with_helper;
		runs_with_helper = true;
		if (is_outptr_list)
		  {
		    set_flag (result, CANNOT_LIST_MERGE);
		  }
		else if (saved_spec_pred_block != nullptr)
		  {
		    xasl_needs_helper.insert (saved_spec_pred_block);
		    if (spec_pred_joined)
		      {
			xasl_helper_joins.insert (saved_spec_pred_block);
		      }
		  }
		else
		  {
		    *saved_agg_arg_sp = true;
		  }
	      }
	  }
	spec_pred_block = saved_spec_pred_block;
	agg_arg_sp = saved_agg_arg_sp;
	result |= temp & SESSION_STATE_ACCESS;
	if (is_flag_set (temp, CANNOT_PARALLEL_SCAN))
	  {
	    set_flag (result, CANNOT_PARALLEL_SCAN);
	  }
	/* the thread that evaluates this regu runs the whole subquery, so an SP or method in it
	 * counts as one written here (TYPE_SP below) */
	if (is_flag_set (temp, CANNOT_RUN_IN_WORKER))
	  {
	    set_flag (result, CANNOT_RUN_IN_WORKER);
	    set_flag (result, is_outptr_list ? NEVER_LIST_MERGE : CANNOT_PARALLEL_SCAN);
	  }
	else if (runs_with_helper)
	  {
	    set_flag (result, CANNOT_RUN_IN_WORKER);
	  }
      }

    switch (arg->type)
      {
      case TYPE_ATTR_ID:		/* fetch object attribute value */
      case TYPE_SHARED_ATTR_ID:
      case TYPE_CLASS_ATTR_ID:
	if (arg->value.attr_descr.type == DB_TYPE_OBJECT || arg->value.attr_descr.type == DB_TYPE_OID)
	  {
	    set_flag (result, CANNOT_PARALLEL_SCAN);
	  }
	break;
      case TYPE_CONSTANT:
      case TYPE_OID:
      case TYPE_DBVAL:
      case TYPE_POSITION:
      case TYPE_POS_VALUE:
      case TYPE_LIST_ID:
	break;
      case TYPE_ORDERBY_NUM:
      case TYPE_CLASSOID:
      case TYPE_REGUVAL_LIST:
	set_flag (result, CANNOT_PARALLEL_SCAN);
	break;
      case TYPE_INARITH:
      case TYPE_OUTARITH:
	temp = check<is_outptr_list> (arg->value.arithptr);
	result |= temp;
	break;
      case TYPE_SP:
	result |= check<is_outptr_list> (arg->value.sp_ptr->args);
	if (!px_sp_is_parallel_eligible (arg->value.sp_ptr->sig) && !with_helper)
	  {
	    /* SP not executable in child threads. It serializes the scan only outside the
	     * output list; qo_check_serial_select_list_expr () (query_planner.c) mirrors that.
	     * In the predicate of the block's own scan the server decides (xasl_needs_helper);
	     * the optimizer still costs that scan as serial. */
	    set_flag (result, CANNOT_RUN_IN_WORKER);
	    if (is_outptr_list)
	      {
		set_flag (result, CANNOT_LIST_MERGE);
	      }
	    else if (spec_pred_block != nullptr)
	      {
		xasl_needs_helper.insert (spec_pred_block);
		if (spec_pred_joined)
		  {
		    xasl_helper_joins.insert (spec_pred_block);
		  }
	      }
	    else if (agg_arg_sp != nullptr)
	      {
		*agg_arg_sp = true;
	      }
	    else
	      {
		set_flag (result, CANNOT_PARALLEL_SCAN);
	      }
	  }
	/* declared PARALLEL_ENABLE: executable in px workers, so it blocks nothing. In the
	 * output list that means the list-merge mode as well, where the workers evaluate
	 * outptr_list themselves - an order-sensitive SP there is a false declaration, and the
	 * trust model puts that on the declarer. */
	break;
      case TYPE_FUNC:
	if (arg->value.funcp->ftype == F_CLASS_OF)
	  {
	    /* reads the object's heap page */
	    set_flag (result, CANNOT_PARALLEL_SCAN);
	  }
	temp = check<is_outptr_list> (arg->value.funcp->operand);
	result |= temp;
	break;
      case TYPE_REGU_VAR_LIST:
	temp = check<is_outptr_list> (arg->value.regu_var_list);
	result |= temp & SUBQUERY_BLOCKERS;
	if (is_flag_set (temp, CANNOT_PARALLEL_SCAN))
	  {
	    set_flag (result, CANNOT_PARALLEL_SCAN);
	  }
	else
	  {
	    set_flag (result, NEVER_LIST_MERGE);
	  }
	break;
      default:
	set_flag (result, CANNOT_PARALLEL_SCAN);
	break;
      }

    return result;
  }

  template <bool is_outptr_list>
  possible_flags check (PRED_EXPR *arg)
  {
    if (!arg)
      {
	return 0;
      }
    switch (arg->type)
      {
      case T_PRED:
	return check<is_outptr_list> (&arg->pe.m_pred);
      case T_EVAL_TERM:
	return check<is_outptr_list> (&arg->pe.m_eval_term);
      case T_NOT_TERM:
	return check<is_outptr_list> (arg->pe.m_not_term);
      default:
	return 0;
      }
  }

  template <bool is_outptr_list>
  possible_flags check (rv_list_node *arg)
  {
    if (!arg)
      {
	return 0;
      }
    possible_flags result = 0;
    rv_list_node *curr = arg;
    while (curr)
      {
	result |= check<is_outptr_list> (&curr->value);
	curr = curr->next;
      }
    return result;
  }

  /* one aggregate: its operands, and the ratio of PERCENTILE_CONT/DISC, which is evaluated with them per row */
  template <bool is_outptr_list>
  possible_flags check (AGGREGATE_TYPE *arg)
  {
    possible_flags result = check<is_outptr_list> (arg->operands);
    if (arg->function == PT_PERCENTILE_CONT || arg->function == PT_PERCENTILE_DISC)
      {
	result |= check<is_outptr_list> (arg->info.percentile.percentile_reguvar);
      }
    return result;
  }

  template <bool is_outptr_list>
  possible_flags check (ARITH_TYPE *arg)
  {
    if (!arg)
      {
	return 0;
      }
    possible_flags result = 0;
    result |= check<is_outptr_list> (arg->leftptr);
    result |= check<is_outptr_list> (arg->rightptr);
    result |= check<is_outptr_list> (arg->thirdptr);
    result |= check<is_outptr_list> (arg->pred);
    /* also listed in qo_check_serial_block_expr () (query_planner.c) */
    if (arg->opcode == T_TRACE_STATS || arg->opcode == T_EVALUATE_VARIABLE || arg->opcode == T_DEFINE_VARIABLE
	|| regu_opcode_may_wait (arg->opcode))
      {
	set_flag (result, CANNOT_PARALLEL_SCAN);
      }
    if (arg->opcode == T_TRACE_STATS || arg->opcode == T_EVALUATE_VARIABLE || arg->opcode == T_DEFINE_VARIABLE)
      {
	set_flag (result, SESSION_STATE_ACCESS);
      }
    return result;
  }

  template <bool is_outptr_list>
  possible_flags check (PRED *arg)
  {
    if (!arg)
      {
	return 0;
      }
    possible_flags result = 0;
    result |= check<is_outptr_list> (arg->lhs);
    result |= check<is_outptr_list> (arg->rhs);
    return result;
  }

  template <bool is_outptr_list>
  possible_flags check (EVAL_TERM *arg)
  {
    if (!arg)
      {
	return 0;
      }
    switch (arg->et_type)
      {
      case T_COMP_EVAL_TERM:
	return check<is_outptr_list> (&arg->et.et_comp);
      case T_ALSM_EVAL_TERM:
	return check<is_outptr_list> (&arg->et.et_alsm);
      case T_LIKE_EVAL_TERM:
	return check<is_outptr_list> (&arg->et.et_like);
      case T_RLIKE_EVAL_TERM:
	return check<is_outptr_list> (&arg->et.et_rlike);
      default:
	return 0;
      }
  }

  template <bool is_outptr_list>
  possible_flags check (COMP_EVAL_TERM *arg)
  {
    if (!arg)
      {
	return 0;
      }
    possible_flags result = check<is_outptr_list> (arg->lhs) | check<is_outptr_list> (arg->rhs);
    if (arg->rel_op != R_EXISTS && ((arg->lhs != nullptr && arg->lhs->type == TYPE_LIST_ID)
				    || (arg->rhs != nullptr && arg->rhs->type == TYPE_LIST_ID)))
      {
	/* eval_set_list_cmp () sorts the subquery's list in place: not the list the leader shares with its workers */
	set_flag (result, CANNOT_PARALLEL_SCAN);
      }
    return result;
  }

  template <bool is_outptr_list>
  possible_flags check (ALSM_EVAL_TERM *arg)
  {
    if (!arg)
      {
	return 0;
      }
    return check<is_outptr_list> (arg->elem) | check<is_outptr_list> (arg->elemset);
  }

  template <bool is_outptr_list>
  possible_flags check (LIKE_EVAL_TERM *arg)
  {
    if (!arg)
      {
	return 0;
      }
    return check<is_outptr_list> (arg->src) | check<is_outptr_list> (arg->pattern) | check<is_outptr_list> (arg->esc_char);
  }

  template <bool is_outptr_list>
  possible_flags check (RLIKE_EVAL_TERM *arg)
  {
    if (!arg)
      {
	return 0;
      }
    return check<is_outptr_list> (arg->src) | check<is_outptr_list> (arg->pattern) | check<is_outptr_list>
	   (arg->case_sensitive);
  }

  template <>
  possible_flags check<false> (ACCESS_SPEC_TYPE *arg)
  {
    possible_flags result = 0;
    if (!arg)
      {
	return 0;
      }
    /* FOR UPDATE: the serial scan locks every row it reads, but workers open their scans without locks
     * (px_scan_task.cpp), so a FOR UPDATE spec keeps its scan serial (CBRD-27593). */
    if (ACCESS_SPEC_IS_FLAGED (arg, ACCESS_SPEC_FLAG_FOR_UPDATE))
      {
	set_flag (result, CANNOT_PARALLEL_SCAN);
	return result;
      }
    if (arg->type == TARGET_CLASS)
      {
	if (arg->access == ACCESS_METHOD_SEQUENTIAL)
	  {
	  }
	else if (arg->access == ACCESS_METHOD_INDEX)
	  {
	    if (ACCESS_SPEC_IS_FLAGED (arg, ACCESS_SPEC_FLAG_ONLY_MIN_MAX_SCAN))
	      {
		/* min/max agg scan emits no rows. */
		set_flag (result, CANNOT_PARALLEL_SCAN);
		return result;
	      }
	    if (arg->indexptr != NULL)
	      {
		/* ISS/ILS dynamically rewrites curr_keyno/key-ranges; conflicts with leaf-page cursor. */
		if (arg->indexptr->use_iss || arg->indexptr->ils_prefix_len > 0)
		  {
		    set_flag (result, CANNOT_PARALLEL_SCAN);
		  }

		/* the workers walk the leaf pages without the key limit, so any key limit keeps the scan serial. This
		 * includes the one made from a ROWNUM predicate or LIMIT, which drops that predicate. */
		if (arg->indexptr->key_info.key_limit_l != NULL || arg->indexptr->key_info.key_limit_u != NULL)
		  {
		    set_flag (result, CANNOT_PARALLEL_SCAN);
		  }

		/* orderby skip needs globally ordered traversal; a groupby skip, ascending or descending, merges
		 * its workers' partial aggregates in key order, which its XASL check decides
		 * (is_groupby_skip_parallel ()). orderby_desc/groupby_desc only tell the first sort column is DESC
		 * and are used only with skip (see scan_get_index_oidset ()), so they alone do not prevent a
		 * parallel scan. */
		if (arg->indexptr->orderby_skip)
		  {
		    set_flag (result, CANNOT_PARALLEL_SCAN);
		  }
	      }
	  }
	else
	  {
	    set_flag (result, CANNOT_PARALLEL_SCAN);
	    return result;
	  }
      }
    else if (arg->type == TARGET_LIST)
      {
      }
    else
      {
	set_flag (result, CANNOT_PARALLEL_SCAN);
	return result;
      }
    if (arg->next)
      {
	set_flag (result, CANNOT_PARALLEL_SCAN);
	return result;
      }
    if (arg->type == TARGET_CLASS)
      {
	result |= check<false> (arg->s.cls_node.cls_regu_list_pred);
	result |= check<false> (arg->s.cls_node.cls_regu_list_rest);
	/* the data filter, of a heap scan or of an index scan */
	spec_pred_block = spec_owner_block;
	result |= check<false> (arg->where_pred);
	spec_pred_block = nullptr;
	if (arg->access == ACCESS_METHOD_INDEX)
	  {
	    result |= check<false> (arg->s.cls_node.cls_regu_list_key);
	    result |= check<false> (arg->where_key);
	    result |= check<false> (arg->s.cls_node.cls_regu_list_range);
	    result |= check<false> (arg->where_range);
	  }
      }
    else if (arg->type == TARGET_LIST)
      {
	result |= check<false> (arg->s.list_node.list_regu_list_pred);
	result |= check<false> (arg->s.list_node.list_regu_list_rest);
	spec_pred_block = spec_owner_block;
	result |= check<false> (arg->where_pred);
	spec_pred_block = nullptr;
      }
    return result;
  }

  /* the inner scans task::initialize () can open in a worker */
  static bool
  worker_opens (const ACCESS_SPEC_TYPE *spec)
  {
    if (spec->type == TARGET_LIST || spec->type == TARGET_HASH_PROBE)
      {
	return true;
      }
    return spec->type == TARGET_CLASS
	   && (spec->access == ACCESS_METHOD_SEQUENTIAL || spec->access == ACCESS_METHOD_INDEX);
  }

  template <bool is_outptr_list>
  possible_flags sibling_check (ACCESS_SPEC_TYPE *arg)
  {
    possible_flags result = 0;
    if (!arg)
      {
	return 0;
      }
    /* FOR UPDATE inner spec: the workers of the driving scan would read it without row locks (CBRD-27593). */
    if (ACCESS_SPEC_IS_FLAGED (arg, ACCESS_SPEC_FLAG_FOR_UPDATE))
      {
	set_flag (result, CANNOT_PARALLEL_SCAN);
      }
    if (arg->type == TARGET_METHOD)
      {
	/* a method scan calls back to the client as an SP not declared PARALLEL_ENABLE does */
	set_flag (result, CANNOT_RUN_IN_WORKER);
      }
    if (arg->next)
      {
	set_flag (result, CANNOT_PARALLEL_SCAN);
	return result;
      }
    /* a worker that builds the list or the value itself opens this inner scan (task::initialize ()), and it
     * opens a heap, a B-tree or a list only; any other inner -- JSON_TABLE, a set, a method -- stays with
     * the leader, or the worker fails the query on it (CBRD-27674) */
    if (!worker_opens (arg))
      {
	set_flag (result, NEVER_LIST_MERGE);
	set_flag (result, CANNOT_BUILDVALUE_OPT);
      }
    if (arg->type == TARGET_CLASS || arg->type == TARGET_LIST)
      {
	result |= check<false> (arg->s.cls_node.cls_regu_list_pred);
	result |= check<false> (arg->s.cls_node.cls_regu_list_rest);
	if (is_joined_scan_spec (arg))
	  {
	    spec_pred_block = joined_scan_block;
	    spec_pred_joined = true;
	  }
	result |= check<false> (arg->where_pred);
	spec_pred_block = nullptr;
	spec_pred_joined = false;
      }

    /* the key filter and key ranges are evaluated by the thread that runs this scan too, for an NL
     * inner at every outer row. Only an SP, a method or a session state access there counts. */
    possible_flags temp = check<false> (arg->where_key) | check<false> (arg->where_range);
    if (arg->type == TARGET_CLASS && arg->indexptr != NULL)
      {
	KEY_INFO *key_info = &arg->indexptr->key_info;
	for (int i = 0; i < key_info->key_cnt; i++)
	  {
	    temp |= check<false> (key_info->key_ranges[i].key1) | check<false> (key_info->key_ranges[i].key2);
	  }
	temp |= check<false> (key_info->key_limit_l) | check<false> (key_info->key_limit_u);
      }
    else if (arg->type == TARGET_LIST)
      {
	temp |= check<false> (arg->s.list_node.list_regu_list_probe);
      }
    else if (arg->type == TARGET_SET)
      {
	temp |= check<false> (arg->s.set_node.set_ptr) | check<false> (arg->where_pred);
      }
    else if (arg->type == TARGET_JSON_TABLE)
      {
	temp |= check<false> (arg->s.json_table_node.m_json_reguvar) | check<false> (arg->where_pred);
      }
    else if (arg->type == TARGET_HASH_PROBE)
      {
	if (ACCESS_SPEC_IS_FLAGED (arg, ACCESS_SPEC_FLAG_NO_PARALLEL_SCAN))
	  {
	    set_flag (result, CANNOT_PARALLEL_SCAN);
	  }
	temp |= check<false> (arg->s.hash_probe_node.probe_key_list);
      }
    if (is_flag_set (temp, CANNOT_RUN_IN_WORKER))
      {
	set_flag (result, CANNOT_RUN_IN_WORKER);
	set_flag (result, CANNOT_PARALLEL_SCAN);
      }
    result |= temp & SESSION_STATE_ACCESS;
    return result;
  }

  template <bool is_outptr_list>
  possible_flags sibling_check (XASL_NODE *sibling, bool leader_builds)
  {
    if (!sibling)
      {
	return 0;
      }

    const int cache_idx = (is_outptr_list ? 1 : 0) | (leader_builds ? 2 : 0) | (with_helper ? 4 : 0);
    std::unordered_map<XASL_NODE *, possible_flags> &cache = xasl_sibling_check_cache[cache_idx];
    auto it = cache.find (sibling);
    if (it != cache.end ())
      {
	return it->second;
      }

    /* mark visited (sentinel 0) before recursing, as check (XASL_NODE *) does: breaks XASL ref cycles */
    cache[sibling] = 0;

    possible_flags result = 0, temp = 0;

    if (sibling->selected_upd_list || sibling->scan_op_type != S_SELECT || sibling->upd_del_class_cnt > 0
	|| XASL_IS_FLAGED (sibling, XASL_MULTI_UPDATE_AGG))
      {
	set_flag (result, CANNOT_PARALLEL_SCAN);
      }

    for (XASL_NODE *xaslp = sibling->aptr_list; xaslp; xaslp = xaslp->next)
      {
	if (xaslp->type == HASHBUILD_PROC)
	  {
	    /* the thread that runs this block runs its hash build first: the leader, before the workers start,
	     * for a join stage of the block whose scan goes parallel; a worker for a subquery it evaluates, so an
	     * SP, a method or a session state access in the build side counts there. */
	    if (!leader_builds)
	      {
		result |= sibling_check<false> (xaslp) & SUBQUERY_BLOCKERS;
	      }
	    continue;
	  }
	result |= check<is_outptr_list> (xaslp);
	result |= sibling_check<false> (xaslp) & SUBQUERY_BLOCKERS;
      }

    if (sibling->bptr_list || sibling->fptr_list)
      {
	set_flag (result, CANNOT_PARALLEL_SCAN);
      }

    for (XASL_NODE *xaslp = sibling->dptr_list; xaslp; xaslp = xaslp->next)
      {
	temp = sibling_check<false> (xaslp);
	result |= temp & SUBQUERY_BLOCKERS;
	if (is_flag_set (temp, CANNOT_PARALLEL_SCAN) && is_flag_set (temp, CANNOT_RUN_IN_WORKER) && !with_helper
	    && is_joined_scan (sibling))
	  {
	    /* of a joined scan: if only its SPs block it, the regu variable that links to it decides */
	    with_helper = true;
	    temp = sibling_check<false> (xaslp);
	    with_helper = false;
	  }
	if (is_flag_set (temp, CANNOT_PARALLEL_SCAN))
	  {
	    set_flag (result, CANNOT_PARALLEL_SCAN);
	  }
      }

    if (sibling->connect_by_ptr)
      {
	set_flag (result, NEVER_LIST_MERGE);
      }

    if (sibling->after_join_pred)
      {
	temp = check<is_outptr_list> (sibling->after_join_pred);
	if (is_flag_set (temp, CANNOT_PARALLEL_SCAN))
	  {
	    set_flag (result, CANNOT_PARALLEL_SCAN);
	  }
	result |= temp & SUBQUERY_BLOCKERS;
      }

    if (sibling->if_pred)
      {
	/* of a joined scan: the thread that runs the scan evaluates it after the data filter. A term that calls an
	 * SP comes here from a covering index scan (CBRD-28426) */
	XASL_NODE *saved_spec_pred_block = spec_pred_block;
	bool saved_spec_pred_joined = spec_pred_joined;

	if (is_joined_scan (sibling))
	  {
	    spec_pred_block = joined_scan_block;
	    spec_pred_joined = true;
	  }
	temp = check<is_outptr_list> (sibling->if_pred);
	spec_pred_block = saved_spec_pred_block;
	spec_pred_joined = saved_spec_pred_joined;
	if (is_flag_set (temp, CANNOT_PARALLEL_SCAN))
	  {
	    set_flag (result, CANNOT_PARALLEL_SCAN);
	  }
	result |= temp & SUBQUERY_BLOCKERS;
      }

    if ((sibling->instnum_pred || sibling->instnum_val) && !is_renumberable_instnum (sibling)
	&& !is_atomic_instnum_eligible (sibling))
      {
	set_flag (result, NEVER_LIST_MERGE);
      }

    for (ACCESS_SPEC_TYPE *specp = sibling->spec_list; specp; specp = specp->next)
      {
	result |= sibling_check<is_outptr_list> (specp);
      }

    /* the thread that runs this block evaluates the rest of it as well: its select list, aggregates,
     * GROUP BY / analytic lists, later join tables, merged method scans, hierarchical query and nested
     * blocks. Of these only an SP, a method or a session state access counts. */
    temp = sibling_check<false> (sibling->scan_ptr, leader_builds);
    for (ACCESS_SPEC_TYPE *specp = sibling->merge_spec; specp; specp = specp->next)
      {
	temp |= sibling_check<false> (specp);
      }
    if (sibling->connect_by_ptr)
      {
	/* the CONNECT BY node holds the CONNECT BY scan and predicate, START WITH of a join and the WHERE */
	XASL_NODE *connect_by = sibling->connect_by_ptr;
	temp |= sibling_check<false> (connect_by);
	temp |= check<false> (connect_by->proc.connect_by.start_with_pred);
	temp |= check<false> (connect_by->proc.connect_by.after_connect_by_pred);
      }
    if (sibling->outptr_list)
      {
	temp |= check<false> (sibling->outptr_list->valptrp);
      }
    temp |= check<false> (sibling->during_join_pred);
    temp |= check<false> (sibling->instnum_pred);
    temp |= check<false> (sibling->ordbynum_pred);
    temp |= check<false> (sibling->limit_offset);
    temp |= check<false> (sibling->limit_row_count);
    switch (sibling->type)
      {
      case BUILDLIST_PROC:
      {
	BUILDLIST_PROC_NODE *buildlist = &sibling->proc.buildlist;
	if (buildlist->g_outptr_list)
	  {
	    temp |= check<false> (buildlist->g_outptr_list->valptrp);
	  }
	temp |= check<false> (buildlist->g_having_pred);
	temp |= check<false> (buildlist->g_grbynum_pred);
	temp |= check<false> (buildlist->g_hk_scan_regu_list);
	temp |= check<false> (buildlist->g_scan_regu_list);
	for (AGGREGATE_TYPE *aggp = buildlist->g_agg_list; aggp; aggp = aggp->next)
	  {
	    temp |= check<false> (aggp);
	  }
	temp |= check<false> (buildlist->a_scan_regu_list);
	if (buildlist->a_outptr_list)
	  {
	    temp |= check<false> (buildlist->a_outptr_list->valptrp);
	  }
	if (buildlist->a_outptr_list_ex)
	  {
	    temp |= check<false> (buildlist->a_outptr_list_ex->valptrp);
	  }
	if (buildlist->a_outptr_list_interm)
	  {
	    temp |= check<false> (buildlist->a_outptr_list_interm->valptrp);
	  }
	for (ANALYTIC_EVAL_TYPE *eval = buildlist->a_eval_list; eval; eval = eval->next)
	  {
	    for (ANALYTIC_TYPE *func = eval->head; func; func = func->next)
	      {
		temp |= check<false> (&func->operand);
	      }
	  }
	break;
      }
      case BUILDVALUE_PROC:
	temp |= check<false> (sibling->proc.buildvalue.having_pred);
	temp |= check<false> (sibling->proc.buildvalue.outarith_list);
	for (AGGREGATE_TYPE *aggp = sibling->proc.buildvalue.agg_list; aggp; aggp = aggp->next)
	  {
	    temp |= check<false> (aggp);
	  }
	break;
      case CTE_PROC:
	temp |= sibling_check<false> (sibling->proc.cte.non_recursive_part);
	temp |= sibling_check<false> (sibling->proc.cte.recursive_part);
	break;
      default:
	break;
      }
    result |= temp & SUBQUERY_BLOCKERS;
    if (is_flag_set (result, SESSION_STATE_ACCESS))
      {
	set_flag (result, CANNOT_PARALLEL_SCAN);
      }

    cache[sibling] = result;
    return result;
  }

  using dptr_walk_cache_t = std::unordered_map<XASL_NODE *, bool>;

  static bool
  dptr_subtree_worker_safe_impl (XASL_NODE *arg, bool is_scan_level, dptr_walk_cache_t &cache)
  {
    if (!arg)
      {
	return true;
      }
    auto ins = cache.emplace (arg, true);
    if (!ins.second)
      {
	return ins.first->second;
      }

    possible_flags flags = 0;
    bool safe = true;

    if (is_scan_level)
      {
	if (arg->selected_upd_list || arg->scan_op_type != S_SELECT || arg->upd_del_class_cnt > 0
	    || XASL_IS_FLAGED (arg, XASL_MULTI_UPDATE_AGG) || arg->bptr_list || arg->fptr_list || arg->connect_by_ptr)
	  {
	    safe = false;
	  }
	flags |= check<false> (arg->after_join_pred);
	flags |= check<false> (arg->if_pred);
	for (ACCESS_SPEC_TYPE *specp = arg->spec_list; specp; specp = specp->next)
	  {
	    flags |= check<false> (specp);
	  }
	for (ACCESS_SPEC_TYPE *specp = arg->merge_spec; specp; specp = specp->next)
	  {
	    flags |= check<false> (specp);
	  }
      }
    else
      {
	flags |= check<false> (arg);
      }

    if (arg->outptr_list)
      {
	flags |= check<false> (arg->outptr_list->valptrp);
      }

    flags |= check<false> (arg->instnum_pred);
    flags |= check<false> (arg->ordbynum_pred);
    flags |= check<false> (arg->limit_offset);
    flags |= check<false> (arg->limit_row_count);

    switch (arg->type)
      {
      case BUILDLIST_PROC:
	if (arg->proc.buildlist.eptr_list || arg->proc.buildlist.a_eval_list)
	  {
	    safe = false;
	  }
	if (arg->proc.buildlist.g_outptr_list)
	  {
	    flags |= check<false> (arg->proc.buildlist.g_outptr_list->valptrp);
	  }
	flags |= check<false> (arg->proc.buildlist.g_regu_list);
	flags |= check<false> (arg->proc.buildlist.g_having_pred);
	flags |= check<false> (arg->proc.buildlist.g_grbynum_pred);
	for (AGGREGATE_TYPE *aggp = arg->proc.buildlist.g_agg_list; aggp; aggp = aggp->next)
	  {
	    flags |= check<false> (aggp);
	  }
	break;
      case BUILDVALUE_PROC:
	flags |= check<false> (arg->proc.buildvalue.having_pred);
	flags |= check<false> (arg->proc.buildvalue.outarith_list);
	for (AGGREGATE_TYPE *aggp = arg->proc.buildvalue.agg_list; aggp; aggp = aggp->next)
	  {
	    flags |= check<false> (aggp);
	  }
	break;
      case HASHBUILD_PROC:
	break;
      case UNION_PROC:
      case DIFFERENCE_PROC:
      case INTERSECTION_PROC:
	safe = safe && dptr_subtree_worker_safe_impl (arg->proc.union_.left, false, cache)
	       && dptr_subtree_worker_safe_impl (arg->proc.union_.right, false, cache);
	break;
      case CTE_PROC:
	safe = safe && dptr_subtree_worker_safe_impl (arg->proc.cte.non_recursive_part, false, cache)
	       && dptr_subtree_worker_safe_impl (arg->proc.cte.recursive_part, false, cache);
	break;
      default:
	break;
      }

    for (XASL_NODE *xaslp = arg->aptr_list; safe && xaslp; xaslp = xaslp->next)
      {
	safe = dptr_subtree_worker_safe_impl (xaslp, false, cache);
      }
    for (XASL_NODE *xaslp = arg->dptr_list; safe && xaslp; xaslp = xaslp->next)
      {
	safe = dptr_subtree_worker_safe_impl (xaslp, false, cache);
      }
    safe = safe && dptr_subtree_worker_safe_impl (arg->scan_ptr, true, cache);

    safe = safe && !is_flag_set (flags, CANNOT_PARALLEL_SCAN);
    cache[arg] = safe;
    return safe;
  }

  bool
  dptr_subtree_worker_safe (XASL_NODE *arg, bool is_scan_level)
  {
    dptr_walk_cache_t cache;
    return dptr_subtree_worker_safe_impl (arg, is_scan_level, cache);
  }

  template <bool is_outptr_list>
  possible_flags check (XASL_NODE *arg)
  {
    if (!arg)
      {
	return 0;
      }

    std::unordered_map<XASL_NODE *, possible_flags> &check_cache = xasl_check_cache[with_helper ? 1 : 0];
    auto it = check_cache.find (arg);
    if (it != check_cache.end ())
      {
	return it->second;
      }

    /* mark visited (sentinel 0) before recursing — breaks XASL ref cycles. */
    check_cache[arg] = 0;

    XASL_NODE *saved_checked_block = checked_block;
    checked_block = arg;

    possible_flags result = 0, temp = 0;
    bool buildvalue_opt = false;
    bool agg_sp = false;
    switch (arg->type)
      {
      case BUILDLIST_PROC:
	if (arg->spec_list != nullptr && arg->spec_list->indexptr != nullptr && arg->spec_list->indexptr->groupby_skip
	    && !is_groupby_skip_parallel (arg))
	  {
	    set_flag (result, CANNOT_PARALLEL_SCAN);
	  }
	break;
      case BUILDVALUE_PROC:
	/* agg-less buildvalue too: MERGEABLE_LIST would misread proc.buildlist in result_handler init. */
	set_flag (result, NEVER_LIST_MERGE);
	if (arg->proc.buildvalue.agg_list)
	  {
	    buildvalue_opt = true;
	    AGGREGATE_TYPE *agg_it = arg->proc.buildvalue.agg_list;
	    temp = 0;
	    for (; agg_it; agg_it = agg_it->next)
	      {
		if (!is_buildvalue_opt_supported_function (agg_it->function))
		  {
		    buildvalue_opt = false;
		    break;
		  }
		agg_arg_sp = &agg_sp;
		temp |= check<false> (agg_it);
		agg_arg_sp = nullptr;
		if (is_flag_set (temp, CANNOT_PARALLEL_SCAN))
		  {
		    buildvalue_opt = false;
		    break;
		  }
	      }
	  }
	break;
      case CTE_PROC:
	if (arg->proc.cte.recursive_part)
	  {
	    set_flag (result, CANNOT_PARALLEL_SCAN);
	  }
	break;
      case MERGE_PROC:
	set_flag (result, CANNOT_PARALLEL_SCAN);
	break;
      case UNION_PROC:
      case DIFFERENCE_PROC:
      case INTERSECTION_PROC:
      case INSERT_PROC:
	break;
      case HASHBUILD_PROC:
	buildvalue_opt = false;
	if (arg->parallelism == 0 || arg->parallelism == 1 || arg->spec_list == nullptr
	    || arg->spec_list->next != nullptr || arg->spec_list->pruning_type != DB_NOT_PARTITIONED_CLASS
	    || ACCESS_SPEC_IS_FLAGED (arg->spec_list, ACCESS_SPEC_FLAG_NO_PARALLEL_SCAN))
	  {
	    set_flag (result, CANNOT_PARALLEL_SCAN);
	  }
	break;
      case MERGELIST_PROC:
	set_flag (result, CANNOT_PARALLEL_SCAN);
	break;
      case OBJFETCH_PROC:
      case UPDATE_PROC:
      case DELETE_PROC:
      case CONNECTBY_PROC:
      case DO_PROC:
      case BUILD_SCHEMA_PROC:
      case SCAN_PROC:
      default:
	set_flag (result, CANNOT_PARALLEL_SCAN);
	break;
      }

    if (arg->selected_upd_list || arg->scan_op_type != S_SELECT || arg->upd_del_class_cnt > 0
	|| XASL_IS_FLAGED (arg, XASL_MULTI_UPDATE_AGG))
      {
	set_flag (result, CANNOT_PARALLEL_SCAN);
      }
    for (XASL_NODE *xaslp = arg->aptr_list; xaslp; xaslp = xaslp->next)
      {
	if (XASL_IS_FLAGED (xaslp, XASL_LINK_TO_REGU_VARIABLE))
	  {
	    temp = sibling_check<false> (xaslp);
	    if (is_flag_set (temp, CANNOT_PARALLEL_SCAN))
	      {
		set_flag (result, CANNOT_PARALLEL_SCAN);
	      }
	  }
	else
	  {
	    /* this xasl not belong to current arg */
	  }
      }

    if (arg->bptr_list || arg->fptr_list || arg->connect_by_ptr)
      {
	set_flag (result, CANNOT_PARALLEL_SCAN);
      }

    std::unordered_set<XASL_NODE *> dptrs;
    for (XASL_NODE *xaslp1 = arg; xaslp1; xaslp1 = xaslp1->scan_ptr)
      {
	for (XASL_NODE *xaslp2 = xaslp1->dptr_list; xaslp2; xaslp2 = xaslp2->next)
	  {
	    dptrs.insert (xaslp2);
	  }
      }

    for (XASL_NODE *xaslp : dptrs)
      {
	if (XASL_IS_FLAGED (xaslp, XASL_LINK_TO_REGU_VARIABLE))
	  {
	    temp = sibling_check<false> (xaslp);
	    if (is_flag_set (temp, CANNOT_PARALLEL_SCAN) && is_flag_set (temp, CANNOT_RUN_IN_WORKER) && !with_helper)
	      {
		/* if only its SPs block it, the regu variable that links to it decides (check (REGU_VARIABLE *)) */
		with_helper = true;
		temp = sibling_check<false> (xaslp);
		with_helper = false;
	      }
	    if (is_flag_set (temp, CANNOT_PARALLEL_SCAN))
	      {
		set_flag (result, CANNOT_PARALLEL_SCAN);
	      }
	  }
	else if (!dptr_subtree_worker_safe (xaslp, false))
	  {
	    set_flag (result, CANNOT_PARALLEL_SCAN);
	  }
      }

    if (arg->scan_ptr)
      {
	XASL_NODE *saved_joined_scan_block = joined_scan_block;

	joined_scan_block = arg;
	for (XASL_NODE *xaslp = arg->scan_ptr; xaslp; xaslp = xaslp->scan_ptr)
	  {
	    result |= sibling_check<is_outptr_list> (xaslp, true);
	  }
	joined_scan_block = saved_joined_scan_block;
      }

    if (arg->connect_by_ptr)
      {
	set_flag (result, NEVER_LIST_MERGE);
	buildvalue_opt = false;
      }

    if (arg->after_join_pred)
      {
	temp = check<is_outptr_list> (arg->after_join_pred);
	if (is_flag_set (temp, CANNOT_PARALLEL_SCAN))
	  {
	    set_flag (result, CANNOT_PARALLEL_SCAN);
	  }
      }

    if (arg->if_pred)
      {
	/* the workers of the block's scan evaluate it as they do the predicate of the scan; a term that calls an SP
	 * comes here from a covering index scan (CBRD-28426) */
	XASL_NODE *saved_spec_pred_block = spec_pred_block;

	spec_pred_block = arg;
	temp = check<is_outptr_list> (arg->if_pred);
	spec_pred_block = saved_spec_pred_block;
	if (is_flag_set (temp, CANNOT_PARALLEL_SCAN))
	  {
	    set_flag (result, CANNOT_PARALLEL_SCAN);
	  }
      }

    if (arg->instnum_pred || arg->instnum_val)
      {
	buildvalue_opt = false;
	if (!is_renumberable_instnum (arg) && !is_atomic_instnum_eligible (arg))
	  {
	    set_flag (result, NEVER_LIST_MERGE);
	  }
      }

    if (arg->outptr_list)
      {
	result |= check<true> (arg->outptr_list->valptrp);
      }

    {
      XASL_NODE *saved_spec_owner_block = spec_owner_block;

      spec_owner_block = arg;
      for (ACCESS_SPEC_TYPE *specp = arg->spec_list; specp; specp = specp->next)
	{
	  result |= check<false> (specp);
	}
      spec_owner_block = saved_spec_owner_block;
    }
    for (ACCESS_SPEC_TYPE *specp = arg->merge_spec; specp; specp = specp->next)
      {
	result |= check<false> (specp);
      }

    if (buildvalue_opt && agg_sp)
      {
	/* the workers aggregate only with helper connections, if nothing else (a joined scan they do not open) keeps
	 * them from it */
	buildvalue_opt = false;
	if (!is_flag_set (result, CANNOT_BUILDVALUE_OPT))
	  {
	    xasl_helper_aggregates.insert (arg);
	  }
      }
    if (!buildvalue_opt)
      {
	set_flag (result, CANNOT_BUILDVALUE_OPT);
      }

    /* Update cache with computed result */
    check_cache[arg] = result;
    checked_block = saved_checked_block;

    return result;
  }

  void process_xasl_node_recursive (XASL_NODE *arg)
  {
    if (!arg)
      {
	return;
      }

    if (xasl_processing_set.find (arg) != xasl_processing_set.end ())
      {
	return;
      }
    xasl_processing_set.insert (arg);

    possible_flags result = 0;
    switch (arg->type)
      {
      case CTE_PROC:
	if (arg->proc.cte.recursive_part)
	  {
	    /* the nested sorts and hash joins run serially too (parallelism 1), not only the scans */
	    process_xasl_node_recursive_force_cannot_parallel (arg->proc.cte.recursive_part, true);
	    set_flag (result, CANNOT_PARALLEL_SCAN);
	  }
	if (arg->proc.cte.non_recursive_part)
	  {
	    process_xasl_node_recursive (arg->proc.cte.non_recursive_part);
	  }
	break;
      case MERGE_PROC:
	if (arg->proc.merge.insert_xasl)
	  {
	    process_xasl_node_recursive_force_cannot_parallel (arg->proc.merge.insert_xasl);
	  }
	if (arg->proc.merge.update_xasl)
	  {
	    process_xasl_node_recursive_force_cannot_parallel (arg->proc.merge.update_xasl);
	  }
	set_flag (result, CANNOT_PARALLEL_SCAN);
	break;
      case MERGELIST_PROC:
	for (ACCESS_SPEC_TYPE *specp = arg->proc.mergelist.outer_spec_list; specp; specp = specp->next)
	  {
	    ACCESS_SPEC_SET_FLAG (specp, ACCESS_SPEC_FLAG_NO_PARALLEL_SCAN);
	  }
	for (ACCESS_SPEC_TYPE *specp = arg->proc.mergelist.inner_spec_list; specp; specp = specp->next)
	  {
	    ACCESS_SPEC_SET_FLAG (specp, ACCESS_SPEC_FLAG_NO_PARALLEL_SCAN);
	  }
	break;
      case BUILDLIST_PROC:
      case BUILDVALUE_PROC:
      case UNION_PROC:
      case DIFFERENCE_PROC:
      case INTERSECTION_PROC:
      case INSERT_PROC:
	break;
      case HASHBUILD_PROC:
	break;
      case OBJFETCH_PROC:
      case UPDATE_PROC:
      case DELETE_PROC:
      case CONNECTBY_PROC:
      case DO_PROC:
      case BUILD_SCHEMA_PROC:
      case SCAN_PROC:
      default:
	process_xasl_node_recursive_force_cannot_parallel (arg);
	set_flag (result, CANNOT_PARALLEL_SCAN);
	break;
      }

    for (XASL_NODE *xaslp = arg->aptr_list; xaslp; xaslp = xaslp->next)
      {
	/* regu-linked subqueries force-blocked from parallelism (CBRD-26722) except uncorrelated
	 * scalar ones (precomp_owner_regu set), which recurse so inner scans parallelize. */
	if (XASL_IS_FLAGED (xaslp, XASL_LINK_TO_REGU_VARIABLE)
	    && (xaslp->precomp_owner_regu == NULL || !xaslp->is_single_tuple))
	  {
	    process_xasl_node_recursive_force_cannot_parallel (xaslp);
	  }
	else
	  {
	    process_xasl_node_recursive (xaslp);
	  }
      }
    for (XASL_NODE *xaslp = arg->bptr_list; xaslp; xaslp = xaslp->next)
      {
	process_xasl_node_recursive_force_cannot_parallel (xaslp);
      }
    for (XASL_NODE *xaslp = arg->dptr_list; xaslp; xaslp = xaslp->next)
      {
	process_xasl_node_recursive_force_cannot_parallel (xaslp, true);
      }
    for (XASL_NODE *xaslp = arg->fptr_list; xaslp; xaslp = xaslp->next)
      {
	process_xasl_node_recursive_force_cannot_parallel (xaslp);
      }
    for (XASL_NODE *xaslp = arg->scan_ptr; xaslp; xaslp = xaslp->scan_ptr)
      {
	/* Uncorrelated HASHBUILD_PROC aptr nodes on any probe stage finish before the driving scan starts, so
	 * evaluate all of them for parallel 2-wave build before force_cannot_parallel recurses down scan_ptr. */
	for (XASL_NODE *ap = xaslp->aptr_list; ap != nullptr; ap = ap->next)
	  {
	    if (ap->type == HASHBUILD_PROC)
	      {
		process_xasl_node_recursive (ap);
	      }
	  }
      }
    for (XASL_NODE *xaslp = arg->scan_ptr; xaslp; xaslp = xaslp->scan_ptr)
      {
	process_xasl_node_recursive_force_cannot_parallel (xaslp);
      }
    for (XASL_NODE *xaslp = arg->connect_by_ptr; xaslp; xaslp = xaslp->next)
      {
	process_xasl_node_recursive_force_cannot_parallel (xaslp);
      }

    result |= check<false> (arg);

    /* index keys and a temp list (possibly a sorted result) have a row order that ROWNUM must follow;
     * only a heap has none, so inst_num runs in parallel on heap specs only */
    const bool has_instnum = (arg->instnum_pred != nullptr || arg->instnum_val != nullptr);
    const bool block_index_spec = has_instnum
				  || XASL_IS_FLAGED (arg, XASL_ANALYTIC_SKIP_SORT)
				  || XASL_IS_FLAGED (arg, XASL_ANALYTIC_USES_LIMIT_OPT);
    const bool block_list_spec = has_instnum;

    /* a groupby skip that runs in parallel keeps the group order its ORDER BY skipped: the leader merges in key order;
     * otherwise the list keeps the scan order when ORDER BY was skipped or its sort is skipped at run time */
    const bool block_all_specs = (XASL_IS_FLAGED (arg, XASL_SKIP_ORDERBY_LIST) && !is_groupby_skip_parallel (arg))
				 || is_scan_order_result (arg);

    if (is_flag_set (result, CANNOT_PARALLEL_SCAN) || block_all_specs)
      {
	for (ACCESS_SPEC_TYPE *specp = arg->spec_list; specp; specp = specp->next)
	  {
	    ACCESS_SPEC_SET_FLAG (specp, ACCESS_SPEC_FLAG_NO_PARALLEL_SCAN);
	  }
      }
    else
      {
	if (block_index_spec || block_list_spec)
	  {
	    for (ACCESS_SPEC_TYPE *specp = arg->spec_list; specp; specp = specp->next)
	      {
		if (block_index_spec && specp->type == TARGET_CLASS && specp->access == ACCESS_METHOD_INDEX)
		  {
		    ACCESS_SPEC_SET_FLAG (specp, ACCESS_SPEC_FLAG_NO_PARALLEL_SCAN);
		  }
		if (block_list_spec && specp->type == TARGET_LIST)
		  {
		    ACCESS_SPEC_SET_FLAG (specp, ACCESS_SPEC_FLAG_NO_PARALLEL_SCAN);
		  }
	      }
	  }

	if (xasl_needs_helper.find (arg) != xasl_needs_helper.end ())
	  {
	    for (ACCESS_SPEC_TYPE *specp = arg->spec_list; specp; specp = specp->next)
	      {
		ACCESS_SPEC_SET_FLAG (specp, ACCESS_SPEC_FLAG_PARALLEL_NEEDS_HELPER);
	      }
	  }

	if (!is_flag_set (result, CANNOT_BUILDVALUE_OPT))
	  {
	    for (ACCESS_SPEC_TYPE *specp = arg->spec_list; specp; specp = specp->next)
	      {
		ACCESS_SPEC_SET_FLAG (specp, ACCESS_SPEC_FLAG_BUILDVALUE_OPT);
	      }
	  }
	else
	  {
	    if (!is_flag_set (result, CANNOT_LIST_MERGE))
	      {
		for (ACCESS_SPEC_TYPE *specp = arg->spec_list; specp; specp = specp->next)
		  {
		    ACCESS_SPEC_SET_FLAG (specp, ACCESS_SPEC_FLAG_MERGEABLE_LIST);
		  }
	      }
	    else
	      {
		const bool nonlinked_dptr = has_nonlinked_dptr (arg);
		/* the workers can build the list, or aggregate, if they have helper connections */
		/* with an SP in a joined scan the helper connections are taken whatever the number of rows, and
		 * the workers must run that scan */
		const bool helper_joins = xasl_helper_joins.find (arg) != xasl_helper_joins.end ();
		const bool helper_merges = ((!is_flag_set (result, CANNOT_LIST_MERGE_WITH_HELPER)
					     || xasl_helper_aggregates.find (arg) != xasl_helper_aggregates.end ())
					    && (helper_joins || arg->scan_cardinality >= HELPER_MERGES_MIN_ROWS));

		/* list merge blocked → row-by-row fallback. */
		for (ACCESS_SPEC_TYPE *specp = arg->spec_list; specp; specp = specp->next)
		  {
		    ACCESS_SPEC_UNSET_FLAG (specp, ACCESS_SPEC_FLAG_MERGEABLE_LIST);
		    if (helper_merges)
		      {
			ACCESS_SPEC_SET_FLAG (specp, ACCESS_SPEC_FLAG_PARALLEL_HELPER_MERGES);
		      }
		    if (helper_joins && !helper_merges)
		      {
			/* the thread that opened the block would run the joined scan and call the SP alone */
			ACCESS_SPEC_SET_FLAG (specp, ACCESS_SPEC_FLAG_NO_PARALLEL_SCAN);
		      }
		    else if (nonlinked_dptr || specp->type == TARGET_LIST
			     || (specp->type == TARGET_CLASS && specp->access == ACCESS_METHOD_INDEX))
		      {
			if (helper_merges)
			  {
			    /* no row-by-row for it: serial without helper connections */
			    ACCESS_SPEC_SET_FLAG (specp, ACCESS_SPEC_FLAG_PARALLEL_NEEDS_HELPER);
			  }
			else
			  {
			    ACCESS_SPEC_SET_FLAG (specp, ACCESS_SPEC_FLAG_NO_PARALLEL_SCAN);
			  }
		      }
		  }
	      }
	  }
	/* Mark chain eligible for adaptive serial-to-parallel probe exchange promotion (CBRD-28345) when the block
	 * contains a TARGET_HASH_PROBE stage and passes the same worker-safety & order rules as px_scan. */
	if ((arg->type == BUILDLIST_PROC || arg->type == BUILDVALUE_PROC || arg->type == HASHBUILD_PROC)
	    && arg->spec_list != nullptr
	    && arg->spec_list->next == nullptr && arg->merge_spec == nullptr
	    && (arg->parallelism < 0 || arg->parallelism >= 2)
	    && !XASL_IS_FLAGED (arg, XASL_HAS_CONNECT_BY) && !XASL_IS_FLAGED (arg, XASL_NEED_SINGLE_TUPLE_SCAN)
	    && !XASL_IS_FLAGED (arg, XASL_ANALYTIC_SKIP_SORT) && !XASL_IS_FLAGED (arg, XASL_ANALYTIC_USES_LIMIT_OPT)
	    && !is_groupby_skip_parallel (arg)
	    /* the workers of a promoted probe have no helper connection */
	    && xasl_needs_helper.find (arg) == xasl_needs_helper.end ()
	    /* a hash build: only where the workers of its own scan may fill it; its spilled stages are joined by
	     * workers, it has no exchange */
	    && (arg->type == HASHBUILD_PROC
		? (!is_flag_set (result, CANNOT_PARALLEL_SCAN) && !is_flag_set (result, CANNOT_LIST_MERGE))
		: (!is_flag_set (result, CANNOT_BUILDVALUE_OPT) || !is_flag_set (result, CANNOT_LIST_MERGE))))
	  {
	    bool has_probe = false;
	    bool has_dptr = (arg->dptr_list != nullptr);
	    bool has_upstream_semi_anti = false;
	    for (XASL_NODE *sx = arg->scan_ptr; sx != nullptr; sx = sx->scan_ptr)
	      {
		if (sx->dptr_list != nullptr)
		  {
		    has_dptr = true;
		  }
		if (sx->spec_list != nullptr && sx->spec_list->type == TARGET_HASH_PROBE)
		  {
		    has_probe = true;
		  }
		else if (!has_probe && XASL_IS_NL_SEMI_OR_ANTI (sx))
		  {
		    has_upstream_semi_anti = true;
		  }
	      }
	    if (has_probe && !has_dptr && !has_upstream_semi_anti)
	      {
		XASL_SET_FLAG (arg, XASL_HASH_PROBE_EXCHANGE_ELIGIBLE);
	      }
	  }
      }

  }

  void process_xasl_node_recursive_force_cannot_parallel (XASL_NODE *arg, bool serialize_nested_parallel)
  {
    if (!arg)
      {
	return;
      }

    if (xasl_processing_set.find (arg) != xasl_processing_set.end ())
      {
	return;
      }
    xasl_processing_set.insert (arg);

    XASL_CLEAR_FLAG (arg, XASL_HASH_PROBE_EXCHANGE_ELIGIBLE);

    if (serialize_nested_parallel)
      {
	arg->parallelism = 1;
      }

    for (ACCESS_SPEC_TYPE *specp = arg->spec_list; specp; specp = specp->next)
      {
	if (specp->type != TARGET_HASH_PROBE || serialize_nested_parallel)
	  {
	    ACCESS_SPEC_SET_FLAG (specp, ACCESS_SPEC_FLAG_NO_PARALLEL_SCAN);
	  }
      }

    for (XASL_NODE *xaslp = arg->aptr_list; xaslp; xaslp = xaslp->next)
      {
	process_xasl_node_recursive_force_cannot_parallel (xaslp, serialize_nested_parallel);
      }
    for (XASL_NODE *xaslp = arg->bptr_list; xaslp; xaslp = xaslp->next)
      {
	process_xasl_node_recursive_force_cannot_parallel (xaslp, serialize_nested_parallel);
      }
    for (XASL_NODE *xaslp = arg->dptr_list; xaslp; xaslp = xaslp->next)
      {
	process_xasl_node_recursive_force_cannot_parallel (xaslp, serialize_nested_parallel);
      }
    for (XASL_NODE *xaslp = arg->fptr_list; xaslp; xaslp = xaslp->next)
      {
	process_xasl_node_recursive_force_cannot_parallel (xaslp, serialize_nested_parallel);
      }
    for (XASL_NODE *xaslp = arg->scan_ptr; xaslp; xaslp = xaslp->scan_ptr)
      {
	process_xasl_node_recursive_force_cannot_parallel (xaslp, serialize_nested_parallel);
      }
    for (XASL_NODE *xaslp = arg->connect_by_ptr; xaslp; xaslp = xaslp->next)
      {
	process_xasl_node_recursive_force_cannot_parallel (xaslp, serialize_nested_parallel);
      }

    switch (arg->type)
      {
      case CTE_PROC:
	if (arg->proc.cte.recursive_part)
	  {
	    process_xasl_node_recursive_force_cannot_parallel (arg->proc.cte.recursive_part, serialize_nested_parallel);
	  }
	if (arg->proc.cte.non_recursive_part)
	  {
	    process_xasl_node_recursive_force_cannot_parallel (arg->proc.cte.non_recursive_part, serialize_nested_parallel);
	  }
	break;
      case MERGE_PROC:
	if (arg->proc.merge.insert_xasl)
	  {
	    process_xasl_node_recursive_force_cannot_parallel (arg->proc.merge.insert_xasl, serialize_nested_parallel);
	  }
	if (arg->proc.merge.update_xasl)
	  {
	    process_xasl_node_recursive_force_cannot_parallel (arg->proc.merge.update_xasl, serialize_nested_parallel);
	  }
	break;
      case MERGELIST_PROC:
	/* guard llsid union from pllsid_parallel overwrite via outer/inner spec_list. */
	for (ACCESS_SPEC_TYPE *specp = arg->proc.mergelist.outer_spec_list; specp; specp = specp->next)
	  {
	    ACCESS_SPEC_SET_FLAG (specp, ACCESS_SPEC_FLAG_NO_PARALLEL_SCAN);
	  }
	for (ACCESS_SPEC_TYPE *specp = arg->proc.mergelist.inner_spec_list; specp; specp = specp->next)
	  {
	    ACCESS_SPEC_SET_FLAG (specp, ACCESS_SPEC_FLAG_NO_PARALLEL_SCAN);
	  }
	break;
      default:
	break;
      }
  }
}

/* The optimizer costs scans and nested-loop blocks as parallel only where this check lets them run in
 * parallel, and it cannot call this check (it runs on the XASL, after the plan is chosen): the
 * conditions that serialize a whole block -- the XASL types, the regu and operator kinds rejected in
 * check () -- are repeated on the parse tree in qo_query_serial_level () (query_planner.c). Change
 * both together. */
extern int
scan_check_parallel_scan_possible (XASL_NODE *xasl)
{
  for (auto &cache : parallel_scan::xasl_check_cache)
    {
      cache.clear ();
    }
  parallel_scan::xasl_processing_set.clear ();
  parallel_scan::xasl_needs_helper.clear ();
  parallel_scan::xasl_helper_aggregates.clear ();
  parallel_scan::xasl_helper_joins.clear ();
  for (auto &cache : parallel_scan::xasl_sibling_check_cache)
    {
      cache.clear ();
    }

  parallel_scan::process_xasl_node_recursive (xasl);

  for (auto &cache : parallel_scan::xasl_check_cache)
    {
      cache.clear ();
    }
  parallel_scan::xasl_processing_set.clear ();
  parallel_scan::xasl_needs_helper.clear ();
  parallel_scan::xasl_helper_aggregates.clear ();
  parallel_scan::xasl_helper_joins.clear ();
  for (auto &cache : parallel_scan::xasl_sibling_check_cache)
    {
      cache.clear ();
    }

  return NO_ERROR;
}
