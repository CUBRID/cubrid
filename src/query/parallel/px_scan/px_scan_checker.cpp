/*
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
#include "dbtype.h"
#include "error_manager.h"
#include "regu_var.hpp"
#include "storage_common.h"
#include "xasl_predicate.hpp"
#include "memory_segment.h"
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
  /* a serial NEXT_VALUE: its value follows the order the rows are evaluated in. Survives a subquery boundary too, and
   * tells only whether the lists a block reads may lose their order (mark_list_sources_unobserved ()) */
  const possible_flags ROW_ORDER_BOUND = 0x1 << 5;
  const possible_flags SUBQUERY_BLOCKERS = CANNOT_RUN_IN_WORKER | SESSION_STATE_ACCESS | ROW_ORDER_BOUND;
  /* the checked part holds a RAND, DRAND, RANDOM or DRANDOM whose seed is fixed in the statement
   * (is_fixed_seed_rand ()). check (XASL_NODE *) turns it into CANNOT_PARALLEL_SCAN where the block evaluates the
   * call at every row of its scan, in each worker's copy of the plan: its own predicates and lists, a join stage and
   * a correlated subquery. An uncorrelated subquery runs once, before the scans of its block open, and leaves the
   * scan parallel (CBRD-28149) */
  const possible_flags FIXED_SEED_RAND = 0x1 << 6;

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
  thread_local cubmem::unordered_map<XASL_NODE *, possible_flags>
  xasl_check_cache (shmem_heap_id_unlimited (SHMEM_ID_QUERY_MGR));

  /* cycle guard for the process_* recursion. */
  thread_local cubmem::unordered_set<XASL_NODE *>
  xasl_processing_set (shmem_heap_id_unlimited (SHMEM_ID_QUERY_MGR));

  /* sibling_check results, one map per (is_outptr_list, leader_builds). A nested subquery is reached through
   * its regu and through its parent's aptr / dptr link, so without the cache deep nesting costs 2^depth. */
  thread_local cubmem::unordered_map<XASL_NODE *, possible_flags>
  xasl_sibling_check_cache[4] =
  {
    cubmem::unordered_map<XASL_NODE *, possible_flags> (shmem_heap_id_unlimited (SHMEM_ID_QUERY_MGR)),
    cubmem::unordered_map<XASL_NODE *, possible_flags> (shmem_heap_id_unlimited (SHMEM_ID_QUERY_MGR)),
    cubmem::unordered_map<XASL_NODE *, possible_flags> (shmem_heap_id_unlimited (SHMEM_ID_QUERY_MGR)),
    cubmem::unordered_map<XASL_NODE *, possible_flags> (shmem_heap_id_unlimited (SHMEM_ID_QUERY_MGR))
  };

  /* blocks whose output rows nobody reads in order: they may scan an ordered list in parallel */
  thread_local cubmem::unordered_set<XASL_NODE *>
  order_unobserved_set (shmem_heap_id_unlimited (SHMEM_ID_QUERY_MGR));

  static void
  clear_check_caches ()
  {
    xasl_check_cache.clear ();
    for (auto &cache : xasl_sibling_check_cache)
      {
	cache.clear ();
      }
  }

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

  /* the aggregates whose result does not depend on the order of their input rows */
  static bool
  is_order_free_function (FUNC_CODE function)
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
      case PT_STDDEV:
      case PT_STDDEV_POP:
      case PT_STDDEV_SAMP:
      case PT_VARIANCE:
      case PT_VAR_POP:
      case PT_VAR_SAMP:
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

  /* the block's result does not depend on the order of its input rows. A GROUP BY is not: a column that is neither
   * a key nor an aggregate takes the value of the first row of its group. */
  static bool
  is_input_order_free (XASL_NODE *arg)
  {
    if (arg->type == HASHBUILD_PROC)
      {
	return true;
      }
    if (arg->type != BUILDVALUE_PROC || arg->proc.buildvalue.agg_list == nullptr)
      {
	return false;
      }
    for (AGGREGATE_TYPE *agg = arg->proc.buildvalue.agg_list; agg != nullptr; agg = agg->next)
      {
	if (!is_order_free_function (agg->function))
	  {
	    return false;
	  }
      }
    return true;
  }

  /* the groups read only their keys and aggregates (XASL_G_FIRST_TUPLE_NONE, proven for a hash eligible GROUP BY
   * only), and no aggregate depends on the order of its input rows */
  static bool
  is_order_free_group_by (XASL_NODE *arg)
  {
    if (arg->type != BUILDLIST_PROC || arg->proc.buildlist.groupby_list == nullptr
	|| arg->proc.buildlist.a_eval_list != nullptr || !arg->proc.buildlist.g_hash_eligible
	|| arg->proc.buildlist.g_first_tuple != XASL_G_FIRST_TUPLE_NONE)
      {
	return false;
      }
    for (AGGREGATE_TYPE *agg = arg->proc.buildlist.g_agg_list; agg != nullptr; agg = agg->next)
      {
	if (!is_order_free_function (agg->function))
	  {
	    return false;
	  }
      }
    return true;
  }

  /* the block writes its rows as its scans and joins give them: no sort, GROUP BY or analytic function */
  static bool
  is_plain_list_block (XASL_NODE *arg)
  {
    return arg->type == BUILDLIST_PROC && arg->orderby_list == nullptr && arg->option != Q_DISTINCT
	   && arg->proc.buildlist.groupby_list == nullptr && arg->proc.buildlist.a_eval_list == nullptr;
  }

  /* the block forwards the rows of the list that drives it, in the order of that list */
  static bool
  is_pass_through_list (XASL_NODE *arg)
  {
    return is_plain_list_block (arg) && arg->spec_list != nullptr && arg->spec_list->type == TARGET_LIST;
  }

  /* DISTINCT sorts the rows on all their columns */
  static bool
  is_distinct_list_block (XASL_NODE *arg)
  {
    return arg->type == BUILDLIST_PROC && arg->option == Q_DISTINCT && arg->proc.buildlist.groupby_list == nullptr
	   && arg->proc.buildlist.a_eval_list == nullptr;
  }

  /* the list keeps the order its ORDER BY (or the GROUP BY that covers it) or index scan gave it, and so does the
   * list of a block that only forwards it, whose own scan of it stays serial. A hierarchical query gives its rows in
   * the order of the hierarchy, and UNION ALL appends its operands as they are. */
  static bool
  is_ordered_list_source (XASL_NODE *src)
  {
    while (src != nullptr)
      {
	if (src->type == CTE_PROC)
	  {
	    if (src->proc.cte.recursive_part != nullptr)
	      {
		return false;
	      }
	    src = src->proc.cte.non_recursive_part;
	    continue;
	  }
	if (src->orderby_list != nullptr || is_scan_order_result (src)
	    || (src->type == BUILDLIST_PROC && (src->proc.buildlist.g_order_free & XASL_G_ORDER_ASKED) != 0))
	  {
	    return true;
	  }
	if (src->type == UNION_PROC && src->option != Q_DISTINCT)
	  {
	    return is_ordered_list_source (src->proc.union_.left) || is_ordered_list_source (src->proc.union_.right);
	  }
	if (!is_plain_list_block (src))
	  {
	    return false;
	  }
	if (src->connect_by_ptr != nullptr)
	  {
	    return true;
	  }
	if (!is_pass_through_list (src))
	  {
	    return false;
	  }
	src = src->spec_list->s.list_node.xasl_node;
      }
    return false;
  }

  /* a list that this reader alone reads: the result of a shared view has other readers, which may read it in order */
  static bool
  is_own_list_spec (const ACCESS_SPEC_TYPE *specp)
  {
    return specp->type == TARGET_LIST && specp->s.list_node.xasl_node != nullptr
	   && !ACCESS_SPEC_IS_FLAGED (specp, ACCESS_SPEC_FLAG_SHARED_VIEW_READER);
  }

  /* the lists the block reads -- by its own scan and by the later tables of its join -- are read in no observed order,
   * unless the block evaluates per row what follows the order of the rows: a session variable, a serial NEXT_VALUE,
   * a fixed-seed RAND, an SP not declared PARALLEL_ENABLE or a method. These flags do not depend on the scan flags
   * set later, the rest of the cached results may. */
  static void
  mark_list_sources_unobserved (XASL_NODE *arg)
  {
    /* a hierarchical query takes the order of its input as the order of the siblings, and its predicates may count
     * the rows in that order */
    if (arg->connect_by_ptr != nullptr)
      {
	return;
      }
    bool reads_list = false;
    for (XASL_NODE *xaslp = arg; xaslp != nullptr && !reads_list; xaslp = xaslp->scan_ptr)
      {
	for (ACCESS_SPEC_TYPE *specp = xaslp->spec_list; specp != nullptr; specp = specp->next)
	  {
	    if (is_own_list_spec (specp))
	      {
		reads_list = true;
		break;
	      }
	  }
      }
    if (!reads_list)
      {
	return;
      }
    /* check (XASL_NODE *) carries only CANNOT_PARALLEL_SCAN of if_pred and after_join_pred, and looks at neither
     * during_join_pred nor the aggregate operands */
    possible_flags flags = check<false> (arg) | check<false> (arg->if_pred) | check<false> (arg->after_join_pred)
			   | check<false> (arg->during_join_pred);
    AGGREGATE_TYPE *agg = nullptr;
    if (arg->type == BUILDVALUE_PROC)
      {
	agg = arg->proc.buildvalue.agg_list;
      }
    else if (arg->type == BUILDLIST_PROC)
      {
	agg = arg->proc.buildlist.g_agg_list;
      }
    for (; agg != nullptr; agg = agg->next)
      {
	flags |= check<false> (agg);
      }
    const bool follows_row_order = (flags & (SUBQUERY_BLOCKERS | FIXED_SEED_RAND)) != 0;
    clear_check_caches ();
    if (follows_row_order)
      {
	return;
      }
    for (XASL_NODE *xaslp = arg; xaslp != nullptr; xaslp = xaslp->scan_ptr)
      {
	for (ACCESS_SPEC_TYPE *specp = xaslp->spec_list; specp != nullptr; specp = specp->next)
	  {
	    if (is_own_list_spec (specp))
	      {
		order_unobserved_set.insert (specp->s.list_node.xasl_node);
	      }
	  }
      }
  }

  /* all but UNION ALL sort both operands on all their columns; UNION ALL appends the right one to the left one, which
   * matters only where its own rows are read in order or a limit picks the first of them, and not where its own
   * ORDER BY sorts them again */
  static void
  mark_set_operands_unobserved (XASL_NODE *arg)
  {
    if (arg->type != UNION_PROC && arg->type != DIFFERENCE_PROC && arg->type != INTERSECTION_PROC)
      {
	return;
      }
    if (arg->type == UNION_PROC && arg->option != Q_DISTINCT
	&& (arg->orderby_list == nullptr || XASL_IS_FLAGED (arg, XASL_SKIP_ORDERBY_LIST))
	&& (order_unobserved_set.count (arg) == 0 || arg->ordbynum_pred != nullptr || arg->ordbynum_val != nullptr
	    || arg->limit_row_count != nullptr))
      {
	return;
      }
    if (arg->proc.union_.left != nullptr)
      {
	order_unobserved_set.insert (arg->proc.union_.left);
      }
    if (arg->proc.union_.right != nullptr)
      {
	order_unobserved_set.insert (arg->proc.union_.right);
      }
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
	temp = sibling_check<is_outptr_list> (arg->xasl);
	result |= temp & (SESSION_STATE_ACCESS | ROW_ORDER_BOUND);
	if (is_flag_set (temp, CANNOT_PARALLEL_SCAN))
	  {
	    set_flag (result, CANNOT_PARALLEL_SCAN);
	  }
	/* the thread that evaluates this regu runs the whole subquery, so an SP or method in it
	 * counts as one written here (TYPE_SP below) */
	if (is_flag_set (temp, CANNOT_RUN_IN_WORKER))
	  {
	    set_flag (result, CANNOT_RUN_IN_WORKER);
	    set_flag (result, is_outptr_list ? CANNOT_LIST_MERGE : CANNOT_PARALLEL_SCAN);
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
	if (!px_sp_is_parallel_eligible (arg->value.sp_ptr->sig))
	  {
	    /* SP not executable in child threads. It serializes the scan only outside the
	     * output list; qo_check_serial_select_list_expr () (query_planner.c) mirrors that. */
	    set_flag (result, CANNOT_RUN_IN_WORKER);
	    set_flag (result, is_outptr_list ? CANNOT_LIST_MERGE : CANNOT_PARALLEL_SCAN);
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
	result |= temp & (SUBQUERY_BLOCKERS | FIXED_SEED_RAND);
	if (is_flag_set (temp, CANNOT_PARALLEL_SCAN))
	  {
	    set_flag (result, CANNOT_PARALLEL_SCAN);
	  }
	else
	  {
	    set_flag (result, CANNOT_LIST_MERGE);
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

  /* a seeded RAND, DRAND, RANDOM or DRANDOM call whose seed is fixed in the statement: the call keeps one generator
   * in its node and the rows take its sequence (fetch_op_rand ()), and each worker's copy of the node would start
   * the sequence again (CBRD-28149) */
  static bool
  is_fixed_seed_rand (const ARITH_TYPE *arg)
  {
    if (arg->opcode != T_RAND && arg->opcode != T_RANDOM && arg->opcode != T_DRAND && arg->opcode != T_DRANDOM)
      {
	return false;
      }

    /* the third operand, a TYPE_DBVAL (pt_make_regu_constant ()), is 1 when the call reseeds on every evaluation
     * and 0 when it keeps one generator; an unseeded call has none (pt_make_regu_rand ()) */
    const REGU_VARIABLE *reseeds = arg->thirdptr;
    if (reseeds == nullptr)
      {
	return false;
      }

    /* anything but a known nonzero value keeps the generator, as fetch_rand_reseeds () reads it */
    const DB_VALUE *value = &reseeds->value.dbval;
    return reseeds->type != TYPE_DBVAL || DB_IS_NULL (value) || db_get_int (value) == 0;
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
    if (is_fixed_seed_rand (arg))
      {
	set_flag (result, FIXED_SEED_RAND);
      }
    if (arg->opcode == T_TRACE_STATS || arg->opcode == T_EVALUATE_VARIABLE || arg->opcode == T_DEFINE_VARIABLE)
      {
	set_flag (result, SESSION_STATE_ACCESS);
      }
    if (arg->opcode == T_NEXT_VALUE)
      {
	set_flag (result, ROW_ORDER_BOUND);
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
	result |= check<false> (arg->where_pred);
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
	result |= check<false> (arg->where_pred);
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
	set_flag (result, CANNOT_LIST_MERGE);
	set_flag (result, CANNOT_BUILDVALUE_OPT);
      }
    if (arg->type == TARGET_CLASS || arg->type == TARGET_LIST)
      {
	result |= check<false> (arg->s.cls_node.cls_regu_list_pred);
	result |= check<false> (arg->s.cls_node.cls_regu_list_rest);
	result |= check<false> (arg->where_pred);
      }

    /* the key filter and key ranges are evaluated by the thread that runs this scan too, for an NL
     * inner at every outer row. Only an SP, a method, a session state access or a fixed-seed RAND
     * there counts. */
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
	temp |= check<false> (arg->s.hash_probe_node.probe_key_list);
      }
    if (is_flag_set (temp, CANNOT_RUN_IN_WORKER))
      {
	set_flag (result, CANNOT_RUN_IN_WORKER);
	set_flag (result, CANNOT_PARALLEL_SCAN);
      }
    result |= temp & (SESSION_STATE_ACCESS | ROW_ORDER_BOUND | FIXED_SEED_RAND);
    return result;
  }

  template <bool is_outptr_list>
  possible_flags sibling_check (XASL_NODE *sibling, bool leader_builds)
  {
    if (!sibling)
      {
	return 0;
      }

    const int cache_idx = (is_outptr_list ? 1 : 0) | (leader_builds ? 2 : 0);
    cubmem::unordered_map<XASL_NODE *, possible_flags> &cache = xasl_sibling_check_cache[cache_idx];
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
	if (is_flag_set (temp, CANNOT_PARALLEL_SCAN))
	  {
	    set_flag (result, CANNOT_PARALLEL_SCAN);
	  }
	/* a correlated subquery runs again at every row of this block */
	result |= temp & (SUBQUERY_BLOCKERS | FIXED_SEED_RAND);
      }

    if (sibling->connect_by_ptr)
      {
	set_flag (result, CANNOT_LIST_MERGE);
      }

    if (sibling->after_join_pred)
      {
	temp = check<is_outptr_list> (sibling->after_join_pred);
	if (is_flag_set (temp, CANNOT_PARALLEL_SCAN))
	  {
	    set_flag (result, CANNOT_PARALLEL_SCAN);
	  }
	result |= temp & (SUBQUERY_BLOCKERS | FIXED_SEED_RAND);
      }

    if (sibling->if_pred)
      {
	temp = check<is_outptr_list> (sibling->if_pred);
	if (is_flag_set (temp, CANNOT_PARALLEL_SCAN))
	  {
	    set_flag (result, CANNOT_PARALLEL_SCAN);
	  }
	result |= temp & (SUBQUERY_BLOCKERS | FIXED_SEED_RAND);
      }

    if ((sibling->instnum_pred || sibling->instnum_val) && !is_renumberable_instnum (sibling)
	&& !is_atomic_instnum_eligible (sibling))
      {
	set_flag (result, CANNOT_LIST_MERGE);
      }

    for (ACCESS_SPEC_TYPE *specp = sibling->spec_list; specp; specp = specp->next)
      {
	result |= sibling_check<is_outptr_list> (specp);
      }

    /* the thread that runs this block evaluates the rest of it as well: its select list, aggregates,
     * GROUP BY / analytic lists, later join tables, merged method scans, hierarchical query and nested
     * blocks. Of these only an SP, a method, a session state access or a fixed-seed RAND counts. */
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
    if (sibling->ordby_post_outptr_list)
      {
	/* CBRD-28839: the output items evaluated after the sort */
	temp |= check<false> (sibling->ordby_post_outptr_list->valptrp);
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
    /* FIXED_SEED_RAND stays a bit: check () turns it into CANNOT_PARALLEL_SCAN for a join stage of the scan or a
     * correlated subquery, and drops it for a subquery that runs once for the block */
    result |= temp & (SUBQUERY_BLOCKERS | FIXED_SEED_RAND);
    if (is_flag_set (result, SESSION_STATE_ACCESS))
      {
	set_flag (result, CANNOT_PARALLEL_SCAN);
      }

    cache[sibling] = result;
    return result;
  }

  using dptr_walk_cache_t = cubmem::unordered_map<XASL_NODE *, bool>;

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
	flags |= check<false> (arg->during_join_pred);
	for (ACCESS_SPEC_TYPE *specp = arg->spec_list; specp; specp = specp->next)
	  {
	    if (specp->type == TARGET_HASH_PROBE)
	      {
		/* the clone that runs this block builds and probes its own hash table */
		flags |= check<false> (specp->s.hash_probe_node.probe_key_list);
	      }
	    else
	      {
		flags |= check<false> (specp);
	      }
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
    if (arg->ordby_post_outptr_list)
      {
	/* CBRD-28839: the output items evaluated after the sort */
	flags |= check<false> (arg->ordby_post_outptr_list->valptrp);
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
    dptr_walk_cache_t cache (cubmem::req_heap_id (SHMEM_ID_QUERY_MGR));
    return dptr_subtree_worker_safe_impl (arg, is_scan_level, cache);
  }

  template <bool is_outptr_list>
  possible_flags check (XASL_NODE *arg)
  {
    if (!arg)
      {
	return 0;
      }

    auto it = xasl_check_cache.find (arg);
    if (it != xasl_check_cache.end ())
      {
	return it->second;
      }

    /* mark visited (sentinel 0) before recursing — breaks XASL ref cycles. */
    xasl_check_cache[arg] = 0;

    possible_flags result = 0, temp = 0;
    bool buildvalue_opt = false;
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
	set_flag (result, CANNOT_LIST_MERGE);
	/* an output list that reads a column of the scan needs the row loop, which keeps the last row it aggregates
	 * (XASL_OUTPUT_READS_SCAN, qexec_keep_last_row ()): workers that aggregate on their own leave the leader no
	 * row, so the column came out NULL.  Row by row the leader runs that loop. */
	if (arg->proc.buildvalue.agg_list && !XASL_IS_FLAGED (arg, XASL_OUTPUT_READS_SCAN))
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
		temp |= check<false> (agg_it);
		if (is_flag_set (temp, CANNOT_PARALLEL_SCAN) || is_flag_set (temp, FIXED_SEED_RAND))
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

    cubmem::unordered_set<XASL_NODE *> dptrs (cubmem::req_heap_id (SHMEM_ID_QUERY_MGR));
    for (XASL_NODE *xaslp1 = arg; xaslp1; xaslp1 = xaslp1->scan_ptr)
      {
	for (XASL_NODE *xaslp2 = xaslp1->dptr_list; xaslp2; xaslp2 = xaslp2->next)
	  {
	    dptrs.insert (xaslp2);
	  }
      }

    for (XASL_NODE *xaslp : dptrs)
      {
	/* a correlated subquery runs again at every outer row */
	temp = sibling_check<false> (xaslp);
	result |= temp & FIXED_SEED_RAND;
	if (XASL_IS_FLAGED (xaslp, XASL_LINK_TO_REGU_VARIABLE))
	  {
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
	for (XASL_NODE *xaslp = arg->scan_ptr; xaslp; xaslp = xaslp->scan_ptr)
	  {
	    result |= sibling_check<is_outptr_list> (xaslp, true);
	  }
      }

    if (arg->connect_by_ptr)
      {
	set_flag (result, CANNOT_LIST_MERGE);
	buildvalue_opt = false;
      }

    if (arg->after_join_pred)
      {
	temp = check<is_outptr_list> (arg->after_join_pred);
	if (is_flag_set (temp, CANNOT_PARALLEL_SCAN))
	  {
	    set_flag (result, CANNOT_PARALLEL_SCAN);
	  }
	result |= temp & FIXED_SEED_RAND;
      }

    if (arg->if_pred)
      {
	temp = check<is_outptr_list> (arg->if_pred);
	if (is_flag_set (temp, CANNOT_PARALLEL_SCAN))
	  {
	    set_flag (result, CANNOT_PARALLEL_SCAN);
	  }
	result |= temp & FIXED_SEED_RAND;
      }

    if (arg->instnum_pred || arg->instnum_val)
      {
	buildvalue_opt = false;
	if (!is_renumberable_instnum (arg) && !is_atomic_instnum_eligible (arg))
	  {
	    set_flag (result, CANNOT_LIST_MERGE);
	  }
      }

    if (arg->outptr_list)
      {
	result |= check<true> (arg->outptr_list->valptrp);
      }
    if (arg->ordby_post_outptr_list)
      {
	/* CBRD-28839: the output items evaluated after the sort */
	result |= check<true> (arg->ordby_post_outptr_list->valptrp);
      }

    for (ACCESS_SPEC_TYPE *specp = arg->spec_list; specp; specp = specp->next)
      {
	result |= check<false> (specp);
      }
    for (ACCESS_SPEC_TYPE *specp = arg->merge_spec; specp; specp = specp->next)
      {
	result |= check<false> (specp);
      }

    if (!buildvalue_opt)
      {
	set_flag (result, CANNOT_BUILDVALUE_OPT);
      }

    /* the block evaluates the call at every row of its scan, in each worker's copy of the plan: in its own
     * predicates and lists, in a join stage or in a correlated subquery */
    if (is_flag_set (result, FIXED_SEED_RAND))
      {
	set_flag (result, CANNOT_PARALLEL_SCAN);
      }

    /* Update cache with computed result */
    xasl_check_cache[arg] = result;

    return result;
  }

  /* a hash join that is to run serially keeps the scan of its own block serial; a block that a worker runs by itself
   * (a subquery, a dptr) runs its hash joins serially in the worker, so the checks a worker relies on skip this */
  static possible_flags
  check_own_hash_join (const XASL_NODE *arg)
  {
    possible_flags result = 0;

    if (arg->type == HASHBUILD_PROC
	&& (arg->parallelism == 0 || arg->parallelism == 1 || arg->spec_list == nullptr
	    || arg->spec_list->next != nullptr || arg->spec_list->pruning_type != DB_NOT_PARTITIONED_CLASS
	    || ACCESS_SPEC_IS_FLAGED (arg->spec_list, ACCESS_SPEC_FLAG_NO_PARALLEL_SCAN)))
      {
	set_flag (result, CANNOT_PARALLEL_SCAN);
      }
    for (const XASL_NODE *xaslp = arg->scan_ptr; xaslp; xaslp = xaslp->scan_ptr)
      {
	for (const ACCESS_SPEC_TYPE *specp = xaslp->spec_list; specp; specp = specp->next)
	  {
	    if (specp->type == TARGET_HASH_PROBE && ACCESS_SPEC_IS_FLAGED (specp, ACCESS_SPEC_FLAG_NO_PARALLEL_SCAN))
	      {
		set_flag (result, CANNOT_PARALLEL_SCAN);
	      }
	  }
      }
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

    const bool has_instnum = (arg->instnum_pred != nullptr || arg->instnum_val != nullptr);
    /* ORDER BY decides the output order of such a block, whatever the order of its input rows */
    const bool sorts_own_output = arg->type == BUILDLIST_PROC && arg->orderby_list != nullptr && !has_instnum
				  && !XASL_IS_FLAGED (arg, XASL_SKIP_ORDERBY_LIST)
				  && arg->proc.buildlist.groupby_list == nullptr && arg->proc.buildlist.a_eval_list == nullptr;
    const bool ignores_input_order = is_input_order_free (arg) || is_distinct_list_block (arg)
				     || is_order_free_group_by (arg)
				     || (is_plain_list_block (arg) && order_unobserved_set.count (arg) != 0);
    if ((ignores_input_order && !has_instnum) || sorts_own_output)
      {
	mark_list_sources_unobserved (arg);
      }
    mark_set_operands_unobserved (arg);
    /* a hash build reads its input in no order whatever reads the join; marked before that input is visited */
    for (XASL_NODE *xaslp = arg; xaslp != nullptr; xaslp = xaslp->scan_ptr)
      {
	for (XASL_NODE *ap = xaslp->aptr_list; ap != nullptr; ap = ap->next)
	  {
	    if (ap->type == HASHBUILD_PROC)
	      {
		mark_list_sources_unobserved (ap);
	      }
	  }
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
    result |= check_own_hash_join (arg);

    /* index keys and a temp list (possibly a sorted result) have a row order that ROWNUM must follow;
     * only a heap has none, so inst_num runs in parallel on heap specs only */
    const bool block_index_spec = has_instnum
				  || XASL_IS_FLAGED (arg, XASL_ANALYTIC_SKIP_SORT)
				  || XASL_IS_FLAGED (arg, XASL_ANALYTIC_USES_LIMIT_OPT);
    const bool block_list_spec = has_instnum;
    /* the workers' lists are concatenated in no fixed order, so an ordered list is read serially unless the block's
     * result ignores the order; ROWNUM numbers the rows in that order even under a block that does */
    const bool block_ordered_list = !ignores_input_order || has_instnum;

    /* a groupby skip that runs in parallel keeps the group order its ORDER BY skipped: the leader merges in key order;
     * otherwise the list keeps the scan order when ORDER BY was skipped or its sort is skipped at run time */
    const bool block_all_specs = (XASL_IS_FLAGED (arg, XASL_SKIP_ORDERBY_LIST) && !is_groupby_skip_parallel (arg))
				 || is_scan_order_result (arg);

    /* the check of the block alone, before its statement is checked, takes its rows as read in no order */
    XASL_CLEAR_FLAG (arg, XASL_HASH_PROBE_EXCHANGE_ELIGIBLE);

    if (is_flag_set (result, CANNOT_PARALLEL_SCAN) || block_all_specs)
      {
	for (ACCESS_SPEC_TYPE *specp = arg->spec_list; specp; specp = specp->next)
	  {
	    ACCESS_SPEC_SET_FLAG (specp, ACCESS_SPEC_FLAG_NO_PARALLEL_SCAN);
	  }
      }
    else
      {
	for (ACCESS_SPEC_TYPE *specp = arg->spec_list; specp; specp = specp->next)
	  {
	    if (block_index_spec && specp->type == TARGET_CLASS && specp->access == ACCESS_METHOD_INDEX)
	      {
		ACCESS_SPEC_SET_FLAG (specp, ACCESS_SPEC_FLAG_NO_PARALLEL_SCAN);
	      }
	    if (specp->type == TARGET_LIST
		&& (block_list_spec
		    || (block_ordered_list && !sorts_own_output && is_ordered_list_source (specp->s.list_node.xasl_node))))
	      {
		ACCESS_SPEC_SET_FLAG (specp, ACCESS_SPEC_FLAG_NO_PARALLEL_SCAN);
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

		/* list merge blocked → row-by-row fallback. */
		for (ACCESS_SPEC_TYPE *specp = arg->spec_list; specp; specp = specp->next)
		  {
		    ACCESS_SPEC_UNSET_FLAG (specp, ACCESS_SPEC_FLAG_MERGEABLE_LIST);
		    if (nonlinked_dptr || specp->type == TARGET_LIST
			|| (specp->type == TARGET_CLASS && specp->access == ACCESS_METHOD_INDEX))
		      {
			ACCESS_SPEC_SET_FLAG (specp, ACCESS_SPEC_FLAG_NO_PARALLEL_SCAN);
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
	    /* the exchange would hand the rows of an ordered list read serially to the workers out of order */
	    && ! (block_ordered_list && !sorts_own_output && arg->spec_list->type == TARGET_LIST
		  && is_ordered_list_source (arg->spec_list->s.list_node.xasl_node))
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
 * check () -- are repeated on the parse tree in qo_query_serial_level () (query_planner.c), and the
 * block side of the serial scan of an ordered list in qo_query_reads_list_in_order (). Change
 * both together. */
extern int
scan_check_parallel_scan_possible (XASL_NODE *xasl, bool is_statement)
{
  parallel_scan::clear_check_caches ();
  parallel_scan::xasl_processing_set.clear ();
  parallel_scan::order_unobserved_set.clear ();
  if (!is_statement)
    {
      /* who reads the block's rows is known only when its statement is checked */
      parallel_scan::order_unobserved_set.insert (xasl);
    }

  parallel_scan::process_xasl_node_recursive (xasl);

  parallel_scan::clear_check_caches ();
  parallel_scan::xasl_processing_set.clear ();
  parallel_scan::order_unobserved_set.clear ();

  return NO_ERROR;
}

/* the optimizer costs the scan of a derived table's list as serial where a block that reads it in order would keep
 * it serial (qo_scan_runs_parallel ()) */
extern bool
scan_is_ordered_list_source (XASL_NODE *xasl)
{
  return parallel_scan::is_ordered_list_source (xasl);
}
