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
 * query_graph.c - builds a query graph from a parse tree and
 * 			transforms the tree by unfolding path expressions.
 */

#ident "$Id$"

#include "config.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <math.h>
#include <assert.h>
#include <stdint.h>
#if !defined(WINDOWS)
#include <values.h>
#endif /* !WINDOWS */

#include "parser.h"
#include "error_code.h"
#include "error_manager.h"
#include "object_primitive.h"
#include "object_representation.h"
#include "optimizer.h"
#include "query_graph.h"
#include "query_planner.h"
#include "row_snapshot_cl.hpp"
#include "schema_manager.h"
#include "semantic_check.h"
#include "statistics.h"
#include "system_parameter.h"
#include "environment_variable.h"
#include "xasl_generation.h"
#include "query_list.h"
#include "db.h"
#include "system_parameter.h"
#include "memory_alloc.h"
#include "environment_variable.h"
#include "util_func.h"
#include "locator_cl.h"
#include "object_domain.h"
#include "network_interface_cl.h"
#include "dbtype.h"
#include "xasl.h"
#include "px_scan_checker.hpp"

/* figure out how many bytes a QO_USING_INDEX struct with n entries requires */
#define SIZEOF_USING_INDEX(n) \
    (sizeof(QO_USING_INDEX) + (((n)-1) * sizeof(QO_USING_INDEX_ENTRY)))

/* any number that won't overlap PT_MISC_TYPE */
#define PREDICATE_TERM  -2

#define RANK_DEFAULT       0	/* default */
#define RANK_NAME          RANK_DEFAULT	/* name -- use default */
#define RANK_VALUE         RANK_DEFAULT	/* value -- use default */
#define RANK_EXPR_LIGHT    1	/* Group 1 */
#define RANK_EXPR_MEDIUM   2	/* Group 2 */
#define RANK_EXPR_HEAVY    3	/* Group 3 */
#define RANK_EXPR_FUNCTION 4	/* agg function, set */
#define RANK_QUERY         8	/* subquery */

/*  log2(sizeof(POINTER)) */
#if __WORDSIZE == 64
/*  log2(8) */
#define LOG2_SIZEOF_POINTER 3
#else
/*  log2(4) */
#define LOG2_SIZEOF_POINTER 2
#endif

/*
 * Figure out how many bytes a QO_INDEX struct with n entries requires.
 */
#define SIZEOF_INDEX(n) \
    (sizeof(QO_INDEX) + (((n)-1)* sizeof(QO_INDEX_ENTRY)))

/*
 * Figure out how many bytes a QO_CLASS_INFO struct with n entries requires.
 */
#define SIZEOF_CLASS_INFO(n) \
    (sizeof(QO_CLASS_INFO) + (((n)-1) * sizeof(QO_CLASS_INFO_ENTRY)))

/*
 * Figure out how many bytes a pkeys[] struct with n entries requires.
 */
#define SIZEOF_ATTR_CUM_STATS_PKEYS(n) \
    ((n) * sizeof(INT64))

#define NOMINAL_HEAP_SIZE(class)	200	/* pages */
#define NOMINAL_OBJECT_SIZE(class)	 64	/* bytes */

/* Figure out how many bytes a QO_NODE_INDEX struct with n entries requires. */
#define SIZEOF_NODE_INDEX(n) \
    (sizeof(QO_NODE_INDEX) + (((n)-1)* sizeof(QO_NODE_INDEX_ENTRY)))

#define EXCHANGE_BUILDER(type,e0,e1) \
    do { type _tmp = e0; e0 = e1; e1 = _tmp; } while (0)

#define TERMCLASS_EXCHANGE(e0,e1)  EXCHANGE_BUILDER(QO_TERMCLASS,e0,e1)
#define DOUBLE_EXCHANGE(e0,e1)     EXCHANGE_BUILDER(double,e0,e1)
#define PT_NODE_EXCHANGE(e0,e1)    EXCHANGE_BUILDER(PT_NODE *,e0,e1)
#define INT_EXCHANGE(e0,e1)        EXCHANGE_BUILDER(int,e0,e1)
#define SEGMENTPTR_EXCHANGE(e0,e1) EXCHANGE_BUILDER(QO_SEGMENT *,e0,e1)
#define NODEPTR_EXCHANGE(e0,e1)    EXCHANGE_BUILDER(QO_NODE *,e0,e1)
#define EQCLASSPTR_EXCHANGE(e0,e1) EXCHANGE_BUILDER(QO_EQCLASS *,e0,e1)
#define BOOL_EXCHANGE(e0,e1)       EXCHANGE_BUILDER(bool,e0,e1)
#define JOIN_TYPE_EXCHANGE(e0,e1)  EXCHANGE_BUILDER(JOIN_TYPE,e0,e1)
#define FLAG_EXCHANGE(e0,e1)       EXCHANGE_BUILDER(int,e0,e1)
#define INT_PTR_EXCHANGE(e0,e1)    EXCHANGE_BUILDER(int *,e0,e1)

#define BITSET_EXCHANGE(s0,s1)     bitset_exchange(&(s0), &(s1))

#define PUT_FLAG(cond, flag) \
    do { \
	if (cond) { \
	    if (extra_info++) { \
	        fputs(flag, f); \
	    } else { \
		fputs(" (", f); \
		fputs(flag, f); \
	    } \
	} \
    } while (0)
typedef enum
{
  QO_BUILD_ENTITY = 0x01,	/* 0000 0001 */
  QO_BUILD_PATH = 0x02		/* 0000 0010 */
} QO_BUILD_STATUS;

typedef struct walk_info WALK_INFO;
struct walk_info
{
  QO_ENV *env;
  QO_TERM *term;
};

typedef struct qo_implied_join_pair QO_IMPLIED_JOIN_PAIR;
struct qo_implied_join_pair
{
  QO_SEGMENT *head_seg;
  QO_SEGMENT *tail_seg;
};

double QO_INFINITY = 0.0;

static QO_PLAN *qo_optimize_helper (QO_ENV * env);
static QO_NODE *qo_add_node (PT_NODE * entity, QO_ENV * env);
static QO_SEGMENT *qo_insert_segment (QO_NODE * head, QO_NODE * tail, PT_NODE * node, QO_ENV * env,
				      const char *expr_str);
static QO_SEGMENT *qo_join_segment (QO_NODE * head, QO_NODE * tail, PT_NODE * name, QO_ENV * env);
static PT_NODE *qo_add_final_segment (PARSER_CONTEXT * parser, PT_NODE * tree, void *arg, int *continue_walk);
static PT_NODE *qo_add_output_segment (PARSER_CONTEXT * parser, PT_NODE * tree, void *arg, int *continue_walk);
static QO_TERM *qo_add_term (PT_NODE * conjunct, int term_type, QO_ENV * env);
static void qo_add_dep_term (QO_NODE * derived_node, BITSET * depend_nodes, BITSET * depend_segs, QO_ENV * env);
static QO_TERM *qo_add_dummy_join_term (QO_ENV * env, QO_NODE * p_node, QO_NODE * on_node);
static QO_TERM *qo_add_inner_dummy_join_term (QO_ENV * env, QO_NODE * head_node, QO_NODE * tail_node);
static void qo_add_connected_dummy_join_terms (QO_ENV * env);
static void qo_add_cross_dummy_join_terms (QO_ENV * env);
static void qo_get_joined_nodes (QO_ENV * env, BITSET * scope_set, int node_idx, BITSET * node_set);
static bool qo_can_visit_all_nodes (QO_ENV * env, BITSET * node_set);
static void qo_analyze_term (QO_TERM * term, int term_type);
static PT_NODE *set_seg_expr (PARSER_CONTEXT * parser, PT_NODE * tree, void *arg, int *continue_walk);
static void set_seg_node (PT_NODE * attr, QO_ENV * env, BITSET * bitset);
static QO_ENV *qo_env_init (PARSER_CONTEXT * parser, PT_NODE * query);
static bool qo_validate (QO_ENV * env);
static PT_NODE *build_query_graph (PARSER_CONTEXT * parser, PT_NODE * tree, void *arg, int *continue_walk);
static PT_NODE *build_query_graph_post (PARSER_CONTEXT * parser, PT_NODE * tree, void *arg, int *continue_walk);
static PT_NODE *build_query_graph_function_index (PARSER_CONTEXT * parser, PT_NODE * tree, void *arg,
						  int *continue_walk);
static QO_NODE *build_graph_for_entity (QO_ENV * env, PT_NODE * entity, QO_BUILD_STATUS status);
static PT_NODE *graph_size_select (PARSER_CONTEXT * parser, PT_NODE * tree, void *arg, int *continue_walk);
static void graph_size_for_entity (QO_ENV * env, PT_NODE * entity);
static bool is_dependent_table (PT_NODE * entity);
static void get_term_subqueries (QO_ENV * env, QO_TERM * term);
static void get_term_rank (QO_ENV * env, QO_TERM * term);
static PT_NODE *check_subquery_pre (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk);
static bool is_local_name (QO_ENV * env, PT_NODE * expr);
static void get_local_subqueries (QO_ENV * env, PT_NODE * tree);
static PT_NODE *get_local_subqueries_pre (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk);
static void get_rank (QO_ENV * env);
static PT_NODE *get_referenced_attrs (PT_NODE * entity);
static bool expr_is_mergable (PT_NODE * pt_expr);
static bool qo_is_transitive_equality (PT_NODE * pt_expr);
static void add_hint (QO_ENV * env, PT_NODE * tree);
static void add_using_index (QO_ENV * env, PT_NODE * using_index);
static int get_opcode_rank (PT_OP_TYPE opcode);
static int get_expr_fcode_rank (FUNC_CODE fcode);
static int get_operand_rank (PT_NODE * node);
static int count_classes (PT_NODE * p);
static QO_CLASS_INFO_ENTRY *grok_classes (QO_ENV * env, PT_NODE * dom_set, QO_CLASS_INFO_ENTRY * info);
static int qo_data_compare (DB_DATA * data1, DB_DATA * data2, DB_TYPE type);
static void qo_estimate_statistics (MOP class_mop, CLASS_STATS *);

static void qo_node_free (QO_NODE *);
static void qo_node_dump (QO_NODE *, FILE *);
static void qo_node_add_sarg (QO_NODE *, QO_TERM *);
static int qo_row_snapshot_apply (QO_ENV * env, bool * repriced);
static void qo_sort_edges_by_selectivity (QO_ENV * env);
static bool qo_row_snapshot_join_term (QO_TERM * term);
static QO_TERM *qo_derived_term_origin (QO_ENV * env, QO_TERM * derived, int idx, BITSET * taken);
static void qo_derived_term_compensate (QO_ENV * env);

static void qo_seg_free (QO_SEGMENT *);

static QO_EQCLASS *qo_eqclass_new (QO_ENV *);
static void qo_eqclass_free (QO_EQCLASS *);
static void qo_eqclass_add (QO_EQCLASS *, QO_SEGMENT *);
static void qo_eqclass_dump (QO_EQCLASS *, FILE *);

static void qo_term_free (QO_TERM *);
static void qo_term_dump (QO_TERM *, FILE *);
static void qo_subquery_dump (QO_ENV *, QO_SUBQUERY *, FILE *);
static void qo_subquery_free (QO_SUBQUERY *);

static void qo_partition_init (QO_ENV *, QO_PARTITION *, int);
static void qo_partition_free (QO_PARTITION *);
static void qo_partition_dump (QO_PARTITION *, FILE *);
static void qo_find_index_terms (QO_ENV * env, BITSET * segsp, QO_INDEX_ENTRY * index_entry);
static void qo_find_index_seg_terms (QO_ENV * env, QO_INDEX_ENTRY * index_entry, int idx, BITSET * index_segsp);
static bool qo_find_index_segs (QO_ENV *, SM_CLASS_CONSTRAINT *, QO_NODE *, int *, int, int *, BITSET *);
static bool qo_is_coverage_index (QO_ENV * env, QO_NODE * nodep, QO_INDEX_ENTRY * index_entry);
static void qo_find_node_indexes (QO_ENV *, QO_NODE *);
static int is_equivalent_indexes (QO_INDEX_ENTRY * index1, QO_INDEX_ENTRY * index2);
static int qo_find_matching_index (QO_INDEX_ENTRY * index_entry, QO_INDEX * class_indexes);
static QO_INDEX_ENTRY *is_index_compatible (QO_CLASS_INFO * class_info, int n, QO_INDEX_ENTRY * index_entry);

static void qo_discover_sort_limit_nodes (QO_ENV * env);
static void qo_equivalence (QO_SEGMENT *, QO_SEGMENT *);
static void qo_seg_nodes (QO_ENV *, BITSET *, BITSET *);
static QO_ENV *qo_env_new (PARSER_CONTEXT *, PT_NODE *);
static void qo_discover_indexes (QO_ENV *);
static void qo_assign_eq_classes (QO_ENV *);
static void qo_generate_implied_join_terms (QO_ENV *);
static void qo_build_implied_seg_roots (QO_ENV * env, int *root_arr);
static int qo_collect_implied_join_pairs (QO_ENV * env, int *root_arr, int *segs_arr,
					  QO_IMPLIED_JOIN_PAIR ** pairs_p, int *count_p, int *cap_p);
static void qo_discover_edges (QO_ENV *);
static void qo_add_null_supplier_dep_set (QO_ENV *);
static void qo_get_on_cond_null_suppliers (QO_ENV * env, QO_NODE * node, BITSET * suppliers);
static bool qo_refs_path_node (QO_ENV * env, BITSET * refs);
static void qo_add_path_head_nodes (QO_ENV * env, BITSET * nodes);
static void qo_get_null_suppliers_of_nodes (QO_ENV * env, QO_NODE * node, BITSET * refs, BITSET * suppliers);
static void qo_classify_outerjoin_terms (QO_ENV *);
static void qo_classify_antijoin_terms (QO_ENV *);
static void qo_classify_hashable_terms (QO_ENV *);
static void qo_term_clear (QO_ENV *, int);
static void qo_seg_clear (QO_ENV *, int);
static void qo_node_clear (QO_ENV *, int);
static void qo_get_index_info (QO_ENV * env, QO_NODE * node);
static void qo_free_index (QO_ENV * env, QO_INDEX *);
static QO_INDEX *qo_alloc_index (QO_ENV * env, int);
static void qo_free_node_index_info (QO_ENV * env, QO_NODE_INDEX * node_indexp);
static void qo_free_attr_info (QO_ENV * env, QO_ATTR_INFO * info);
static bool qo_histogram_value_equals (DB_VALUE * copy, DB_VALUE * src);
static DB_VALUE *qo_copy_histogram_value (PARSER_CONTEXT * parser, DB_VALUE * src, DB_VALUE * prev);
static QO_ATTR_INFO *qo_get_attr_info (QO_ENV * env, QO_SEGMENT * seg);
static QO_ATTR_INFO *qo_get_attr_info_func_index (QO_ENV * env, QO_SEGMENT * seg, const char *expr_str);
static void qo_free_class_info (QO_ENV * env, QO_CLASS_INFO *);
static QO_CLASS_INFO *qo_get_class_info (QO_ENV * env, QO_NODE * node);
static QO_SEGMENT *qo_eqclass_wrt (QO_EQCLASS *, BITSET *);
static void qo_env_dump (QO_ENV *, FILE *);
static int qo_get_ils_prefix_length (QO_ENV * env, QO_NODE * nodep, QO_INDEX_ENTRY * index_entry);
static bool qo_all_null_key_rejected (QO_ENV * env, QO_NODE * nodep, QO_INDEX_ENTRY * index_entry);
static PT_NODE *qo_ils_agg_arg_pre (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk);

/* CBRD-28564: the node a loose index scan reads for a single tuple query, and whether every aggregate seen so far
 * reads a plain column of it (qo_ils_agg_arg_pre ()) */
typedef struct qo_ils_agg_check QO_ILS_AGG_CHECK;
struct qo_ils_agg_check
{
  UINTPTR spec_id;
  bool plain;
};

/* the select list and the ORDER BY of the query, and whether an analytic function seen so far reads rows that a
 * SORT-LIMIT plan drops (qo_check_sort_limit_analytic_pre ()) */
typedef struct qo_sort_limit_analytic_check QO_SORT_LIMIT_ANALYTIC_CHECK;
struct qo_sort_limit_analytic_check
{
  PT_NODE *select_list;
  PT_NODE *order_by;
  bool needs_all_rows;
};
static bool qo_is_iss_index (QO_ENV * env, QO_NODE * nodep, QO_INDEX_ENTRY * index_entry);
static bool qo_is_window_col_of_order_by (PARSER_CONTEXT * parser, PT_NODE * select_list, PT_NODE * window_col,
					  PT_NODE * query_col);
static bool qo_is_analytic_of_preceding_rows (const PT_NODE * func);
static PT_NODE *qo_check_sort_limit_analytic_pre (PARSER_CONTEXT * parser, PT_NODE * node, void *arg,
						  int *continue_walk);
static void qo_discover_sort_limit_join_nodes (QO_ENV * env, QO_NODE * nodep, BITSET * order_nodes, BITSET * dep_nodes);
static bool qo_is_pk_fk_full_join (QO_ENV * env, QO_NODE * fk_node, QO_NODE * pk_node);
static QO_TERM *qo_find_equi_join_term (QO_ENV * env, QO_SEGMENT * seg1, QO_SEGMENT * seg2);
static int qo_match_fk_prefix (QO_ENV * env, QO_INDEX_ENTRY * fk_idx, QO_INDEX_ENTRY * pk_idx,
			       QO_SEGMENT ** fk_col_segs_out, QO_EQCLASS ** col_eqclasses_out,
			       QO_TERM ** col_terms_out);
static void qo_mark_fk_join_selectivity_floor (QO_ENV * env);
static bool qo_is_non_mvcc_class_with_index (QO_CLASS_INFO_ENTRY * class_entry_p);

/*
 * qo_get_optimization_param () - Return the current value of some (global)
 *				  optimization parameter
 *   return: int
 *   retval(in): pointer to area to receive info
 *   param(in): what parameter to retrieve
 *   ...(in): parameter-specific parameters
 */
void
qo_get_optimization_param (void *retval, int param, ...)
{
  char *buf;
  va_list args;

  va_start (args, param);

  switch (param)
    {
    case QO_PARAM_LEVEL:
      *(int *) retval = prm_get_integer_value (PRM_ID_OPTIMIZATION_LEVEL);
      break;
    case QO_PARAM_COST:
      buf = (char *) retval;
      buf[0] = (char) qo_plan_get_cost_fn (va_arg (args, char *));
      buf[1] = '\0';
      break;
    }

  va_end (args);
}

/*
 * qo_need_skip_execution (void) - check execution level and return skip or not
 *
 *   return: bool
 */
bool
qo_need_skip_execution (void)
{
  int level;

  qo_get_optimization_param (&level, QO_PARAM_LEVEL);

  return level & 0x02;
}

/*
 * qo_set_optimization_param () - Return the old value of some (global)
 *				  optimization param, and set the global
 *				  param to the new value
 *   return: int
 *   retval(in): pointer to area to receive info about old value
 *   param(in): what parameter to retrieve
 *   ...(in): parameter-specific parameters
 */
void
qo_set_optimization_param (void *retval, int param, ...)
{
  va_list args;
  va_start (args, param);

  switch (param)
    {
    case QO_PARAM_LEVEL:
      if (retval)
	{
	  *(int *) retval = prm_get_integer_value (PRM_ID_OPTIMIZATION_LEVEL);
	}
      prm_set_integer_value (PRM_ID_OPTIMIZATION_LEVEL, va_arg (args, int));
      break;

    case QO_PARAM_COST:
      {
	const char *plan_name;
	int cost_fn;

	plan_name = va_arg (args, char *);
	cost_fn = va_arg (args, int);
	plan_name = qo_plan_set_cost_fn (plan_name, cost_fn);
	if (retval)
	  {
	    *(const char **) retval = plan_name;
	  }
	break;
      }
    }

  va_end (args);
}

/*
 * qo_split_and_terms () - turn the conjunctions on a CNF list into terms of their own
 *   return: the list
 *   parser(in):
 *   list(in/out): a WHERE or an ON condition, as a CNF list
 *
 * Note: a term the planner takes is a predicate or a disjunction; a conjunction has no term class, and
 *	 qo_analyze_term () gives up the plan, which fails the statement with "Outer join query optimization
 *	 failed.".  The rewrites keep the list in that shape (qo_fold_or_factors ()), but a fold after them can
 *	 still leave a conjunction: a factor of an ON condition kept whole is parameterized, and the constant
 *	 folding of the XASL preparation drops its false disjuncts and leaves (z.c = ?:1 and nvl (2, -1) = ?:2).
 *	 Each conjunct becomes a term at the conjunction's location.
 */
static PT_NODE *
qo_split_and_terms (PARSER_CONTEXT * parser, PT_NODE * list)
{
  PT_NODE *term, *prev = NULL, *next, *conj, *last, *dnf;
  short location;

  for (term = list; term != NULL; term = next)
    {
      next = term->next;
      if (!PT_IS_EXPR_NODE_WITH_OPERATOR (term, PT_AND) || term->or_next != NULL)
	{
	  prev = term;
	  continue;
	}

      location = term->info.expr.location;
      conj = parser_append_node (term->info.expr.arg2, term->info.expr.arg1);
      term->info.expr.arg1 = term->info.expr.arg2 = NULL;
      term->next = NULL;
      parser_free_node (parser, term);

      /* the conjuncts may be conjunctions themselves */
      conj = qo_split_and_terms (parser, conj);
      for (last = conj;; last = last->next)
	{
	  for (dnf = last; dnf != NULL; dnf = dnf->or_next)
	    {
	      if (dnf->node_type == PT_EXPR)
		{
		  dnf->info.expr.location = location;
		}
	      else if (dnf->node_type == PT_VALUE)
		{
		  dnf->info.value.location = location;
		}
	    }
	  if (last->next == NULL)
	    {
	      break;
	    }
	}

      last->next = next;
      if (prev != NULL)
	{
	  prev->next = conj;
	}
      else
	{
	  list = conj;
	}
      prev = last;
    }

  return list;
}

/*
 * qo_range_join_to_eq () - turn a key range of one '=' on another column back into '='
 *   return: void
 *   parser(in):
 *   list(in/out): a WHERE or an ON condition, as a CNF list
 *
 * Note: the rewrites do not make a RANGE of a lone '=' term (qo_convert_to_range ()), but make one of a disjunct
 *	 of an OR or of an IN list, and more than one step can then leave the join range alone:
 *	 - the constant folding of the XASL preparation drops the false disjuncts before it:
 *	   (3 = 2 or w2.c range (x.c =)) leaves w2.c range (x.c =);
 *	 - qo_apply_range_intersection () drops the constant ranges another term rules out:
 *	   w2.c range (x.c =, 5 =) and w2.c < 3 leaves w2.c range (x.c =).
 *	 The planner takes it for an equi-join term (QO_TERM_EQUAL_OP), while the hash keys of a hash join or of a
 *	 hash list scan are made from the operands of '=' only. It is turned back here, where every such term arrives,
 *	 rather than at each step that may make one. A bound that is a constant is left as it is: a key range on one
 *	 column, not a join term.
 */
static void
qo_range_join_to_eq (PARSER_CONTEXT * parser, PT_NODE * list)
{
  PT_NODE *term, *range;

  for (term = list; term != NULL; term = term->next)
    {
      if (!PT_IS_EXPR_NODE_WITH_OPERATOR (term, PT_RANGE) || term->or_next != NULL)
	{
	  continue;
	}

      range = term->info.expr.arg2;
      if (range == NULL || range->or_next != NULL || !PT_IS_EXPR_NODE_WITH_OPERATOR (range, PT_BETWEEN_EQ_NA)
	  || range->info.expr.arg1 == NULL || PT_IS_CONST (range->info.expr.arg1))
	{
	  continue;
	}

      term->info.expr.op = PT_EQ;
      term->info.expr.arg2 = range->info.expr.arg1;
      range->info.expr.arg1 = NULL;
      parser_free_tree (parser, range);
    }
}

/*
 * qo_optimize_query () - optimize a single select statement, skip nested
 *			  selects since embedded selects are optimized first
 *   return: void
 *   parser(in): parser environment
 *   tree(in): select tree to optimize
 */
QO_PLAN *
qo_optimize_query (PARSER_CONTEXT * parser, PT_NODE * tree)
{
  QO_ENV *env;
  PT_NODE *spec;
  int level;

  /*
   * Give up right away if the optimizer has been turned off in the
   * user's cubrid.conf file or somewhere else.
   */
  qo_get_optimization_param (&level, QO_PARAM_LEVEL);
  if (!OPTIMIZATION_ENABLED (level))
    {
      return NULL;
    }

  /* if its not a select, we're not interested, also if it is merge we give up. */
  if (tree->node_type != PT_SELECT)
    {
      return NULL;
    }

  tree->info.query.q.select.where = qo_split_and_terms (parser, tree->info.query.q.select.where);
  qo_range_join_to_eq (parser, tree->info.query.q.select.where);
  for (spec = tree->info.query.q.select.from; spec != NULL; spec = spec->next)
    {
      if (spec->node_type == PT_SPEC)
	{
	  spec->info.spec.on_cond = qo_split_and_terms (parser, spec->info.spec.on_cond);
	  qo_range_join_to_eq (parser, spec->info.spec.on_cond);
	}
    }

  env = qo_env_init (parser, tree);
  if (env == NULL)
    {
      /* we can't optimize, so bail out */
      return NULL;
    }

  switch (setjmp (env->catch_))
    {
    case 0:
      /*
       * The return here is ok; we'll take care of freeing the env structure later, when qo_plan_discard is called.
       * In fact, if we free it now, the plan pointer we're about to return will be worthless.
       */
      return qo_optimize_helper (env);
    case 1:
      /*
       * Out of memory during optimization.  malloc() has already done an er_set().
       */
      break;
    case 2:
      /*
       * Failed some optimizer assertion.  QO_ABORT() has already done an er_set().
       */
      break;
    default:
      /*
       * No clue.
       */
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_FAILED_ASSERTION, 1, "false");
      break;
    }

  /*
   * If we get here, an error of some sort occurred, and we need to tear down everything and get out.
   */
#if defined(CUBRID_DEBUG)
  fprintf (stderr, "*** optimizer aborting ***\n");
#endif /* CUBRID_DEBUG */
  qo_env_free (env);

  return NULL;
}

/*
 * qo_optimize_helper () -
 *   return:
 *   env(in):
 */
static QO_PLAN *
qo_optimize_helper (QO_ENV * env)
{
  PARSER_CONTEXT *parser;
  PT_NODE *tree;
  PT_NODE *spec, *conj;
  QO_DETACHED_LINK link;
  QO_ENV *local_env;		/* So we can safely take its address */
  QO_PLAN *plan;
  bool can_merge_partitions;
  int level;
  QO_TERM *term;
  QO_NODE *node, *p_node;
  BITSET nodeset;
  int n, k;

  parser = QO_ENV_PARSER (env);
  tree = QO_ENV_PT_TREE (env);
  local_env = env;

  (void) parser_walk_tree (parser, tree, build_query_graph, &local_env, build_query_graph_post, &local_env);
  (void) parser_walk_tree (parser, tree, build_query_graph_function_index, &local_env, NULL, NULL);
  (void) add_hint (env, tree);
  add_using_index (env, tree->info.query.q.select.using_index);

  /* adjust correlation level before analyzing term. TO_DO: add routines to adjust in mq_translate() */
  parser_walk_leaves (parser, tree, get_local_subqueries_pre, env, NULL, NULL);

  /* add dep term */
  {
    BITSET dependencies;
    BITSET antecedents;

    bitset_init (&dependencies, env);
    bitset_init (&antecedents, env);

    for (n = 0; n < env->nnodes; n++)
      {
	node = QO_ENV_NODE (env, n);
	spec = QO_NODE_ENTITY_SPEC (node);

	/*
	 * Set up the dependencies; it's simplest just to assume that a
	 * dependent table depends on everything that precedes it.
	 */
	if (is_dependent_table (spec))
	  {
	    /*
	     * Find all of the segments (i.e., attributes) referenced in
	     * the derived table expression, and then find the set of
	     * nodes that underly those segments.  This node can't be
	     * added to a join plan before all of those nodes have, so we
	     * establish some artificial dependency links that force the
	     * planner to maintain that constraint.
	     */

	    BITSET_CLEAR (dependencies);
	    BITSET_CLEAR (antecedents);

	    qo_expr_segs (env, spec->info.spec.derived_table, &dependencies);

	    if (!bitset_is_empty (&dependencies))
	      {
		qo_seg_nodes (env, &dependencies, &antecedents);
		qo_add_dep_term (node, &antecedents, &dependencies, env);
	      }
	  }
      }				/* for (n = 0 ...) */

    bitset_delset (&dependencies);
    bitset_delset (&antecedents);
  }

  bitset_init (&nodeset, env);

  /* add term in the ON clause */
  for (spec = tree->info.query.q.select.from; spec; spec = spec->next)
    {
      if (spec->node_type == PT_SPEC && spec->info.spec.on_cond)
	{
	  for (conj = spec->info.spec.on_cond; conj; conj = conj->next)
	    {
	      qo_detach_link (env, &link, &conj->next);

	      /* The conjuct could be PT_VALUE(0) if an explicit join condition was derived/transformed to the
	       * always-false search condition when type checking, expression evaluation or query rewrite
	       * transformation. We should sustained it for correct join plan. It's different from ordinary WHERE
	       * search condition. If an always-false search condition was found in WHERE clause, they did not call
	       * query optimization and return no result to the user unless the query doesn't have aggregation.
	       */

	      term = qo_add_term (conj, PREDICATE_TERM, env);

	      if (QO_TERM_CLASS (term) == QO_TC_JOIN)
		{
		  QO_ASSERT (env, QO_ON_COND_TERM (term));
		  bitset_add (&nodeset, QO_NODE_IDX (QO_TERM_TAIL (term)));
		}

	      qo_reattach_link (env, &link);
	    }
	}
    }

  /* add term in the WHERE clause */
  for (conj = tree->info.query.q.select.where; conj; conj = conj->next)
    {
      qo_detach_link (env, &link, &conj->next);

      term = qo_add_term (conj, PREDICATE_TERM, env);
      qo_reattach_link (env, &link);
    }

  /* check join-edge for ansi(explicit) join */
  for (n = 1; n < env->nnodes; n++)
    {
      node = QO_ENV_NODE (env, n);
      /* In case of ansi join without join-edge, a dummy join term is added to maintain the outer join. */
      if (QO_NODE_IS_ANSI_JOIN (node) && !BITSET_MEMBER (nodeset, n))
	{
	  p_node = QO_ENV_NODE (env, n - 1);
	  (void) qo_add_dummy_join_term (env, p_node, node);
	}

      /* set dep set for right outer join */
      if (QO_NODE_PT_JOIN_TYPE (node) == PT_JOIN_RIGHT_OUTER)
	{
	  /* In the case of right outer join, dependency is set on the entire preceding table connected by ANSI join. */
	  k = n - 1;
	  p_node = QO_ENV_NODE (env, k);
	  QO_ADD_OUTER_DEP_SET (node, p_node);

	  /* a cross join keeps the join expression; only a comma closes it */
	  while (k > 0 && (QO_NODE_IS_ANSI_JOIN (p_node) || QO_NODE_PT_JOIN_TYPE (p_node) == PT_JOIN_CROSS))
	    {
	      p_node = QO_ENV_NODE (env, --k);
	      QO_ADD_OUTER_DEP_SET (node, p_node);
	    }
	}
    }

  /* order each on_node after the outer joins that null-supply what its ON clause reads */
  qo_add_null_supplier_dep_set (env);

  /* classify terms for outer join */
  qo_classify_outerjoin_terms (env);

  /* classify ON-clause terms for anti join */
  qo_classify_antijoin_terms (env);

  /* every WHERE term now has its selectivity and its class: reconcile each derived duplicate with
   * the predicate that implies it */
  qo_derived_term_compensate (env);

  bitset_delset (&nodeset);

  (void) parser_walk_tree (parser, tree->info.query.q.select.list, qo_add_output_segment, &local_env, pt_continue_walk,
			   NULL);
  (void) parser_walk_tree (parser, tree->info.query.q.select.group_by, qo_add_final_segment, &local_env,
			   pt_continue_walk, NULL);
  (void) parser_walk_tree (parser, tree->info.query.q.select.having, qo_add_final_segment, &local_env, pt_continue_walk,
			   NULL);

  /* it's necessary to find segments for nodes in predicates that are evaluated after joins, in order to be available
   * in intermediary output lists
   */
  if (tree->info.query.q.select.connect_by && !tree->info.query.q.select.single_table_opt)
    {
      (void) parser_walk_tree (parser, tree->info.query.q.select.start_with, qo_add_final_segment, &local_env,
			       pt_continue_walk, NULL);
      (void) parser_walk_tree (parser, tree->info.query.q.select.connect_by, qo_add_final_segment, &local_env,
			       pt_continue_walk, NULL);
      (void) parser_walk_tree (parser, tree->info.query.q.select.after_cb_filter, qo_add_final_segment, &local_env,
			       pt_continue_walk, NULL);
    }

  /* Add the dummy join terms after qo_classify_outerjoin_terms (), which demotes a QO_TC_JOIN term whose node
   * an outer join null-pads to QO_TC_AFTER_JOIN. QO_TC_AFTER_JOIN is no join edge,
   * so an earlier run would count the term as one and leave out a dummy join term the graph needs.
   *
   * Add them before qo_generate_implied_join_terms (), which stops when env->Nterms runs out.
   * A dummy join term that finds no room goes through qo_abort ().
   *
   * Run qo_add_cross_dummy_join_terms () last, as it checks which nodes share a partition. */
  qo_add_connected_dummy_join_terms (env);
  qo_add_cross_dummy_join_terms (env);

  /* Generate implied join terms from the union-find segment groups before
   * qo_discover_edges() rearranges the term array.  New terms are appended at
   * the end; qo_discover_edges() will fold them into the edge zone and sort.
   */
  qo_generate_implied_join_terms (env);

  /* finish the rest of the opt structures */
  qo_discover_edges (env);

  /* Small-table row snapshot (CBRD-27478). It runs after qo_discover_edges (): the node sargs it
   * evaluates are attached there (qo_node_add_sarg ()) and the term array is final after that call.
   * qo_discover_edges () sorted the join terms by the selectivities from before it, and the planner
   * keeps the first of the terms one eqclass joins on: sort them again by the ones it rewrote, before
   * qo_assign_eq_classes () points eqclasses at terms. A read that lost the transaction or the server,
   * or was cancelled, fails the statement. */
  {
    bool repriced = false;

    if (qo_row_snapshot_apply (env, &repriced) != NO_ERROR)
      {
	qo_env_free (env);
	return NULL;
      }
    if (repriced)
      {
	qo_sort_edges_by_selectivity (env);
      }
  }

  /* Don't do these things until *after* qo_discover_edges(); that function may rearrange the QO_TERM structures that
   * were discovered during the earlier phases, and anyone who grabs the idx of one of the terms (or even a pointer to
   * one) will be pointing to the wrong term after they're rearranged.
   */
  qo_assign_eq_classes (env);

  /* All terms must exist and their QO_TERM_MERGEABLE_EDGE flags be final: qo_generate_implied_join_terms () adds
   * the last terms, and qo_discover_edges () is the last to clear the flag. */
  qo_classify_hashable_terms (env);

  get_local_subqueries (env, tree);
  get_rank (env);
  qo_discover_indexes (env);
  can_merge_partitions = qo_discover_partitions (env, false);
  qo_discover_sort_limit_nodes (env);
  qo_mark_fk_join_selectivity_floor (env);
  /* now optimize */

  plan = qo_planner_search (env, can_merge_partitions);

  /* need to set est_card for the select in case it is a subquery */

  /*
   * Print out any needed post-optimization info.  Leave a way to find
   * out about environment info if we aren't able to produce a plan.
   * If this happens in the field at least we'll be able to glean some info.
   */
  qo_get_optimization_param (&level, QO_PARAM_LEVEL);
  if (plan && PLAN_DUMP_ENABLED (level) && DETAILED_DUMP (level) && env->plan_dump_enabled)
    {
      PARSER_CONTEXT *parser = QO_ENV_PARSER (env);
      const unsigned save_source = parser->flag.print_host_var_source;
      parser->flag.print_host_var_source = 1;
      qo_env_dump (env, db_query_get_plan_dump_fp ());
      parser->flag.print_host_var_source = save_source;
    }
  if (plan == NULL)
    {
      qo_env_free (env);
    }

  return plan;
}

/*
 * qo_env_init () - initialize an optimizer environment
 *   return: QO_ENV *
 *   parser(in): parser environment
 *   query(in): A pointer to a PT_NODE structure that describes the query to be optimized
 */
static QO_ENV *
qo_env_init (PARSER_CONTEXT * parser, PT_NODE * query)
{
  QO_ENV *env;
  int i;
  int extra_term_cap;
  size_t size;

  if (query == NULL)
    {
      return NULL;
    }

  env = qo_env_new (parser, query);
  if (env == NULL)
    {
      return NULL;
    }

  if (qo_validate (env))
    {
      goto error;
    }

  env->segs = NULL;
  if (env->nsegs > 0)
    {
      size = sizeof (QO_SEGMENT) * env->nsegs;
      env->segs = (QO_SEGMENT *) malloc (size);
      if (env->segs == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, size);
	  goto error;
	}
    }

  env->nodes = NULL;
  if (env->nnodes > 0)
    {
      size = sizeof (QO_NODE) * env->nnodes;
      env->nodes = (QO_NODE *) malloc (size);
      if (env->nodes == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, size);
	  goto error;
	}
    }

  /* Pre-allocate room for implied join terms (at most C(nnodes,2) extras per eqclass in
   * practice).  Sufficient for typical queries; generation stops gracefully if exceeded.
   * This avoids realloc after setup, which would require rebinding inline bitset pointers. */
  extra_term_cap = env->nnodes * (env->nnodes - 1) / 2;

  /* Plus room for the dummy join terms.
   * Each term of qo_add_connected_dummy_join_terms () joins two nodes that the terms it added before do not connect,
   * so it adds nnodes - 1 terms at most.
   * qo_add_cross_dummy_join_terms () adds one term at most per node after the first. */
  extra_term_cap += 2 * MAX (env->nnodes - 1, 0);

  env->terms = NULL;
  if (env->nterms + extra_term_cap > 0)
    {
      size = sizeof (QO_TERM) * (env->nterms + extra_term_cap);
      env->terms = (QO_TERM *) malloc (size);
      if (env->terms == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, size);
	  goto error;
	}
    }

  env->eqclasses = NULL;
  size = sizeof (QO_EQCLASS) * (MAX (env->nnodes, env->nterms) + env->nsegs);
  if (size > 0)
    {
      env->eqclasses = (QO_EQCLASS *) malloc (size);
      if (env->eqclasses == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, size);
	  goto error;
	}
    }

  env->partitions = NULL;
  if (env->nnodes > 0)
    {
      size = sizeof (QO_PARTITION) * env->nnodes;
      env->partitions = (QO_PARTITION *) malloc (size);
      if (env->partitions == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, size);
	  goto error;
	}
    }

  for (i = 0; i < env->nsegs; ++i)
    {
      qo_seg_clear (env, i);
    }

  for (i = 0; i < env->nnodes; ++i)
    {
      qo_node_clear (env, i);
    }

  for (i = 0; i < env->nterms + extra_term_cap; ++i)
    {
      qo_term_clear (env, i);
    }

  env->Nnodes = env->nnodes;
  env->Nsegs = env->nsegs;
  env->Nterms = env->nterms + extra_term_cap;
  env->Neqclasses = MAX (env->nnodes, env->nterms) + env->nsegs;

  env->nnodes = 0;
  env->nsegs = 0;
  env->nterms = 0;
  env->neqclasses = 0;

  QO_INFINITY = UTIL_infinity ();

  return env;

error:
  qo_env_free (env);
  return NULL;
}

/*
 * qo_validate () -
 *   return: true iff we reject the query, false otherwise
 *   env(in): A pointer to the environment we are working on
 *
 * Note: Determine whether this is a problem that we're willing to
 *	work on.  Right now, this means enforcing the constraints
 *	about maximum set sizes.  We're not very happy with
 *	set-valued attributes, class attributes, or shared attributes
 *      either, but these are temporary problems and are detected
 *      elsewhere.
 */
static bool
qo_validate (QO_ENV * env)
{
#define OPTIMIZATION_LIMIT      64
  PT_NODE *tree, *spec, *conj;

  tree = QO_ENV_PT_TREE (env);

  /* find out how many nodes and segments will be required for the query graph. */
  (void) parser_walk_tree (env->parser, tree, graph_size_select, &env, pt_continue_walk, NULL);

  /* count the number of conjuncts in the ON clause */
  for (spec = tree->info.query.q.select.from; spec; spec = spec->next)
    {
      if (spec->node_type == PT_SPEC && spec->info.spec.on_cond)
	{
	  for (conj = spec->info.spec.on_cond; conj; conj = conj->next)
	    {
	      if (conj->node_type != PT_EXPR && conj->node_type != PT_VALUE)
		{		/* for outer join */
		  env->bail_out = 1;
		  return true;
		}
	      env->nterms++;
	    }
	}
    }

  /* count the number of conjuncts in the WHERE clause */
  for (conj = tree->info.query.q.select.where; conj; conj = conj->next)
    {
      if (conj->node_type != PT_EXPR && conj->node_type != PT_VALUE /* is a false conjunct */ )
	{
	  env->bail_out = 1;
	  return true;
	}
      env->nterms++;
    }

  if (env->nnodes > OPTIMIZATION_LIMIT)
    {
      return true;
    }

  return false;

}

/*
 * graph_size_select () - This pre walk function will examine the current
 *			  select and determine the graph size needed for it
 *   return: PT_NODE *
 *   parser(in): parser environment
 *   tree(in): tree to walk
 *   arg(in):
 *   continue_walk(in):
 */
static PT_NODE *
graph_size_select (PARSER_CONTEXT * parser, PT_NODE * tree, void *arg, int *continue_walk)
{
  QO_ENV *env = *(QO_ENV **) arg;

  *continue_walk = PT_CONTINUE_WALK;

  /*
   * skip nested selects, they've already been counted
   */
  if ((tree->node_type == PT_SELECT) && (tree != env->pt_tree))
    {
      *continue_walk = PT_LIST_WALK;
      return tree;
    }

  /* if its not an entity_spec, we're not interested */
  if (tree->node_type != PT_SPEC)
    {
      return tree;
    }

  (void) graph_size_for_entity (env, tree);

  /* don't visit leaves of the entity, graph_size_for_entity already did */
  *continue_walk = PT_LIST_WALK;

  return tree;

}

/*
 * graph_size_for_entity () - This routine will size the graph for the entity
 *   return: nothing
 *   env(in): optimizer environment
 *   entity(in): entity to build the graph for
 *
 * Note: This routine mimics build_graph_for_entity.  It is IMPORTANT that
 *      they remain in sync or else we might not allocate enough space for
 *      the graph arrays resulting in memory corruption.
 */
static void
graph_size_for_entity (QO_ENV * env, PT_NODE * entity)
{
  PT_NODE *name, *conj, *next_entity;
  MOP cls;
  SM_CLASS_CONSTRAINT *constraints;

  env->nnodes++;

  /* create oid segment for the entity */
  env->nsegs++;

  for (name = get_referenced_attrs (entity); name != NULL; name = name->next)
    {
      env->nsegs++;
    }

  /* check if the constraint is a function index info and add a segment for each function index expression */
  if (entity->info.spec.flat_entity_list)
    {
      cls = sm_find_class (entity->info.spec.flat_entity_list->info.name.original);
      if (cls)
	{
	  constraints = sm_class_constraints (cls);
	  while (constraints != NULL)
	    {
	      if (constraints->func_index_info)
		{
		  env->nsegs++;
		}
	      constraints = constraints->next;
	    }
	}
    }

  if (is_dependent_table (entity))
    {
      env->nterms += env->nnodes;
    }

  /* recurse and size the graph for path entities */
  for (next_entity = entity->info.spec.path_entities; next_entity != NULL; next_entity = next_entity->next)
    {
      (void) graph_size_for_entity (env, next_entity);
    }

  /* create a term for each conjunct in the entity's path_conjuncts */
  for (conj = entity->info.spec.path_conjuncts; conj != NULL; conj = conj->next)
    {
      env->nterms++;
    }

  /* reserve space for explicit join dummy term */
  switch (entity->info.spec.join_type)
    {
    case PT_JOIN_INNER:
    case PT_JOIN_SEMI:		/* semi/anti are structurally inner joins (frozen NL inner) */
    case PT_JOIN_ANTI:
      /* reserve dummy inner join term */
      env->nterms++;
      /* reserve additional always-false sarg */
      env->nterms++;
      break;
    case PT_JOIN_LEFT_OUTER:
    case PT_JOIN_RIGHT_OUTER:
    case PT_JOIN_FULL_OUTER:
      /* reserve dummy outer join term */
      env->nterms++;
      break;
    default:
      break;
    }

}

/*
 * build_query_graph () - This pre walk function will build the portion of the
 *			  query graph for each entity in the entity_list (from list)
 *   return: PT_NODE *
 *   parser(in): parser environment
 *   tree(in): tree to walk
 *   arg(in):
 *   continue_walk(in):
 */
static PT_NODE *
build_query_graph (PARSER_CONTEXT * parser, PT_NODE * tree, void *arg, int *continue_walk)
{
  QO_ENV *env = *(QO_ENV **) arg;

  *continue_walk = PT_CONTINUE_WALK;

  /*
   * skip nested selects, they've already been done and are
   * constant with respect to the current select statement
   */
  if ((tree->node_type == PT_SELECT) && (tree != env->pt_tree))
    {
      *continue_walk = PT_LIST_WALK;
      return tree;
    }

  /* if its not an entity_spec, we're not interested */
  if (tree->node_type != PT_SPEC)
    {
      return tree;
    }

  (void) build_graph_for_entity (env, tree, QO_BUILD_ENTITY);

  /* don't visit leaves of the entity, build_graph_for_entity already did */
  *continue_walk = PT_LIST_WALK;

  return tree;
}

/*
 * build_query_graph_post () - This post walk function will build the portion
 *			       of the query graph for each path-entity in the entity_list (from list)
 *   return:
 *   parser(in): parser environment
 *   tree(in): tree to walk
 *   arg(in):
 *   continue_walk(in):
 */
static PT_NODE *
build_query_graph_post (PARSER_CONTEXT * parser, PT_NODE * tree, void *arg, int *continue_walk)
{
  QO_ENV *env = *(QO_ENV **) arg;

  *continue_walk = PT_CONTINUE_WALK;

  /* if its not an entity_spec, we're not interested */
  if (tree->node_type != PT_SPEC)
    {
      return tree;
    }

  (void) build_graph_for_entity (env, tree, QO_BUILD_PATH);

  return tree;
}

/*
 * build_query_graph_function_index () - This pre walk function will search the tree for expressions that match
 *					 expressions used in function indexes.
 *					 For such matched expressions, a corresponding segment is added to the query graph.
 *   return: PT_NODE *
 *   parser(in): parser environment
 *   tree(in): tree to walk
 *   arg(in):
 *   continue_walk(in):
 */
static PT_NODE *
build_query_graph_function_index (PARSER_CONTEXT * parser, PT_NODE * tree, void *arg, int *continue_walk)
{
  PT_NODE *entity = NULL;
  UINTPTR spec_id = 0;
  int i, k;
  MOP cls;
  SM_CLASS_CONSTRAINT *constraints;
  QO_SEGMENT *seg;
  QO_NODE *node = NULL;
  QO_SEGMENT *seg_fi;
  const char *seg_name;
  QO_ENV *env = *(QO_ENV **) arg;

  *continue_walk = PT_CONTINUE_WALK;

  if (pt_is_function_index_expr (parser, tree, false))
    {
      if (!pt_is_join_expr (tree, &spec_id))
	{
	  for (i = 0; i < env->nnodes; i++)
	    {
	      node = QO_ENV_NODE (env, i);
	      entity = QO_NODE_ENTITY_SPEC (node);
	      if (entity->info.spec.id == spec_id)
		{
		  break;	/* found the node */
		}
	    }

	  if (entity != NULL && entity->info.spec.entity_name
	      && entity->info.spec.entity_name->node_type == PT_NAME
	      && ((cls = sm_find_class (entity->info.spec.entity_name->info.name.original)) != NULL))
	    {
	      constraints = sm_class_constraints (cls);
	      k = 0;
	      while (constraints != NULL)
		{
		  if (constraints->func_index_info)
		    {
		      char *expr_str = parser_print_function_index_expr (env->parser, tree);

		      if (expr_str != NULL
			  && pt_str_compare_print (expr_str, constraints->func_index_info->expr_str) == 0)
			{
			  /* name resolution marks the expression only over the class itself; one over a view
			   * reaches here unmarked, and the hash join, which finds the column a segment is fetched
			   * into by the mark (pt_find_attribute_with_func_index_expr ()), would not find it */
			  PT_EXPR_INFO_SET_FLAG (tree, PT_EXPR_INFO_FUNCTION_INDEX);
			  for (i = 0; i < env->nsegs; i++)
			    {
			      seg_fi = QO_ENV_SEG (env, i);
			      seg_name = QO_SEG_NAME (seg_fi);
			      if ((QO_SEG_FUNC_INDEX (seg_fi) == true)
				  && pt_str_compare_print (seg_name, constraints->func_index_info->expr_str) == 0)
				{
				  /* Also need to check whether the class alias names are matched. */
				  if (!intl_identifier_casecmp (node->class_name, QO_SEG_HEAD (seg_fi)->class_name))
				    {
				      /* segment already exists */
				      break;
				    }
				}
			    }
			  if (i == env->nsegs)
			    {
			      seg = qo_insert_segment (node, NULL, tree, env, expr_str);
			      QO_SEG_FUNC_INDEX (seg) = true;
			      QO_SEG_NAME (seg) = strdup (constraints->func_index_info->expr_str);
			      if (QO_SEG_NAME (seg) == NULL)
				{
				  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
					  (size_t) (strlen (constraints->func_index_info->expr_str) + 1));
				  *continue_walk = PT_STOP_WALK;
				  return tree;
				}
			    }
			}
		    }
		  constraints = constraints->next;
		  k++;
		}
	    }
	}
    }
  return tree;
}

/*
 * build_graph_for_entity () - This routine will create nodes and segments
 *			       based on the parse tree entity
 *   return: QO_NODE *
 *   env(in): optimizer environment
 *   entity(in): entity to build the graph for
 *   status(in):
 *
 * Note: Any changes made to this routine should be reflected in
 *   graph_size_for_entity.  They must remain in sync or else we might not
 *   allocate enough space for the graph arrays resulting in memory
 *   corruption.
 */
static QO_NODE *
build_graph_for_entity (QO_ENV * env, PT_NODE * entity, QO_BUILD_STATUS status)
{
  PARSER_CONTEXT *parser;
  QO_NODE *node = NULL, *next_node;
  PT_NODE *name, *next_entity, *attr, *attr_list;
  QO_SEGMENT *seg;
  parser = QO_ENV_PARSER (env);

  if (!(status & QO_BUILD_ENTITY))
    {
      int i;
      for (i = 0; i < env->nnodes; i++)
	{
	  node = QO_ENV_NODE (env, i);
	  if (QO_NODE_ENTITY_SPEC (node) == entity)
	    {
	      break;		/* found the node */
	    }
	}

      goto build_path;
    }

  node = qo_add_node (entity, env);

  attr_list = get_referenced_attrs (entity);

  /*
   * Find the PT_NAME corresponding to this entity spec (i.e., the
   * PT_NODE that we want backing the oid segment we're about to
   * create), if such exists.
   */

  for (attr = attr_list; attr && !PT_IS_OID_NAME (attr); attr = attr->next)
    {
      ;
    }

  /*
   * 'attr' will be non-null iff the oid "attribute" of the class
   * is explicitly used in some way, e.g., in a comparison or a projection.
   * If it is non-null, it will be created with the rest of the symbols.
   *
   * If it is null, we'll make one unless we're dealing with a derived
   * table.
   */
  if (attr == NULL && entity->info.spec.derived_table == NULL && entity->info.spec.entity_name)
    {
      attr = parser_new_node (parser, PT_NAME);
      if (attr == NULL)
	{
	  PT_INTERNAL_ERROR (parser, "allocate new node");
	  return NULL;
	}

      attr->info.name.resolved = entity->info.spec.flat_entity_list->info.name.original;
      attr->info.name.original = "";
      attr->info.name.spec_id = entity->info.spec.id;
      attr->info.name.meta_class = PT_OID_ATTR;

      /* create oid segment for the entity */
      seg = qo_insert_segment (node, NULL, attr, env, NULL);
      /* CBRD-27976: no tree holds the name; it would stay in the parser after every planning */
      QO_SEG_OWN_PT_NODE (seg) = true;
      QO_SEG_SET_VALUED (seg) = false;	/* oid segments aren't set valued */
      QO_SEG_CLASS_ATTR (seg) = false;	/* oid segments aren't class attrs */
      QO_SEG_SHARED_ATTR (seg) = false;	/* oid segments aren't shared attrs */
    }

  /*
   * Create a segment for each symbol in the entities symbol table.
   */
  for (name = attr_list; name != NULL; name = name->next)
    {
      seg = qo_insert_segment (node, NULL, name, env, NULL);

      if ((name->type_enum == PT_TYPE_SET) || (name->type_enum == PT_TYPE_MULTISET)
	  || (name->type_enum == PT_TYPE_SEQUENCE))
	{
	  QO_SEG_SET_VALUED (seg) = true;
	}
      else
	{
	  QO_SEG_SET_VALUED (seg) = false;
	}

      if (name->info.name.meta_class == PT_META_ATTR)
	{
	  QO_SEG_CLASS_ATTR (seg) = true;
	}
      else
	{
	  QO_SEG_CLASS_ATTR (seg) = false;
	}

      /* this needs to check a flag Bill is going to add--CHECK!!!!! */
      QO_SEG_SHARED_ATTR (seg) = false;
    }

build_path:

  if (!(status & QO_BUILD_PATH))
    {
      return node;
    }

  /* recurse and build the graph for path entities */
  for (next_entity = entity->info.spec.path_entities; next_entity != NULL; next_entity = next_entity->next)
    {
      next_node = build_graph_for_entity (env, next_entity, (QO_BUILD_STATUS) (QO_BUILD_ENTITY | QO_BUILD_PATH));

      /* for each path entity, fix the join segment */
      QO_ASSERT (env, next_node != NULL);

      /* make sure path entity contains the one and only path conjunct */
      QO_ASSERT (env, next_entity->info.spec.path_conjuncts != NULL);
      QO_ASSERT (env, next_entity->info.spec.path_conjuncts->next == NULL);

      (void) qo_join_segment (node, next_node, next_entity->info.spec.path_conjuncts->info.expr.arg1, env);
    }

  /* create a term for the entity's path_conjunct if one exists */
  if (entity->info.spec.path_conjuncts != NULL)
    {
      (void) qo_add_term (entity->info.spec.path_conjuncts, entity->info.spec.meta_class, env);
    }

  return node;
}

/*
 * qo_add_node () - This routine adds a node to the optimizer environment
 *		 for the entity
 *   return: QO_NODE *
 *   entity(in): entity to add node for
 *   env(in): optimizer environment
 */
static QO_NODE *
qo_add_node (PT_NODE * entity, QO_ENV * env)
{
  QO_NODE *node = NULL;
  QO_CLASS_INFO *info;
  int i, n;
  CLASS_STATS *stats;

  QO_ASSERT (env, env->nnodes < env->Nnodes);
  QO_ASSERT (env, entity != NULL);
  QO_ASSERT (env, entity->node_type == PT_SPEC);

  node = QO_ENV_NODE (env, env->nnodes);

  /* fill in node */
  QO_NODE_ENV (node) = env;
  QO_NODE_ENTITY_SPEC (node) = entity;
  QO_NODE_NAME (node) = entity->info.spec.range_var->info.name.original;
  QO_NODE_IDX (node) = env->nnodes;
  QO_NODE_SORT_LIMIT_CANDIDATE (node) = false;
  QO_NODE_ORDERED_LIST (node) = false;
  QO_NODE_SNAPSHOT_CARD (node) = -1;

  env->nnodes++;

  /*
   * If derived table there will be no info.  Also if derived table
   * that is correlated to the current scope level, establish
   * dependency links to all nodes that precede it in the scope.  This
   * is overkill, but it's easier than figuring out the exact
   * information, and it's usually the same anyway.
   */
  if (!PT_SPEC_IS_DERIVED (entity) && !PT_SPEC_IS_CTE (entity) && (info = qo_get_class_info (env, node)) != NULL)
    {
      QO_NODE_INFO (node) = info;
      for (i = 0, n = info->n; i < n; i++)
	{
	  stats = QO_GET_CLASS_STATS (&info->info[i]);
	  QO_ASSERT (env, stats != NULL);
	  if (entity->info.spec.meta_class == PT_META_CLASS)
	    {
	      /* is class OID reference spec for example: 'class x' SELECT class_meth(class x, x.i) FROM x, class x */
	      QO_NODE_NCARD (node) += 1;
	      QO_NODE_TCARD (node) += 1;
	    }
	  else
	    {
	      QO_NODE_NCARD (node) += stats->heap_num_objects;
	      QO_NODE_TCARD (node) += stats->heap_num_pages;
	    }
	}			/* for (i = ... ) */
    }
  else
    {
      PT_NODE *query = NULL, *cte;

      QO_NODE_NCARD (node) = 5;	/* just guess */
      QO_NODE_TCARD (node) = 1;	/* just guess */

      if (PT_SPEC_IS_DERIVED (entity))
	{
	  query = entity->info.spec.derived_table;
	}
      else if (PT_SPEC_IS_CTE (entity))
	{
	  /* a CTE that has a recursive part keeps the guess */
	  cte = entity->info.spec.cte_pointer->info.pointer.node;
	  if (cte->info.cte.recursive_part == NULL)
	    {
	      query = cte->info.cte.non_recursive_part;
	    }
	}

      /* recalculate derived table or CTE size */
      if (query != NULL)
	{
	  XASL_NODE *xasl;
	  DB_BIGINT limit_val = 0;

	  switch (query->node_type)
	    {
	    case PT_SELECT:
	    case PT_UNION:
	    case PT_DIFFERENCE:
	    case PT_INTERSECTION:
	      xasl = (XASL_NODE *) query->info.query.xasl;
	      if (xasl)
		{
		  QO_NODE_NCARD (node) = (unsigned long) xasl->cardinality;

		  /* check limit value */
		  limit_val = pt_get_query_limit_from_query (env->parser, query);
		  if (limit_val > 0 && (unsigned long) limit_val < QO_NODE_NCARD (node))
		    {
		      QO_NODE_NCARD (node) = (unsigned long) limit_val;
		    }

		  QO_NODE_TCARD (node) =
		    (unsigned long) ((QO_NODE_NCARD (node) * (double) xasl->projected_size) / (double) IO_PAGESIZE);
		  if (QO_NODE_TCARD (node) == 0)
		    {
		      QO_NODE_TCARD (node) = 1;
		    }

		  QO_NODE_ORDERED_LIST (node) = scan_is_ordered_list_source (xasl);
		}
	      break;
	    case PT_DBLINK_TABLE:
	      QO_NODE_NCARD (node) = 1000;	/* just guess for dblink */
	      QO_NODE_TCARD (node) = 100;	/* just guess for dblink */

	    default:
	      break;
	    }
	}
    }

  n = QO_NODE_IDX (node);
  QO_NODE_SARGABLE (node) = true;

  switch (QO_NODE_PT_JOIN_TYPE (node))
    {
    case PT_JOIN_LEFT_OUTER:
      QO_NODE_SARGABLE (QO_ENV_NODE (env, n - 1)) = false;
      break;

    case PT_JOIN_RIGHT_OUTER:
      QO_NODE_SARGABLE (node) = false;
      break;

/* currently, not used */
/*    case PT_JOIN_FULL_OUTER:
        QO_NODE_SARGABLE(QO_ENV_NODE(env, n - 1)) = false;
        QO_NODE_SARGABLE(node) = false;
        break;
 */
    default:
      break;
    }

  return node;
}

/*
 * lookup_node () - looks up node in the node array, returns NULL if not found
 *   return: Ptr to node in node table. If node is found, entity will be set
 *	     to point to the corresponding entity spec in the parse tree.
 *   attr(in): class to look up
 *   env(in): optimizer environment
 *   entity(in): entity spec for the node
 */
QO_NODE *
lookup_node (PT_NODE * attr, QO_ENV * env, PT_NODE ** entity)
{
  int i;
  bool found = false;
  PT_NODE *aux = attr;

  if (pt_is_function_index_expr (env->parser, attr, false))
    {
      /*
       * The node should be the same for each argument of expression =>
       * once found should be returned
       */
      QO_NODE *node = NULL;
      if (attr->info.expr.op == PT_FUNCTION_HOLDER)
	{
	  PT_NODE *func = attr->info.expr.arg1;
	  for (aux = func->info.function.arg_list; aux != NULL; aux = aux->next)
	    {
	      PT_NODE *save_aux = aux;
	      aux = pt_function_index_skip_expr (aux);
	      if (aux->node_type == PT_NAME)
		{
		  node = lookup_node (aux, env, entity);
		  if (node == NULL)
		    {
		      return NULL;
		    }
		  else
		    {
		      return node;
		    }
		}
	      aux = save_aux;
	    }
	}
      else
	{
	  aux = pt_function_index_skip_expr (attr->info.expr.arg1);
	  if (aux)
	    {
	      if (aux->node_type == PT_NAME)
		{
		  node = lookup_node (aux, env, entity);
		  if (node == NULL)
		    {
		      return NULL;
		    }
		  else
		    {
		      return node;
		    }
		}
	    }
	  aux = pt_function_index_skip_expr (attr->info.expr.arg2);
	  if (aux)
	    {
	      if (aux->node_type == PT_NAME)
		{
		  node = lookup_node (aux, env, entity);
		  if (node == NULL)
		    {
		      return NULL;
		    }
		  else
		    {
		      return node;
		    }
		}
	    }
	  aux = pt_function_index_skip_expr (attr->info.expr.arg3);
	  if (aux)
	    {
	      if (aux->node_type == PT_NAME)
		{
		  node = lookup_node (aux, env, entity);
		  if (node == NULL)
		    {
		      return NULL;
		    }
		  else
		    {
		      return node;
		    }
		}
	    }
	}
      /* node is null at this point */
      return node;
    }

  QO_ASSERT (env, aux->node_type == PT_NAME);

  for (i = 0; (!found) && (i < env->nnodes); /* no increment step */ )
    {
      *entity = QO_NODE_ENTITY_SPEC (QO_ENV_NODE (env, i));
      if ((*entity)->info.spec.id == aux->info.name.spec_id)
	{
	  found = true;
	}
      else
	{
	  i++;
	}
    }

  return ((found) ? QO_ENV_NODE (env, i) : NULL);
}

/*
 * qo_insert_segment () - inserts a segment into the optimizer environment
 *   return: QO_SEGMENT *
 *   head(in): head of the segment
 *   tail(in): tail of the segment
 *   node(in): pt_node that gave rise to this segment
 *   env(in): optimizer environment
 *   expr_str(in): function index expression (if needed - NULL for a normal or
 *		      filter index
 */
static QO_SEGMENT *
qo_insert_segment (QO_NODE * head, QO_NODE * tail, PT_NODE * node, QO_ENV * env, const char *expr_str)
{
  QO_SEGMENT *seg = NULL;
  PT_NODE *entity;
  MOP cls;
  SM_CLASS_CONSTRAINT *constraints;
  SM_ATTRIBUTE *attrp;

  QO_ASSERT (env, head != NULL);
  QO_ASSERT (env, env->nsegs < env->Nsegs);

  seg = QO_ENV_SEG (env, env->nsegs);

  /* fill in seg */
  QO_SEG_PT_NODE (seg) = node;
  QO_SEG_HEAD (seg) = head;
  QO_SEG_TAIL (seg) = tail;
  QO_SEG_IDX (seg) = env->nsegs;
  if (node)
    {
      /* If it is not PT_NAME, an empty string is used for name. */
      QO_SEG_NAME (seg) =
	(node->node_type == PT_NAME && node->info.name.original) ?
	node->info.name.original : pt_append_string (QO_ENV_PARSER (env), NULL, "");
      if (PT_IS_OID_NAME (node))
	{
	  /* this is an oid segment */
	  QO_NODE_OID_SEG (head) = seg;
	  QO_SEG_INFO (seg) = NULL;
	}
      else if (!PT_IS_CLASSOID_NAME (node) && node->info.name.meta_class != PT_META_CLASS)
	{
	  /* Ignore CLASSOIDs.  They are generated by updates on the server and can be treated as any other projected
	   * column.  We don't need to know anything else about this attr since it can not be used as an index or in
	   * any other interesting way.
	   */
	  if (node->node_type == PT_NAME)
	    {
	      QO_SEG_INFO (seg) = qo_get_attr_info (env, seg);
	    }
	  else
	    {
	      QO_SEG_INFO (seg) = qo_get_attr_info_func_index (env, seg, expr_str);
	    }
	}
    }

  bitset_add (&(QO_NODE_SEGS (head)), QO_SEG_IDX (seg));

  /* check is_not_null */
  entity = QO_NODE_ENTITY_SPEC (head);
  if (pt_is_name_node (node) && PT_SPEC_IS_ENTITY (entity))
    {
      const char *class_name = entity->info.spec.entity_name->info.name.original;
      int i;
      bool found = false;
      if (class_name != NULL)
	{
	  cls = sm_find_class (class_name);
	  if (cls != NULL)
	    {
	      constraints = sm_class_constraints (cls);
	      while (constraints != NULL)
		{
		  if (!SM_IS_CONSTRAINT_NOT_NULL_FAMILY (constraints->type))
		    {
		      constraints = constraints->next;
		      continue;
		    }

		  /* check columns on this constraint */
		  for (i = 0; constraints->attributes[i]; i++)
		    {
		      attrp = constraints->attributes[i];
		      if (intl_identifier_casecmp (node->info.name.original, attrp->header.name) == 0)
			{
			  QO_SEG_IS_NOT_NULL (seg) = true;
			  found = true;
			  break;
			}
		    }
		  if (found)
		    {
		      break;
		    }
		  constraints = constraints->next;
		}
	    }
	}
    }

  env->nsegs++;

  return seg;
}

/*
 * qo_join_segment () - This routine will look for the segment and set its tail
 *		     to the correct node
 *   return: QO_SEGMENT *
 *   head(in): head of join segment
 *   tail(in): tail of join segment
 *   name(in): name of join segment
 *   env(in): optimizer environment
 */
static QO_SEGMENT *
qo_join_segment (QO_NODE * head, QO_NODE * tail, PT_NODE * name, QO_ENV * env)
{
  QO_SEGMENT *seg = NULL;

  seg = lookup_seg (head, name, env);
  QO_ASSERT (env, seg != NULL);

  QO_SEG_TAIL (seg) = tail;	/* may be redundant */

  return seg;
}

/*
 * lookup_seg () -
 *   return: ptr to segment in segment table, or NULL if the segment is not
 *	     in the table
 *   head(in): head of the segment
 *   name(in): name of the segment
 *   env(in): optimizer environment
 */
QO_SEGMENT *
lookup_seg (QO_NODE * head, PT_NODE * name, QO_ENV * env)
{
  int i;
  bool found = false;

  if (pt_is_function_index_expr (env->parser, name, false))
    {
      int k = -1;
      /* we search through the segments that come from a function index. If one of these are matched by the PT_NODE,
       * there is no need to search other segments, since they will never match
       */
      const char *expr_str = parser_print_function_index_expr (QO_ENV_PARSER (env), name);

      if (expr_str != NULL)
	{
	  for (i = 0; (!found) && (i < env->nsegs); i++)
	    {
	      if (QO_SEG_FUNC_INDEX (QO_ENV_SEG (env, i)) == false)
		{
		  continue;
		}

	      /* match function index expression against the expression in the given query */
	      if (pt_str_compare_print (QO_SEG_NAME (QO_ENV_SEG (env, i)), expr_str) == 0)
		{
		  /* Also need to check whether the class alias names are matched. */
		  if (head != NULL
		      && !intl_identifier_casecmp (head->class_name, QO_SEG_HEAD (QO_ENV_SEG (env, i))->class_name))
		    {
		      found = true;
		      k = i;
		    }
		}
	    }
	}

      return ((found) ? QO_ENV_SEG (env, k) : NULL);
    }

  for (i = 0; (!found) && (i < env->nsegs); /* no increment step */ )
    {
      if (QO_SEG_HEAD (QO_ENV_SEG (env, i)) == head
	  && pt_name_equal (QO_ENV_PARSER (env), QO_SEG_PT_NODE (QO_ENV_SEG (env, i)), name))
	{
	  found = true;
	}
      else
	{
	  i++;
	}
    }

  return ((found) ? QO_ENV_SEG (env, i) : NULL);
}

/*
 * qo_add_final_segment () -
 *   return: PT_NODE *
 *   parser(in): parser environment
 *   tree(in): tree to walk
 *   arg(in):
 *   continue_walk(in):
 *
 * Note: This walk "pre" function looks up the segment for each
 *      node in the list.  If the node is a PT_NAME node, it can use it to
 *      find the final segment.  If the node is a dot expression, the final
 *      segment will be the segment associated with the PT_NAME node that is
 *      arg2 of the dot expression.
 */
static PT_NODE *
qo_add_final_segment (PARSER_CONTEXT * parser, PT_NODE * tree, void *arg, int *continue_walk)
{
  QO_ENV *env = *(QO_ENV **) arg;

  *continue_walk = PT_CONTINUE_WALK;

  if (tree->node_type == PT_NAME)
    {
      (void) set_seg_node (tree, env, &env->final_segs);
      *continue_walk = PT_LIST_WALK;
    }
  else if (tree->node_type == PT_DOT_)
    {
      (void) set_seg_node (tree->info.dot.arg2, env, &env->final_segs);
      *continue_walk = PT_LIST_WALK;
    }

  return tree;			/* don't alter tree structure */
}

/*
 * qo_add_output_segment () - qo_add_final_segment () for the SELECT list
 *   return: PT_NODE *
 *   parser(in): parser environment
 *   tree(in): tree to walk
 *   arg(in):
 *   continue_walk(in):
 *
 * Note: Nothing estimates a selectivity with a column of the SELECT list, so its histogram is not loaded
 *      (qo_seg_load_histogram ()): the copy of each would stay in the parser until the statement is closed.
 */
static PT_NODE *
qo_add_output_segment (PARSER_CONTEXT * parser, PT_NODE * tree, void *arg, int *continue_walk)
{
  QO_ENV *env = *(QO_ENV **) arg;
  PT_NODE *attr, *entity;
  QO_NODE *node;
  QO_SEGMENT *seg;

  *continue_walk = PT_CONTINUE_WALK;

  if (tree->node_type != PT_NAME && tree->node_type != PT_DOT_)
    {
      return tree;
    }

  attr = (tree->node_type == PT_DOT_) ? tree->info.dot.arg2 : tree;
  node = lookup_node (attr, env, &entity);
  if (node != NULL && (seg = lookup_seg (node, attr, env)) != NULL)
    {
      bitset_add (&env->final_segs, QO_SEG_IDX (seg));
    }
  *continue_walk = PT_LIST_WALK;

  return tree;			/* don't alter tree structure */
}

/*
 * qo_add_term () - Creates a new term in the env term table
 *   return: void
 *   conjunct(in): term to add
 *   term_type(in): is the term a path term?
 *   env(in): optimizer environment
 */
static QO_TERM *
qo_add_term (PT_NODE * conjunct, int term_type, QO_ENV * env)
{
  QO_TERM *term;
  QO_NODE *node;
  int idx;

  QO_ASSERT (env, conjunct->next == NULL);

  /* The conjuct could be PT_VALUE(0); (1) if an outer join condition was derived/transformed to the always-false ON
   * condition when type checking, expression evaluation or query rewrite transformation. We should sustained it for
   * correct outer join plan. It's different from ordinary WHERE condition. (2) Or is an always-false WHERE condition
   */
  QO_ASSERT (env, conjunct->node_type == PT_EXPR || conjunct->node_type == PT_VALUE);
  QO_ASSERT (env, env->nterms < env->Nterms);

  term = QO_ENV_TERM (env, env->nterms);

  /* fill in term */
  QO_TERM_CLASS (term) = QO_TC_SARG;	/* assume sarg until proven otherwise */
  QO_TERM_JOIN_TYPE (term) = NO_JOIN;
  QO_TERM_PT_EXPR (term) = conjunct;
  QO_TERM_LOCATION (term) =
    (conjunct->node_type == PT_EXPR ? conjunct->info.expr.location : conjunct->info.value.location);
  QO_TERM_SELECTIVITY (term) = 0.0;
  QO_TERM_RANK (term) = 0;
  QO_TERM_FLAG (term) = 0;	/* init */
  QO_TERM_IDX (term) = env->nterms;
  QO_TERM_MULTI_COL_SEGS (term) = NULL;	/* init */
  QO_TERM_MULTI_COL_CNT (term) = 0;	/* init */
  QO_TERM_PRED_ORDER (term) = pt_is_expr_node (conjunct) ? conjunct->info.expr.pred_order : 0;

  env->nterms++;

  if (conjunct->node_type == PT_EXPR)
    {
      (void) qo_analyze_term (term, term_type);
    }
  else
    {
      /* conjunct->node_type == PT_VALUE */
      if (!pt_false_search_condition (QO_ENV_PARSER (env), conjunct))
	{
	  /* is an always-true WHERE condition */
	  QO_TERM_SELECTIVITY (term) = 1.0;
	}

      if (conjunct->info.value.location == 0)
	{
	  /* is an always-false WHERE condition */
	  QO_TERM_CLASS (term) = QO_TC_OTHER;	/* is dummy */
	}
      else
	{
	  /* Assume 'conjunct->info.value.location' is same to QO_NODE idx */
	  node = QO_ENV_NODE (env, conjunct->info.value.location);
	  switch (QO_NODE_PT_JOIN_TYPE (node))
	    {
	    case PT_JOIN_INNER:
	      /* add always-false arg to each X, Y example: SELECT ... FROM X inner join Y on 0 <> 0; */
	      bitset_add (&(QO_TERM_NODES (term)), QO_NODE_IDX (node) - 1);

	      term = QO_ENV_TERM (env, env->nterms);

	      /* fill in term */
	      QO_TERM_CLASS (term) = QO_TC_SARG;
	      QO_TERM_JOIN_TYPE (term) = NO_JOIN;
	      QO_TERM_PT_EXPR (term) = conjunct;
	      QO_TERM_LOCATION (term) = conjunct->info.value.location;
	      if (!pt_false_search_condition (QO_ENV_PARSER (env), conjunct))
		{
		  /* is an always-true WHERE condition */
		  QO_TERM_SELECTIVITY (term) = 1.0;
		}
	      else
		{
		  QO_TERM_SELECTIVITY (term) = 0.0;
		}
	      QO_TERM_RANK (term) = 0;
	      QO_TERM_FLAG (term) = 0;	/* init */
	      QO_TERM_IDX (term) = env->nterms;

	      env->nterms++;

	      bitset_add (&(QO_TERM_NODES (term)), QO_NODE_IDX (node));
	      break;
	    case PT_JOIN_LEFT_OUTER:
	      bitset_add (&(QO_TERM_NODES (term)), QO_NODE_IDX (node));
	      break;
	    case PT_JOIN_RIGHT_OUTER:
	      /* emptying an anti join inner keeps every outer row instead of none, so skip to the node before it */
	      idx = QO_NODE_IDX (node) - 1;
	      while (QO_NODE_PT_JOIN_TYPE (QO_ENV_NODE (env, idx)) == PT_JOIN_ANTI)
		{
		  idx--;
		}
	      bitset_add (&(QO_TERM_NODES (term)), idx);
	      break;
	    case PT_JOIN_FULL_OUTER:	/* not used */
	      /* I don't know what is to be done for full outer. */
	      break;
	    default:
	      /* this should not happen */
	      bitset_add (&(QO_TERM_NODES (term)), QO_NODE_IDX (node));
	      break;
	    }
	}			/* else */
    }

  return term;
}

/*
 * qo_add_dep_term () -
 *   return: void
 *   derived_node(in): The node representing the dependent derived table
 *   depend_nodes(in):
 *   depend_segs(in):
 *   env(in): optimizer environment
 *
 * Note: Creates a new QO_TC_DEP_LINK term in the env term table, plus
 *	QO_TC_DEP_JOIN terms as necessary.  QO_TC_DEP_LINK terms are
 *	used only to capture dependency information between a node
 *	representing a dependent derived table and a node on which
 *	that derived table depends.
 */
static void
qo_add_dep_term (QO_NODE * derived_node, BITSET * depend_nodes, BITSET * depend_segs, QO_ENV * env)
{
  QO_TERM *term = NULL;
  BITSET_ITERATOR bi;
  int ni, di;

  QO_ASSERT (env, env->nterms < env->Nterms);

  term = QO_ENV_TERM (env, env->nterms);

  bitset_assign (&(QO_NODE_DEP_SET (derived_node)), depend_nodes);

  /* fill in term */
  QO_TERM_CLASS (term) = QO_TC_DEP_LINK;
  QO_TERM_PT_EXPR (term) = NULL;
  QO_TERM_LOCATION (term) = 0;
  QO_TERM_SELECTIVITY (term) = 1.0;
  QO_TERM_RANK (term) = 0;
  QO_TERM_FLAG (term) = 0;
  QO_TERM_IDX (term) = env->nterms;
  /* The planner takes the join type of a join from this term rather than from a dummy join term, and the outer join
   * type of the dummy join term reaches this term only when the two have the same nodes. Another table between the
   * derived table and its antecedent breaks that, so the outer join of the derived table is set here. */
  QO_TERM_JOIN_TYPE (term) = (QO_NODE_PT_JOIN_TYPE (derived_node) == PT_JOIN_LEFT_OUTER) ? JOIN_LEFT : JOIN_INNER;
  /*
   * This is misleading if |depend_nodes| > 1, but the planner is the
   * only party relying on this information, and it understands the
   * rules of the game.
   */
  QO_TERM_HEAD (term) = QO_ENV_NODE (env, bitset_first_member (depend_nodes));
  QO_TERM_TAIL (term) = derived_node;

  bitset_assign (&(QO_TERM_NODES (term)), depend_nodes);
  bitset_add (&(QO_TERM_NODES (term)), QO_NODE_IDX (derived_node));
  bitset_assign (&(QO_TERM_SEGS (term)), depend_segs);
  /*
   * Add this term to env->fake_terms so that we're not tempted to sarg
   * it if a mergeable join term between these nodes is also present.
   * This is part of the fix for PR 7314.
   */
  bitset_add (&(env->fake_terms), QO_TERM_IDX (term));

  env->nterms++;

  ni = bitset_iterate (depend_nodes, &bi);
  while ((di = bitset_next_member (&bi)) != -1)
    {
      QO_ASSERT (env, env->nterms < env->Nterms);
      term = QO_ENV_TERM (env, env->nterms);
      QO_TERM_CLASS (term) = QO_TC_DEP_JOIN;
      QO_TERM_PT_EXPR (term) = NULL;
      QO_TERM_SELECTIVITY (term) = 1.0;
      QO_TERM_RANK (term) = 0;
      QO_TERM_FLAG (term) = 0;
      QO_TERM_IDX (term) = env->nterms;
      bitset_add (&(QO_TERM_NODES (term)), ni);
      bitset_add (&(QO_TERM_NODES (term)), di);
      QO_TERM_HEAD (term) = QO_ENV_NODE (env, ni);
      QO_TERM_TAIL (term) = QO_ENV_NODE (env, di);
      /* same as the DEP_LINK term above, for an antecedent on the right of LEFT OUTER JOIN */
      QO_TERM_JOIN_TYPE (term) =
	(QO_NODE_PT_JOIN_TYPE (QO_TERM_TAIL (term)) == PT_JOIN_LEFT_OUTER) ? JOIN_LEFT : JOIN_INNER;
      /*
       * Do NOT add these terms to env->fake_terms, because (unlike the
       * DEP_LINK terms) there is no restriction on how they can be
       * implemented (e.g., if there's a mergeable term available to
       * join the two nodes, it's ok to use it).
       */
      env->nterms++;
    }

}

/*
 * qo_add_dummy_join_term () - Make and add dummy join term if there's no explicit
 *			    join term related with given two nodes
 *   return: void
 *   env(in): optimizer environment
 *   p_node(in):
 *   on_node(in):
 */
static QO_TERM *
qo_add_dummy_join_term (QO_ENV * env, QO_NODE * p_node, QO_NODE * on_node)
{
  int i;
  QO_TERM *term, *temp_term;
  QO_NODE *temp_node;

  QO_ASSERT (env, env->nterms < env->Nterms);
  QO_ASSERT (env, QO_NODE_IDX (p_node) >= 0);
  QO_ASSERT (env, QO_NODE_IDX (p_node) + 1 == QO_NODE_IDX (on_node));
  QO_ASSERT (env, QO_NODE_LOCATION (on_node) > 0);

  term = QO_ENV_TERM (env, env->nterms);

  /* fill in term */
  QO_TERM_CLASS (term) = QO_TC_DUMMY_JOIN;
  bitset_add (&(QO_TERM_NODES (term)), QO_NODE_IDX (p_node));
  bitset_add (&(QO_TERM_NODES (term)), QO_NODE_IDX (on_node));
  QO_TERM_HEAD (term) = p_node;
  QO_TERM_TAIL (term) = on_node;
  QO_TERM_PT_EXPR (term) = NULL;
  QO_TERM_LOCATION (term) = QO_NODE_LOCATION (on_node);
  QO_TERM_SELECTIVITY (term) = 1.0;
  QO_TERM_RANK (term) = 0;

  switch (QO_NODE_PT_JOIN_TYPE (on_node))
    {
    case PT_JOIN_INNER:
      QO_TERM_JOIN_TYPE (term) = JOIN_INNER;
      break;
    case PT_JOIN_LEFT_OUTER:
      QO_TERM_JOIN_TYPE (term) = JOIN_LEFT;
      for (i = 0; i < env->nterms; i++)
	{
	  temp_term = QO_ENV_TERM (env, i);
	  temp_node = QO_ENV_NODE (env, QO_TERM_LOCATION (temp_term));
	  if (temp_node == on_node && QO_OUTER_JOIN_TERM (temp_term))
	    {
	      break;
	    }
	}
      if (i == env->nterms)
	{
	  /* if join term does not exists, add outer dep set */
	  QO_ADD_OUTER_DEP_SET (on_node, p_node);
	}
      break;
    case PT_JOIN_RIGHT_OUTER:
      QO_TERM_JOIN_TYPE (term) = JOIN_RIGHT;
      QO_ADD_OUTER_DEP_SET (on_node, p_node);
      break;
    case PT_JOIN_FULL_OUTER:	/* not used */
      QO_TERM_JOIN_TYPE (term) = JOIN_OUTER;
      break;
    case PT_JOIN_SEMI:
      QO_TERM_JOIN_TYPE (term) = JOIN_INNER;
      QO_ADD_SEMI_ANTI_DEP_SET (on_node, p_node);
      break;
    case PT_JOIN_ANTI:
      QO_TERM_JOIN_TYPE (term) = JOIN_INNER;
      QO_ADD_SEMI_ANTI_DEP_SET (on_node, p_node);
      break;
    default:
      /* this should not happen */
      assert (false);
      QO_TERM_JOIN_TYPE (term) = JOIN_INNER;
      break;
    }
  QO_TERM_FLAG (term) = 0;
  QO_TERM_IDX (term) = env->nterms;

  env->nterms++;

  QO_ASSERT (env, QO_TERM_CAN_USE_INDEX (term) == 0);

  return term;
}

/*
 * qo_add_inner_dummy_join_term () - make and add an inner dummy join term between two nodes
 *   return: the term added
 *   env(in): optimizer environment
 *   head_node(in): the node with the lower index
 *   tail_node(in): the node with the higher index
 *
 * Behavior:
 *   - The term stands for no ON clause: location 0 keeps QO_ON_COND_TERM () false, and JOIN_INNER keeps
 *     QO_OUTER_JOIN_TERM () false. It adds no node to a dependency set.
 *   - qo_add_dummy_join_term () makes the dummy join term of an ANSI join node instead. It gives the term the location
 *     of the node, and it adds the node before it to the dependency set of a right outer, semi or anti join node,
 *     and of a left outer join node that has no outer join term.
 */
static QO_TERM *
qo_add_inner_dummy_join_term (QO_ENV * env, QO_NODE * head_node, QO_NODE * tail_node)
{
  QO_TERM *term;

  QO_ASSERT (env, env->nterms < env->Nterms);
  QO_ASSERT (env, QO_NODE_IDX (head_node) >= 0);
  QO_ASSERT (env, QO_NODE_IDX (head_node) < QO_NODE_IDX (tail_node));

  term = QO_ENV_TERM (env, env->nterms);

  /* fill in term */
  QO_TERM_CLASS (term) = QO_TC_DUMMY_JOIN;
  bitset_add (&(QO_TERM_NODES (term)), QO_NODE_IDX (head_node));
  bitset_add (&(QO_TERM_NODES (term)), QO_NODE_IDX (tail_node));
  QO_TERM_HEAD (term) = head_node;
  QO_TERM_TAIL (term) = tail_node;
  QO_TERM_PT_EXPR (term) = NULL;
  QO_TERM_LOCATION (term) = 0;
  QO_TERM_SELECTIVITY (term) = 1.0;
  QO_TERM_RANK (term) = 0;

  QO_TERM_JOIN_TYPE (term) = JOIN_INNER;
  QO_TERM_FLAG (term) = 0;
  QO_TERM_IDX (term) = env->nterms;

  env->nterms++;

  QO_ASSERT (env, QO_TERM_CAN_USE_INDEX (term) == 0);

  return term;
}

/*
 * qo_add_connected_dummy_join_terms () - add dummy join terms until the nodes each ON clause reads are connected
 *   without going through the node of that ON clause
 *   return: void
 *   env(in): optimizer environment
 *
 * Behavior:
 *   - The terms are for the nodes that come after a node their ON clause reads: an outer, semi or anti join node, and
 *     an inner join node whose ON clause reads a node an earlier outer join null-pads.
 *   - Each dummy join term joins one more group of joined nodes to the nodes already joined to the first node
 *     the ON clause reads. The nodes in between that the ON clause does not read get no term.
 *
 * Reason:
 *   - planner_visit_node () grows a join order along join edges only. When only the node of an ON clause connects
 *     the nodes the ON clause reads, and the node comes after them, the planner finds no join order.
 *   - These leave no join edge between the nodes an ON clause reads:
 *       + a cross join, which has no ON clause.
 *       + a merged view whose FROM clause is a cartesian product, which brings its tables in as PT_JOIN_NONE specs.
 *       + an ON clause condition over three or more nodes, which is no join edge.
 *
 * Steps (for each node, as on_node):
 *   Step 1: add the node before on_node to visitable_set.
 *   Step 2: go on only when on_node comes after a node its ON clause reads.
 *   Step 3: collect dependent_set, the nodes before on_node that its ON clause reads and, for a right outer join, the
 *           join expression to its left.
 *   Step 4: add dummy join terms until dependent_set is connected without going through on_node, unless on_node is
 *           an inner join node.
 */
static void
qo_add_connected_dummy_join_terms (QO_ENV * env)
{
  int on_node_idx, first_idx, unconnected_idx, node_idx, link_idx, target_idx, term_idx;
  BITSET visitable_set, dependent_set, connected_set, target_set, supplier_set;
  QO_NODE *on_node, *node;
  QO_TERM *term;

  bitset_init (&visitable_set, env);
  bitset_init (&dependent_set, env);
  bitset_init (&connected_set, env);
  bitset_init (&target_set, env);
  bitset_init (&supplier_set, env);

  /* The Step comments below follow this query.
   *
   * e.g. select count(*)
   *        from ta
   *             cross join tb
   *             left outer join tc on tc.ca = ta.ca
   *             cross join td
   *             left outer join te on te.ca = tb.ca and te.cb = td.cb;
   *
   * Step 2 lets tc and te through. tc reads ta alone, so it needs no term.
   * te reads tb and td, so it needs one; see the rounds in Step 4. */
  for (on_node_idx = 1; on_node_idx < env->nnodes; on_node_idx++)
    {
      /* Step 1: add the node before on_node to visitable_set.
       *
       * visitable_set = { i : 0 <= i < on_node_idx }.
       * One node enters it at the top of each iteration, before any continue, so it holds every node before on_node.
       *
       * Only join edges inside visitable_set count.
       * The planner cannot go through on_node to reach a node on_node comes after.
       * A later node can come after the same nodes, so a path through a later node does not count either. */
      bitset_add (&visitable_set, on_node_idx - 1);

      on_node = QO_ENV_NODE (env, on_node_idx);

      /* Step 2: go on only when on_node comes after a node its ON clause reads.
       *
       * An outer join node always does.
       * A semi or anti join node, which an IN or EXISTS subquery unnests into, does as well.
       * Only a semi join node read with its duplicates removed can come first, and it gets the terms all the same.
       *
       * e.g. select count(*)
       *        from ta
       *             cross join tb
       *       where cast (1 as varchar) in (select tc.ca from tc where tc.ca = tc.ca or ta.cb = ta.cb);
       *
       *      The rewrite turns it into ta cross join tb semi join tc
       *      on tc.ca = cast (1 as varchar) and (cast (1 as varchar) = cast (1 as varchar) or ta.cb = ta.cb).
       *
       *      No term joins tc with ta, and qo_optimize_helper () adds a dummy join term from tb to tc,
       *      so tc comes after ta and tb. */
      if (!QO_NODE_IS_OUTER_JOIN (on_node) && !QO_NODE_IS_SEMI_ANTI_JOIN (on_node))
	{
	  /* An inner join node comes after the earlier outer joins that null-pad a node its ON clause reads.
	   * It does not come after the other nodes its ON clause reads,
	   * but a condition over three or more nodes is no join edge, so those nodes can be left unconnected. */
	  BITSET_CLEAR (supplier_set);
	  qo_get_on_cond_null_suppliers (env, on_node, &supplier_set);
	  if (bitset_is_empty (&supplier_set))
	    {
	      continue;
	    }

	  /* The planner can join an inner join node before the other nodes its ON clause reads, so a path through on_node
	   * counts. The ON clause filters like a WHERE clause, and its condition on such a node is checked when the node
	   * is joined.
	   *
	   * e.g. select count(*)
	   *        from ta
	   *             cross join tb
	   *             left outer join tc on tc.ca = tb.ca
	   *             inner join td on td.ca = tc.ca and td.cb = ta.cb;
	   *
	   *      td reads ta and tc, and its join edges connect them, so tb -> tc -> td -> ta needs no term.
	   *      A term between ta and tb would add the cartesian product of ta and tb as a join order.
	   *
	   * Step 1 of the next on_node adds on_node to visitable_set all the same. */
	  bitset_add (&visitable_set, on_node_idx);
	}

      /* Step 3: collect dependent_set, the nodes before on_node that its ON clause reads and, for a right outer join, the
       * join expression to its left.
       *
       * dependent_set = U { QO_TERM_NODES (term) : term is an ON cond term at the location of on_node }.
       *
       * e.g. on tc.ca = ta.ca                    ->  {ta, tc}
       *      on te.ca = tb.ca and te.cb = td.cb  ->  {tb, td, te}
       *
       * QO_NODE_OUTER_DEP_SET (on_node) cannot stand in for this scan.
       * add_hint () writes the join order of an ORDERED or LEADING hint into that set as well,
       * so a term added to reach a node in it would make up a join the query does not have. */
      BITSET_CLEAR (dependent_set);
      for (term_idx = 0; term_idx < env->nterms; term_idx++)
	{
	  term = QO_ENV_TERM (env, term_idx);
	  if (QO_ON_COND_TERM (term) && (QO_TERM_LOCATION (term) == QO_NODE_LOCATION (on_node)))
	    {
	      bitset_union (&dependent_set, &(QO_TERM_NODES (term)));
	    }
	}

      /* dependent_set -= { on_node_idx }, which its own ON clause terms carry.
       *
       * e.g. tc  ->  {ta}
       *      te  ->  {tb, td} */
      bitset_remove (&dependent_set, on_node_idx);

      /* dependent_set &= visitable_set, which takes out the nodes after on_node.
       *
       * The ON clause of an inner join with a merged view stays on the first table of the view, so it can read the later
       * tables of the view. on_node does not come after them, as a condition on such a table is checked when the table
       * is joined.
       *
       * e.g. create view va as select tc.ca, td.cb from tc inner join td on td.ca = tc.ca;
       *      select count(*) from ta left outer join tb on tb.ca = ta.ca inner join va on va.cb = ta.cb;
       *
       *      tc  ->  {ta, tb, td}  ->  {ta, tb} */
      bitset_intersect (&dependent_set, &visitable_set);

      /* A right outer join preserves its rows against the whole join expression to its left,
       * not only against the nodes its ON clause reads.
       *
       * qo_optimize_helper () walks that chain to record the order;
       * walk the same chain here so dependent_set covers it.
       * A cross join keeps the join expression; only a comma closes it.
       *
       * In both queries below the ON clause reads tb alone, so the scan above gives {tb}.
       * Only the join written before tb tells them apart.
       *
       *        table  ca
       *        -----  -------
       *        ta     1, 2, 3
       *        tb     1, 2
       *        tc     1, 2, 4
       *
       * e.g. select count(*), count(ta.ca), count(tb.ca), count(tc.ca)
       *        from ta
       *             cross join tb
       *             right outer join tc
       *             on tb.ca = tc.ca  ->  {ta, tb}
       *
       *        count(*)  count(ta.ca)  count(tb.ca)  count(tc.ca)
       *        --------  ------------  ------------  ------------
       *               7             6             6             7
       *
       *      The cross join keeps tb in the chain, so the walk goes back to ta.
       *      Without ta in dependent_set, the planner can multiply the null-padded rows by ta.
       *
       * e.g. select count(*), count(ta.ca), count(tb.ca), count(tc.ca)
       *        from ta, tb
       *             right outer join tc
       *             on tb.ca = tc.ca  ->  {tb}
       *
       *        count(*)  count(ta.ca)  count(tb.ca)  count(tc.ca)
       *        --------  ------------  ------------  ------------
       *               9             9             6             9
       *
       *      The comma closes the chain at tb, so ta stays out. */
      if (QO_NODE_PT_JOIN_TYPE (on_node) == PT_JOIN_RIGHT_OUTER)
	{
	  for (node_idx = on_node_idx - 1; node_idx >= 0; node_idx--)
	    {
	      bitset_add (&dependent_set, node_idx);

	      node = QO_ENV_NODE (env, node_idx);
	      if (!QO_NODE_IS_ANSI_JOIN (node) && QO_NODE_PT_JOIN_TYPE (node) != PT_JOIN_CROSS)
		{
		  break;
		}
	    }
	}

      /* Step 4: add dummy join terms until dependent_set is connected without going through on_node, unless on_node
       * is an inner join node.
       *
       * first_idx = the lowest node in dependent_set.
       *
       * e.g. {ta}      ->  ta
       *      {tb, td}  ->  tb
       *
       * dependent_set is never empty: qo_optimize_helper () gave on_node a join term or a dummy join term to an earlier
       * node at its location, and an inner join node got past Step 2 because its ON clause reads an earlier node. */
      first_idx = bitset_first_member (&dependent_set);
      QO_ASSERT (env, first_idx >= 0);

      /* unconnected_idx starts right above first_idx and only moves up, as connected_set only grows. */
      unconnected_idx = first_idx + 1;

      /* e.g. te works through these rounds.
       *
       *   round 1  connected_set = {tb}      ->  td missing, target_set = {td}, add tb-td
       *   round 2  connected_set = {tb, td}  ->  dependent_set covered, stop
       *
       *   ta and tc get no term, as te reads neither. */
      while (true)
	{
	  /* connected_set = the nodes joined to first_idx */
	  qo_get_joined_nodes (env, &visitable_set, first_idx, &connected_set);

	  /* stop once dependent_set - connected_set = {}, so there is nothing left to connect.
	   *
	   * e.g. tc  round 1  {ta}      - {ta}      = {}    ->  break
	   *      te  round 1  {tb, td}  - {tb}      = {td}  ->  add a dummy join term
	   *          round 2  {tb, td}  - {tb, td}  = {}    ->  break */
	  if (bitset_subset (&connected_set, &dependent_set))
	    {
	      break;		/* move on to the next on_node_idx */
	    }

	  /* node_idx = the lowest node of dependent_set - connected_set */
	  bitset_assign (&target_set, &dependent_set);
	  bitset_difference (&target_set, &connected_set);
	  node_idx = bitset_first_member (&target_set);

	  /* target_set = the nodes joined to node_idx */
	  qo_get_joined_nodes (env, &visitable_set, node_idx, &target_set);

	  /* unconnected_idx = min { i : i >= unconnected_idx, i not in connected_set }.
	   * node_idx is not in connected_set, so the scan halts there at the latest. */
	  while (BITSET_MEMBER (connected_set, unconnected_idx))
	    {
	      unconnected_idx++;
	    }

	  /* unconnected_idx < on_node_idx: dependent_set still has a node outside connected_set,
	   * its index is below on_node_idx, and unconnected_idx does not pass it.
	   *
	   * dependent_set has no node at or after on_node_idx, as Step 3 took them out. */
	  QO_ASSERT (env, unconnected_idx < on_node_idx);

	  /* If the node right after the connected nodes is in target_set, link it to the node before it,
	   * which is connected.
	   * Otherwise link the lowest node of target_set to the highest connected node below it,
	   * so the nodes in between that on_node does not read get no term. */
	  if (BITSET_MEMBER (target_set, unconnected_idx))
	    {
	      target_idx = unconnected_idx;
	      link_idx = unconnected_idx - 1;
	    }
	  else
	    {
	      target_idx = bitset_first_member (&target_set);
	      link_idx = target_idx - 1;
	      while (link_idx >= 0 && !BITSET_MEMBER (connected_set, link_idx))
		{
		  link_idx--;
		}
	      if (link_idx < 0)
		{
		  /* every connected node is above target_set */
		  link_idx = bitset_first_member (&connected_set);
		}
	    }

	  /* the next round reaches target_set over this term, so the loop always makes progress */
	  (void) qo_add_inner_dummy_join_term (env, QO_ENV_NODE (env, MIN (link_idx, target_idx)),
					       QO_ENV_NODE (env, MAX (link_idx, target_idx)));
	}
    }

  bitset_delset (&visitable_set);
  bitset_delset (&dependent_set);
  bitset_delset (&connected_set);
  bitset_delset (&target_set);
  bitset_delset (&supplier_set);
}

/*
 * qo_add_cross_dummy_join_terms () - add a dummy join term between a cross join or comma node and the nearest node
 *   before it in its partition
 *   return: void
 *   env(in): optimizer environment
 *
 * Behavior:
 *   - The term goes to the nearest node before the node in its partition. A term to a node of another partition would
 *     merge two partitions, so the nodes in between that are in another partition get no term.
 *
 * Reason:
 *   - planner_visit_node () grows a join order along join edges only, and a join order starts at one node.
 *     When a partition holds two nodes that can be placed only at the start of a join order, such as the first nodes
 *     of two outer join chains that a later condition joins, the planner finds no join order.
 *   - A cross join or a comma allows a cartesian product at its place in the FROM clause, so a term there gives
 *     the planner a join order without merging partitions.
 *
 * Steps (for each node):
 *   Step 1: go on only when the node is a cross join node or a table after a comma in the FROM clause.
 *   Step 2: go on only when a node before the node is in its partition, and take the nearest one.
 *   Step 3: go on only when no join edge joins the node to a node before it.
 *   Step 4: go on only when the planner cannot visit every node of the partition.
 *   Step 5: add a dummy join term between the two.
 */
static void
qo_add_cross_dummy_join_terms (QO_ENV * env)
{
  int node_idx, link_idx, term_idx;
  BITSET all_set, partition_set, before_set;
  QO_NODE *node;
  QO_TERM *term;

  bitset_init (&all_set, env);
  bitset_init (&partition_set, env);
  bitset_init (&before_set, env);

  /* all_set = every node, as a partition follows every join edge */
  for (node_idx = 0; node_idx < env->nnodes; node_idx++)
    {
      bitset_add (&all_set, node_idx);
    }

  for (node_idx = 1; node_idx < env->nnodes; node_idx++)
    {
      node = QO_ENV_NODE (env, node_idx);

      /* before_set = the nodes before node_idx */
      bitset_add (&before_set, node_idx - 1);

      /* Step 1: go on only when the node is a cross join node or a table after a comma in the FROM clause;
       * a node of a path expression has no location in the FROM clause, though its join type is PT_JOIN_NONE */
      if (QO_NODE_LOCATION (node) <= 0
	  || (QO_NODE_PT_JOIN_TYPE (node) != PT_JOIN_CROSS && QO_NODE_PT_JOIN_TYPE (node) != PT_JOIN_NONE))
	{
	  continue;
	}

      /* Step 2: go on only when a node before the node is in its partition.
       * partition_set = the nodes joined to node_idx
       * link_idx = max { i : i < node_idx, i in partition_set }
       *
       * e.g. ta right join tb on tb.ca = ta.ca cross join tx cross join tc left join td on td.ca = tc.ca
       *        inner join te on te.ca = td.ca where te.cb = tb.cb
       *
       *      For tc, partition_set = {ta, tb, tc, td, te} and link_idx = tb.
       *      The term is tb-tc, and tx gets no term. */
      qo_get_joined_nodes (env, &all_set, node_idx, &partition_set);
      link_idx = node_idx - 1;
      while (link_idx >= 0 && !BITSET_MEMBER (partition_set, link_idx))
	{
	  link_idx--;
	}
      if (link_idx < 0)
	{
	  continue;
	}

      /* Step 3: go on only when no join edge joins the node to a node before it;
       * with one, a join order can go from the nodes before it to the node */
      for (term_idx = 0; term_idx < env->nterms; term_idx++)
	{
	  term = QO_ENV_TERM (env, term_idx);
	  if (QO_IS_EDGE_TERM (term) && BITSET_MEMBER (QO_TERM_NODES (term), node_idx)
	      && bitset_intersects (&(QO_TERM_NODES (term)), &before_set))
	    {
	      break;
	    }
	}
      if (term_idx < env->nterms)
	{
	  continue;
	}

      /* Step 4: go on only when the planner cannot visit every node of the partition;
       * a term where the planner visits every node already only adds join orders and changes the plan */
      if (qo_can_visit_all_nodes (env, &partition_set))
	{
	  continue;
	}

      /* Step 5: add a dummy join term between the two */
      (void) qo_add_inner_dummy_join_term (env, QO_ENV_NODE (env, link_idx), QO_ENV_NODE (env, node_idx));
    }

  bitset_delset (&all_set);
  bitset_delset (&partition_set);
  bitset_delset (&before_set);
}

/*
 * qo_get_joined_nodes () - get the nodes that join edges inside scope_set reach from a node
 *   return: void
 *   env(in): optimizer environment
 *   scope_set(in): the nodes every join edge it follows has to stay inside
 *   node_idx(in): the node to start from
 *   node_set(out): node_idx and every node reached from it
 *
 * Behavior:
 *   - A join edge is a term QO_IS_EDGE_TERM () accepts. The direction of the edge and the dependency sets of its
 *     nodes are not looked at.
 *   - A term can come before the term that brings its first node into node_set, so the scan over the terms repeats
 *     until no node enters node_set.
 */
static void
qo_get_joined_nodes (QO_ENV * env, BITSET * scope_set, int node_idx, BITSET * node_set)
{
  int term_idx, prev_size;
  QO_TERM *term;

  BITSET_CLEAR (*node_set);
  bitset_add (node_set, node_idx);

  do
    {
      prev_size = bitset_cardinality (node_set);
      for (term_idx = 0; term_idx < env->nterms; term_idx++)
	{
	  term = QO_ENV_TERM (env, term_idx);
	  if (QO_IS_EDGE_TERM (term) && bitset_subset (scope_set, &(QO_TERM_NODES (term)))
	      && bitset_intersects (node_set, &(QO_TERM_NODES (term))))
	    {
	      bitset_union (node_set, &(QO_TERM_NODES (term)));
	    }
	}
    }
  while (prev_size != bitset_cardinality (node_set));	/* stop once no node enters */
}

/*
 * qo_can_visit_all_nodes () - check whether the planner can visit every node of a node set
 *   return: true if the planner can visit every node of node_set
 *   env(in): optimizer environment
 *   node_set(in): the nodes joined to a node (qo_get_joined_nodes ())
 *
 * Behavior:
 *   - The planner visits a node next when the node comes after visited nodes only (qo_node_can_be_placed ()) and
 *     a join edge joins the node to a visited node (planner_visit_node ()).
 *   - The planner can visit a SEMI join node read with its duplicates removed before the nodes its ON clause reads,
 *     and it also follows the join edges that qo_generate_implied_join_terms () adds after this check.
 *     This check follows neither, so it can return false where the planner visits every node, and then a dummy join
 *     term the planner does not need is added.
 *
 * Method:
 *   Both conditions hold for more nodes as more nodes are visited, so visiting any node that can come next until none
 *   is left visits every node that the planner can visit from the same start, whatever the order of visiting.
 *
 * Steps (for each node of the set):
 *   Step 1: go on only when the node comes after no node.
 *   Step 2: visit the node first.
 *   Step 3: return true when the visited nodes cover the set.
 *   Step 4: look for a node to visit next; when none is found, go on to the next start.
 *   Step 5: take a node that is not visited yet and comes after visited nodes only.
 *   Step 6: visit the node when a join edge joins it to a visited node, and go back to Step 3.
 */
static bool
qo_can_visit_all_nodes (QO_ENV * env, BITSET * node_set)
{
  int start_idx, node_idx, term_idx;
  bool all_visited, is_visited;
  BITSET visited_set, other_set;
  BITSET_ITERATOR start_iter, node_iter;
  QO_NODE *node;
  QO_TERM *term;

  bitset_init (&visited_set, env);
  bitset_init (&other_set, env);

  all_visited = false;
  for (start_idx = bitset_iterate (node_set, &start_iter); start_idx != -1 && !all_visited;
       start_idx = bitset_next_member (&start_iter))
    {
      /* Step 1: go on only when the node comes after no node */
      node = QO_ENV_NODE (env, start_idx);
      if (!bitset_is_empty (&(QO_NODE_DEP_SET (node))) || !bitset_is_empty (&(QO_NODE_OUTER_DEP_SET (node)))
	  || !bitset_is_empty (&(QO_NODE_SEMI_ANTI_DEP_SET (node))))
	{
	  continue;
	}

      /* Step 2: visit the node first */
      BITSET_CLEAR (visited_set);
      bitset_add (&visited_set, start_idx);

      do
	{
	  /* Step 3: return true when the visited nodes cover the set */
	  all_visited = bitset_subset (&visited_set, node_set);

	  /* Step 4: look for a node to visit next; when none is found, go on to the next start */
	  is_visited = false;
	  for (node_idx = bitset_iterate (node_set, &node_iter); node_idx != -1 && !is_visited && !all_visited;
	       node_idx = bitset_next_member (&node_iter))
	    {
	      /* Step 5: take a node that is not visited yet and comes after visited nodes only */
	      node = QO_ENV_NODE (env, node_idx);
	      if (BITSET_MEMBER (visited_set, node_idx) || !bitset_subset (&visited_set, &(QO_NODE_DEP_SET (node)))
		  || !bitset_subset (&visited_set, &(QO_NODE_OUTER_DEP_SET (node)))
		  || !bitset_subset (&visited_set, &(QO_NODE_SEMI_ANTI_DEP_SET (node))))
		{
		  continue;
		}

	      /* Step 6: visit the node when a join edge joins it to a visited node, and go back to Step 3 */
	      for (term_idx = 0; term_idx < env->nterms && !is_visited; term_idx++)
		{
		  term = QO_ENV_TERM (env, term_idx);
		  if (!QO_IS_EDGE_TERM (term) || !BITSET_MEMBER (QO_TERM_NODES (term), node_idx))
		    {
		      continue;
		    }

		  bitset_assign (&other_set, &(QO_TERM_NODES (term)));
		  bitset_remove (&other_set, node_idx);
		  if (!bitset_is_empty (&other_set) && bitset_subset (&visited_set, &other_set))
		    {
		      bitset_add (&visited_set, node_idx);
		      is_visited = true;
		    }
		}
	    }
	}
      while (is_visited);
    }

  bitset_delset (&visited_set);
  bitset_delset (&other_set);

  return all_visited;
}

/*
 * qo_analyze_term () - determine the selectivity and class of the given term
 *   return: void
 *   term(in): term to analyze
 *   term_type(in): predicate, path or selector path term
 */
static void
qo_analyze_term (QO_TERM * term, int term_type)
{
  QO_ENV *env = NULL;
  PARSER_CONTEXT *parser = NULL;
  bool merge_applies;
  bool lhs_indexable, rhs_indexable;
  bool inst_num;
  PT_NODE *pt_expr = NULL, *lhs_expr = NULL, *rhs_expr = NULL, *func_arg = NULL;
  QO_NODE *head_node = NULL, *tail_node = NULL;
  QO_SEGMENT *head_seg = NULL, *tail_seg = NULL;
  BITSET lhs_segs, rhs_segs, lhs_nodes, rhs_nodes, multi_col_segs;
  BITSET_ITERATOR iter;
  PT_OP_TYPE op_type = PT_AND;
  int i, n, t, segs, j;

  env = QO_TERM_ENV (term);

  QO_ASSERT (env, QO_TERM_LOCATION (term) >= 0);

  parser = QO_ENV_PARSER (env);
  pt_expr = QO_TERM_PT_EXPR (term);
  merge_applies = true;		/* until proven otherwise */
  lhs_indexable = rhs_indexable = false;	/* until proven as indexable */
  lhs_expr = rhs_expr = NULL;

  bitset_init (&lhs_segs, env);
  bitset_init (&rhs_segs, env);
  bitset_init (&lhs_nodes, env);
  bitset_init (&rhs_nodes, env);
  bitset_init (&multi_col_segs, env);

  if (pt_expr->node_type != PT_EXPR)
    {
      goto wrapup;
    }

  if (PT_EXPR_INFO_IS_FLAGED (pt_expr, PT_EXPR_INFO_LIKE_DERIVED_RANGE))
    {
      /* keep real selectivity for index-access cost; flag so row-count skips it */
      QO_TERM_SET_FLAG (term, QO_TERM_LIKE_DERIVED_RANGE);
    }

  if (PT_EXPR_INFO_IS_FLAGED (pt_expr, PT_EXPR_INFO_LIKE_HAS_DERIVED_RANGE))
    {
      /* the LIKE the range above was derived from */
      QO_TERM_SET_FLAG (term, QO_TERM_LIKE_HAS_DERIVED_RANGE);
    }

  if (PT_EXPR_INFO_IS_FLAGED (pt_expr, PT_EXPR_INFO_OR_DERIVED))
    {
      /* counted at the node scan (qo_node_add_sarg ()); the origin factor is discounted in
       * qo_derived_term_compensate () so the join output estimate stays unchanged */
      QO_TERM_SET_FLAG (term, QO_TERM_OR_DERIVED);
    }

  if (PT_EXPR_INFO_IS_FLAGED (pt_expr, PT_EXPR_INFO_OR_DERIVED_EXPENSIVE))
    {
      /* make_pred_from_plan () drops it from the data filter unless an index adopted it */
      QO_TERM_SET_FLAG (term, QO_TERM_OR_DERIVED_EXPENSIVE);
    }

  if (PT_EXPR_INFO_IS_FLAGED (pt_expr, PT_EXPR_INFO_OR_DERIVED_COLUMN))
    {
      /* a key range on one column: qo_derived_term_origin () looks for its origin on its node */
      QO_TERM_SET_FLAG (term, QO_TERM_OR_DERIVED_COLUMN);
    }

  /* only interesting in one predicate term; if 'term' has 'or_next', it was derived from OR term */
  /* also cases that are too complicated and unusual to consider here: (cond and/or cond) is true/false (cond and/or
   * cond) =/!= (cond and/or cond).
   */
  if (pt_expr->or_next == NULL && (pt_expr->info.expr.arg1 == NULL || pt_expr->info.expr.arg1->next == NULL)
      && (pt_expr->info.expr.arg2 == NULL || pt_expr->info.expr.arg2->next == NULL))
    {
      QO_TERM_SET_FLAG (term, QO_TERM_SINGLE_PRED);

      op_type = pt_expr->info.expr.op;
      switch (op_type)
	{

	  /* operators classified as lhs- and rhs-indexable */
	case PT_EQ:
	  QO_TERM_SET_FLAG (term, QO_TERM_EQUAL_OP);
	  [[fallthrough]];
	case PT_LT:
	case PT_LE:
	case PT_GT:
	case PT_GE:
	  /* temporary guess; RHS could be a indexable segment */
	  rhs_indexable = true;
	  [[fallthrough]];

	  /* operators classified as rhs-indexable */
	case PT_BETWEEN:
	case PT_RANGE:
	  if (op_type == PT_RANGE)
	    {
	      assert (pt_expr->info.expr.arg2 != NULL);

	      if (pt_expr->info.expr.arg2)
		{
		  PT_NODE *between_and;

		  between_and = pt_expr->info.expr.arg2;
		  if (between_and->or_next)
		    {
		      /* is RANGE (r1, r2, ...) */
		      QO_TERM_SET_FLAG (term, QO_TERM_RANGELIST);
		    }

		  for (; between_and; between_and = between_and->or_next)
		    {
		      if (between_and->info.expr.op != PT_BETWEEN_EQ_NA)
			{
			  break;
			}
		    }

		  if (between_and == NULL)
		    {
		      /* All ranges are EQ */
		      QO_TERM_SET_FLAG (term, QO_TERM_EQUAL_OP);
		    }
		}
	    }
	  [[fallthrough]];
	case PT_IS_IN:
	case PT_EQ_SOME:
	  /* temporary guess; LHS could be a indexable segment */
	  if (op_type == PT_IS_IN || op_type == PT_EQ_SOME)
	    {
	      /* 'RANGE LIST' flag is needed for 'IN' OP to avoid duplication of RANGE OP when index scan */
	      QO_TERM_SET_FLAG (term, QO_TERM_RANGELIST);
	    }
	  lhs_indexable = true;
	  [[fallthrough]];

	  /* operators classified as not-indexable */
	case PT_NOT_BETWEEN:
	case PT_IS_NOT_IN:
	case PT_GE_SOME:
	case PT_GT_SOME:
	case PT_LT_SOME:
	case PT_LE_SOME:
	case PT_EQ_ALL:
	case PT_GE_ALL:
	case PT_GT_ALL:
	case PT_LT_ALL:
	case PT_LE_ALL:
	case PT_NE:
	case PT_SETEQ:
	case PT_SETNEQ:
	case PT_SUPERSETEQ:
	case PT_SUPERSET:
	case PT_SUBSET:
	case PT_SUBSETEQ:
	case PT_NE_SOME:
	case PT_NE_ALL:
	case PT_LIKE:
	case PT_NOT_LIKE:
	case PT_RLIKE:
	case PT_NOT_RLIKE:
	case PT_RLIKE_BINARY:
	case PT_NOT_RLIKE_BINARY:
	case PT_NULLSAFE_EQ:
	  /* RHS of the expression */
	  rhs_expr = pt_expr->info.expr.arg2;
	  /* get segments from RHS of the expression */
	  qo_expr_segs (env, rhs_expr, &rhs_segs);
	  [[fallthrough]];

	case PT_IS_NULL:
	case PT_IS_NOT_NULL:
	case PT_EXISTS:
	case PT_IS:
	case PT_IS_NOT:
	  /* LHS of the expression */
	  lhs_expr = pt_expr->info.expr.arg1;
	  /* get segments from LHS of the expression */
	  qo_expr_segs (env, lhs_expr, &lhs_segs);
	  /* now break switch statement */
	  break;

	case PT_OR:
	  QO_TERM_SET_FLAG (term, QO_TERM_OR_PRED);
	  [[fallthrough]];
	case PT_NOT:
	case PT_XOR:
	  /* get segments from the expression itself */
	  qo_expr_segs (env, pt_expr, &lhs_segs);
	  break;

	  /* the other operators that can not be used as term; error case */
	default:
	  /* stop processing */
	  QO_ABORT (env);

	}			/* switch (op_type) */
    }
  else
    {				/* if (pt_expr->or_next == NULL) */
      /* term that consist of more than one predicates; do same as PT_OR */
      qo_expr_segs (env, pt_expr, &lhs_segs);
      QO_TERM_SET_FLAG (term, QO_TERM_OR_PRED);
    }				/* if (pt_expr->or_next == NULL) */

  inst_num = pt_has_inst_num (parser, pt_expr);
  if (inst_num)
    {
      /* A term with a row number is evaluated on the joined row, once the row has its number, whatever columns it reads:
       * it belongs to no node, so that no scan, key range, key filter or join edge takes it. Its segments stay, so that
       * the plans below carry its columns up to there (qo_compute_projected_segs ()). */
      lhs_indexable = rhs_indexable = false;
      merge_applies = false;
    }
  else
    {
      /* get nodes from segments */
      qo_seg_nodes (env, &lhs_segs, &lhs_nodes);
      qo_seg_nodes (env, &rhs_segs, &rhs_nodes);
    }

  /* do LHS and RHS of the term belong to the different node? */
  if (!bitset_intersects (&lhs_nodes, &rhs_nodes))
    {
      i = 0;			/* idx of term->index_seg[] array; it shall be 0 or 1 */

      /* There terms look like they might be candidates for implementation via indexes. Make sure that they really are
       * candidates. IMPORTANT: this is not the final say, since we don't know at this point whether indexes actually
       * exist or not. We won't know that until a later phase (qo_discover_indexes()). Right now we're just determining
       * whether these terms qualify structurally.
       */

      /* examine if LHS is indexable or not? */

      /* is LHS a type of name(attribute) of local database */
      if (lhs_indexable)
	{
	  if (is_local_name (env, lhs_expr))
	    {
	      if (lhs_expr->type_enum == PT_TYPE_ENUMERATION)
		{
		  /* lhs is indexable only if this is an equality comparison */
		  op_type = pt_expr->info.expr.op;
		  switch (op_type)
		    {
		    case PT_EQ:
		    case PT_IS_IN:
		    case PT_EQ_SOME:
		    case PT_NULLSAFE_EQ:
		      break;
		    case PT_RANGE:
		      if (!QO_TERM_IS_FLAGED (term, QO_TERM_EQUAL_OP))
			{
			  lhs_indexable = false;
			}
		      break;
		    default:
		      lhs_indexable = false;
		      break;
		    }
		}
	      else
		{
		  lhs_indexable = true;
		}
	    }
	  else if (pt_is_multi_col_term (lhs_expr) && lhs_expr->flag.is_paren)
	    {
	      /* multi column case (attr,attr,...) is indexable for RANGE operation */
	      func_arg = lhs_expr->info.function.arg_list;
	      op_type = pt_expr->info.expr.op;

	      switch (op_type)
		{
		case PT_RANGE:
		  if (!QO_TERM_IS_FLAGED (term, QO_TERM_EQUAL_OP))
		    {
		      lhs_indexable = false;
		    }
		  break;
		default:
		  lhs_indexable = false;
		  break;
		}

	      if (lhs_indexable)
		{
		  segs = 0;
		  bool is_find_local_name = false;
		  for ( /* none */ ; func_arg; func_arg = func_arg->next)
		    {
		      if (is_local_name (env, func_arg))
			{
			  if (pt_is_function_index_expr (parser, func_arg, false)
			      && !pt_is_function_index_expression (func_arg))
			    {
			      /* check if expr can be function index expr && expr is function index expr */
			      lhs_indexable = false;
			      break;
			    }
			  is_find_local_name = true;
			}
		      else if (pt_is_const (func_arg))
			{
			  /* multi_col_term having constant value can be indexable */
			  QO_TERM_SET_FLAG (term, QO_TERM_MULTI_COLL_CONST);
			}
		      else
			{
			  lhs_indexable = false;
			  break;
			}
		      segs++;
		    }
		  if (!is_find_local_name || segs <= 1)
		    {
		      lhs_indexable = false;
		    }
		}
	      if (lhs_indexable)
		{
		  QO_TERM_SET_FLAG (term, QO_TERM_MULTI_COLL_PRED);
		  QO_TERM_SET_FLAG (term, QO_TERM_RANGELIST);
		  QO_TERM_MULTI_COL_CNT (term) = segs;
		  QO_TERM_MULTI_COL_SEGS (term) = (int *) malloc (sizeof (int) * segs);

		  /* set multi col segs e.g.) (b,a,c) in .. multi_col_segs[0] = b's segnum, [1] = a .. */
		  func_arg = lhs_expr->info.function.arg_list;
		  for (j = 0; func_arg; func_arg = func_arg->next)
		    {
		      bitset_init (&multi_col_segs, env);
		      qo_expr_segs (env, func_arg, &multi_col_segs);
		      term->multi_col_segs[j++] = bitset_first_member (&multi_col_segs);
		    }
		}
	    }
	  else
	    {
	      lhs_indexable = false;
	    }
	}
      if (lhs_indexable
	  && (pt_is_function_index_expr (parser, lhs_expr, false)
	      || (pt_is_expr_node (lhs_expr) && lhs_expr->info.expr.op == PT_PRIOR
		  && pt_is_function_index_expr (parser, lhs_expr->info.expr.arg1, false))))
	{
	  /* we should be dealing with a function indexable expression, so we must check if a segment has been
	   * associated with it
	   */
	  n = bitset_first_member (&lhs_segs);
	  if ((n == -1) || (QO_SEG_FUNC_INDEX (QO_ENV_SEG (env, n)) == false))
	    {
	      lhs_indexable = false;
	    }
	}
      if (lhs_indexable && rhs_expr->next == NULL)
	{

	  if (op_type == PT_IS_IN || op_type == PT_EQ_SOME)
	    {
	      /* We have to be careful with this case because "i IN (SELECT ...)" has a special meaning: in this case
	       * the select is treated as UNBOX_AS_TABLE instead of the usual UNBOX_AS_VALUE, and we can't use an index
	       * even if we want to (because of an XASL deficiency).Because pt_is_pseudo_const() wants to believe that
	       * subqueries are pseudo-constants, we have to check for that condition outside of pt_is_pseudo_const().
	       */
	      switch (rhs_expr->node_type)
		{
		case PT_SELECT:
		case PT_UNION:
		case PT_DIFFERENCE:
		case PT_INTERSECTION:
		  lhs_indexable = false;
		  break;
		case PT_NAME:
		  if (rhs_expr->info.name.meta_class != PT_PARAMETER && pt_is_set_type (rhs_expr))
		    {
		      lhs_indexable = false;
		    }
		  break;
		case PT_DOT_:
		  if (pt_is_set_type (rhs_expr))
		    {
		      lhs_indexable = false;
		    }
		  break;
		case PT_VALUE:
		  if (op_type == PT_EQ_SOME && rhs_expr->info.value.db_value_is_initialized
		      && db_value_type_is_collection (&(rhs_expr->info.value.db_value)))
		    {
		      /* if we have the = some{} operator check its size */
		      DB_COLLECTION *db_collectionp = db_get_collection (&(rhs_expr->info.value.db_value));

		      if (db_col_size (db_collectionp) == 0)
			{
			  lhs_indexable = false;
			}
		    }
		  lhs_indexable = lhs_indexable && pt_is_pseudo_const (rhs_expr);
		  break;
		default:
		  {
		    /* pt_to_list_key builds the key list at plan time, but a host variable or a session variable
		     * gets its value only at execution, and one plan serves every value */
		    PT_NODE *set_arg = rhs_expr;

		    while (PT_IS_EXPR_NODE_WITH_OPERATOR (set_arg, PT_CAST))
		      {
			set_arg = set_arg->info.expr.arg1;
		      }
		    lhs_indexable = lhs_indexable && pt_is_pseudo_const (rhs_expr) && !PT_IS_HOSTVAR (set_arg)
		      && !PT_IS_EXPR_NODE_WITH_OPERATOR (set_arg, PT_EVALUATE_VARIABLE);
		  }
		}
	    }
	  else
	    {
	      /* is LHS attribute and is RHS constant value ? */
	      lhs_indexable = lhs_indexable && pt_is_pseudo_const (rhs_expr);
	    }
	}

      /* check LHS and RHS for collations that invalidate the term's use in a key range/filter; if one of the expr
       * sides contains such a collation then the whole term is not indexable */
      if (lhs_indexable || rhs_indexable)
	{
	  int has_nis_coll = 0;

	  (void) parser_walk_tree (parser, lhs_expr, pt_has_non_idx_sarg_coll_pre, &has_nis_coll, NULL, NULL);
	  (void) parser_walk_tree (parser, rhs_expr, pt_has_non_idx_sarg_coll_pre, &has_nis_coll, NULL, NULL);

	  if (has_nis_coll)
	    {
	      QO_TERM_SET_FLAG (term, QO_TERM_NON_IDX_SARG_COLL);
	      lhs_indexable = false;
	      rhs_indexable = false;
	    }
	}

      if (lhs_indexable)
	{
	  n = bitset_first_member (&lhs_segs);
	  if (n != -1)
	    {
	      /* record in the term that it has indexable segment as LHS */
	      term->index_seg[i++] = QO_ENV_SEG (env, n);
	    }
	}

      /* examine if LHS is indexable or not? */
      if (rhs_indexable)
	{
	  if (is_local_name (env, rhs_expr) && pt_is_pseudo_const (lhs_expr))
	    {
	      /* is RHS attribute and is LHS constant value ? */
	      if (rhs_expr->type_enum == PT_TYPE_ENUMERATION)
		{
		  /* lhs is indexable only if this is an equality comparison */
		  op_type = pt_expr->info.expr.op;
		  switch (op_type)
		    {
		    case PT_EQ:
		    case PT_IS_IN:
		    case PT_EQ_SOME:
		    case PT_NULLSAFE_EQ:
		      break;
		    case PT_RANGE:
		      if (!QO_TERM_IS_FLAGED (term, QO_TERM_EQUAL_OP))
			{
			  rhs_indexable = false;
			}
		      break;
		    default:
		      rhs_indexable = false;
		      break;
		    }
		}
	      else
		{
		  rhs_indexable = true;
		}
	    }
	  else
	    {
	      rhs_indexable = false;
	    }
	}
      if (rhs_indexable
	  && (pt_is_function_index_expr (term->env->parser, rhs_expr, false)
	      || (pt_is_expr_node (rhs_expr) && rhs_expr->info.expr.op == PT_PRIOR
		  && pt_is_function_index_expr (term->env->parser, rhs_expr->info.expr.arg1, false))))
	{
	  /* we should be dealing with a function indexable expression, so we must check if a segment has been
	   * associated with it
	   */
	  n = bitset_first_member (&rhs_segs);
	  if ((n == -1) || (QO_SEG_FUNC_INDEX (QO_ENV_SEG (env, n)) == false))
	    {
	      rhs_indexable = false;
	    }
	}
      if (rhs_indexable)
	{
	  if (!lhs_indexable)
	    {
	      op_type = pt_converse_op (op_type);
	      if (op_type != 0)
		{
		  /* converse 'const op attr' to 'attr op const' */
		  PT_NODE *tmp;

		  tmp = pt_expr->info.expr.arg2;
		  pt_expr->info.expr.arg2 = pt_expr->info.expr.arg1;
		  pt_expr->info.expr.arg1 = tmp;
		  pt_expr->info.expr.op = op_type;
		}
	      else
		{
		  /* must be impossible error. check pt_converse_op() */
		  QO_ABORT (env);
		}
	    }

	  n = bitset_first_member (&rhs_segs);
	  if (n != -1)
	    {
	      /* record in the term that it has indexable segment as RHS */
	      term->index_seg[i++] = QO_ENV_SEG (env, n);
	    }
	}			/* if (rhs_indexable) */


      QO_TERM_CAN_USE_INDEX (term) = i;	/* cardinality of term->index_seg[] array */

    }
  else
    {				/* if (!bitset_intersects(&lhs_nodes, &rhs_nodes)) */

      merge_applies = false;
      QO_TERM_CAN_USE_INDEX (term) = 0;

    }				/* if (!bitset_intersects(&lhs_nodes, &rhs_nodes)) */


  /* fill in segment and node information of QO_TERM structure */
  bitset_assign (&(QO_TERM_SEGS (term)), &lhs_segs);
  bitset_union (&(QO_TERM_SEGS (term)), &rhs_segs);
  bitset_assign (&(QO_TERM_NODES (term)), &lhs_nodes);
  bitset_union (&(QO_TERM_NODES (term)), &rhs_nodes);

  /* number of nodes with which this term associated */
  n = bitset_cardinality (&(QO_TERM_NODES (term)));
  /* determine the class of the term */
  if (term_type != PREDICATE_TERM)
    {
      QO_ASSERT (env, n >= 2);

      QO_TERM_CLASS (term) = QO_TC_PATH;

      if (n == 2)
	{
	  /* i.e., it's a path term... In this case, it's imperative that we get the head and tail nodes and segs
	   * right. Fortunately, in this particular case we can rely on the compiler to produce the term in a
	   * consistent way, with the head on the lhs and the tail on the rhs.
	   */
	  head_node = QO_ENV_NODE (env, bitset_first_member (&lhs_nodes));
	  tail_node = QO_ENV_NODE (env, bitset_first_member (&rhs_nodes));

	  QO_ASSERT (env, QO_NODE_IDX (head_node) < QO_NODE_IDX (tail_node));
	}
    }
  else if (n == 0)
    {
      QO_TERM_CLASS (term) = inst_num ? QO_TC_TOTALLY_AFTER_JOIN : QO_TC_OTHER;
    }
  else if (n == 1)
    {
      QO_TERM_CLASS (term) = QO_TC_SARG;

      /* QO_NODE to which this sarg term belongs */
      head_node = QO_ENV_NODE (env, bitset_iterate (&(QO_TERM_NODES (term)), &iter));
    }
  else if (n == 2)
    {
      QO_TERM_CLASS (term) = QO_TC_JOIN;

      /* Although it may be tempting to say that the head node is the first member of the lhs_nodes and the tail node
       * is the first member of the rhs_nodes, that's not always true. For example, a term like "x.a + y.b < 100" can
       * get in here, and then *both* head and tail are in lhs_nodes. If you get down into the code guarded by
       * 'merge_applies' you can safely make more stringent assumptions, but not before then.
       */

      head_node = QO_ENV_NODE (env, bitset_iterate (&(QO_TERM_NODES (term)), &iter));
      tail_node = QO_ENV_NODE (env, bitset_next_member (&iter));

      if (QO_NODE_IDX (head_node) > QO_NODE_IDX (tail_node))
	{
	  QO_NODE *swap_node = NULL;

	  swap_node = head_node;
	  head_node = tail_node;
	  tail_node = swap_node;
	}
      QO_ASSERT (env, QO_NODE_IDX (head_node) < QO_NODE_IDX (tail_node));
      QO_ASSERT (env, QO_NODE_IDX (tail_node) > 0);

      if (QO_TERM_IS_FLAGED (term, QO_TERM_MULTI_COLL_PRED))
	{
	  /*+ multi col term is only indexable for TC_SARG */
	  QO_TERM_CAN_USE_INDEX (term) = 0;
	}
    }
  else
    {				/* n >= 3 */
      QO_TERM_CLASS (term) = QO_TC_OTHER;

      if (QO_TERM_IS_FLAGED (term, QO_TERM_MULTI_COLL_PRED))
	{
	  /*+ multi col term is only indexable for TC_SARG */
	  QO_TERM_CAN_USE_INDEX (term) = 0;
	}
    }

  if (n == 2)
    {
      QO_ASSERT (env, QO_TERM_CLASS (term) == QO_TC_PATH || QO_TERM_CLASS (term) == QO_TC_JOIN);

      /* This is a pretty weak test; it only looks for equality comparisons. */
      merge_applies &= expr_is_mergable (pt_expr);

      /* check for dependent edge. do not join with it */
      if (BITSET_MEMBER (QO_NODE_DEP_SET (head_node), QO_NODE_IDX (tail_node))
	  || BITSET_MEMBER (QO_NODE_DEP_SET (tail_node), QO_NODE_IDX (head_node)))
	{
	  QO_TERM_CLASS (term) = QO_TC_OTHER;

	  merge_applies = false;
	}

      /* And there had better be something on both sides of the comparison too. You don't want to be misled by
       * something like "x.a + y.b = 100" because that's definitely not mergeable right now. Perhaps if we rewrote it
       * like "x.a = 100 - y.b" but that seems to be stretching things a little bit.
       */
      merge_applies = merge_applies && (!bitset_is_empty (&lhs_segs) && !bitset_is_empty (&rhs_segs));

      if (merge_applies || QO_TERM_CLASS (term) == QO_TC_PATH)
	{
	  head_seg = QO_ENV_SEG (env, bitset_iterate (&(QO_TERM_SEGS (term)), &iter));
	  for (t = bitset_iterate (&(QO_TERM_SEGS (term)), &iter); t != -1; t = bitset_next_member (&iter))
	    {
	      tail_seg = QO_ENV_SEG (env, t);
	      if (QO_NODE_IDX (QO_SEG_HEAD (tail_seg)) != QO_NODE_IDX (QO_SEG_HEAD (head_seg)))
		{
		  break;	/* found tail */
		}
	    }

	  /* Now make sure that the head and tail segs correspond to the proper nodes. */
	  if (QO_SEG_HEAD (head_seg) != head_node)
	    {
	      QO_SEGMENT *swap_seg = NULL;

	      swap_seg = head_seg;
	      head_seg = tail_seg;
	      tail_seg = swap_seg;
	    }

	  QO_ASSERT (env, QO_SEG_HEAD (head_seg) == head_node);
	  QO_ASSERT (env, QO_SEG_HEAD (tail_seg) == tail_node);

	  /* These are really only interesting for path terms, but it doesn't hurt to set them for others too. */
	  QO_TERM_SEG (term) = head_seg;
	  QO_TERM_OID_SEG (term) = tail_seg;

	  /* The term might be a merge term (i.e., it uses '=' as the operator), but the expressions might not be
	   * simple attribute references, and we mustn't try to establish equivalence classes in that case. Nor may we
	   * when a third column equal to one side could still differ from the other side.
	   */
	  if (qo_is_equi_join_term (term) && qo_is_transitive_equality (pt_expr)
	      && !QO_NODE_IS_SEMI_ANTI_JOIN (head_node) && !QO_NODE_IS_SEMI_ANTI_JOIN (tail_node))
	    {
	      qo_equivalence (head_seg, tail_seg);
	      QO_TERM_NOMINAL_SEG (term) = head_seg;
	    }
	}

      if (merge_applies)
	{
	  QO_TERM_SET_FLAG (term, QO_TERM_MERGEABLE_EDGE);
	}

      /* Now make sure that the two (node) ends of the join get cached in the term structure. */
      QO_TERM_HEAD (term) = head_node;
      QO_TERM_TAIL (term) = tail_node;

      QO_ASSERT (env, QO_NODE_IDX (QO_TERM_HEAD (term)) < QO_NODE_IDX (QO_TERM_TAIL (term)));
    }

  if (n == 1)
    {
      QO_ASSERT (env, QO_TERM_CLASS (term) == QO_TC_SARG);
    }

  /* classify TC_JOIN term for outer join and determine its join type */
  if (QO_TERM_CLASS (term) == QO_TC_JOIN)
    {
      QO_ASSERT (env, QO_NODE_IDX (head_node) < QO_NODE_IDX (tail_node));

      /* inner join until proven otherwise */
      QO_TERM_JOIN_TYPE (term) = JOIN_INNER;

      /* check iff explicit join term */
      if (QO_ON_COND_TERM (term))
	{
	  QO_NODE *on_node;

	  on_node = QO_ENV_NODE (env, QO_TERM_LOCATION (term));
	  QO_ASSERT (env, on_node != NULL);
	  QO_ASSERT (env, QO_NODE_IDX (on_node) > 0);
	  QO_ASSERT (env, QO_NODE_LOCATION (on_node) > 0);

	  QO_ASSERT (env, QO_TERM_LOCATION (term) == QO_NODE_LOCATION (on_node));

	  if (QO_NODE_IDX (tail_node) == QO_NODE_IDX (on_node))
	    {
	      QO_ASSERT (env, QO_NODE_LOCATION (head_node) < QO_NODE_LOCATION (tail_node));
	      QO_ASSERT (env, QO_NODE_LOCATION (tail_node) > 0);

	      if (QO_NODE_PT_JOIN_TYPE (on_node) == PT_JOIN_LEFT_OUTER)
		{
		  QO_TERM_JOIN_TYPE (term) = JOIN_LEFT;
		  QO_ADD_OUTER_DEP_SET (on_node, head_node);
		}
	      else if (QO_NODE_PT_JOIN_TYPE (on_node) == PT_JOIN_RIGHT_OUTER)
		{
		  QO_TERM_JOIN_TYPE (term) = JOIN_RIGHT;
		  QO_ADD_OUTER_DEP_SET (on_node, head_node);
		}
	      else if (QO_NODE_PT_JOIN_TYPE (on_node) == PT_JOIN_FULL_OUTER)
		{		/* not used */
		  QO_TERM_JOIN_TYPE (term) = JOIN_OUTER;
		}
	      else if (QO_NODE_PT_JOIN_TYPE (on_node) == PT_JOIN_INNER)
		{
		  QO_TERM_JOIN_TYPE (term) = JOIN_INNER;
		}
	      else if (QO_NODE_PT_JOIN_TYPE (on_node) == PT_JOIN_SEMI || QO_NODE_PT_JOIN_TYPE (on_node) == PT_JOIN_ANTI)
		{
		  QO_TERM_JOIN_TYPE (term) = JOIN_INNER;
		  QO_ADD_SEMI_ANTI_DEP_SET (on_node, head_node);
		}
	    }
	  else
	    {
	      /* is not valid explicit join term */
	      QO_TERM_CLASS (term) = QO_TC_OTHER;

	      QO_TERM_JOIN_TYPE (term) = NO_JOIN;

	      /* keep out from m-join edge */
	      QO_TERM_CLEAR_FLAG (term, QO_TERM_MERGEABLE_EDGE);
	    }
	}
    }

  /* a node an ON-clause predicate reads must be joined before the node that owns the ON clause, or the predicate
   * cannot be evaluated there. Outside the class dispatch above so QO_TC_SARG and QO_TC_OTHER are covered too */
  if (QO_ON_COND_TERM (term))
    {
      int location = QO_TERM_LOCATION (term);
      QO_NODE *on_node;

      QO_ASSERT (env, location < env->nnodes);

      on_node = QO_ENV_NODE (env, location);
      QO_ASSERT (env, QO_NODE_LOCATION (on_node) == location);

      if (QO_NODE_IS_OUTER_JOIN (on_node) || QO_NODE_IS_SEMI_ANTI_JOIN (on_node))
	{
	  for (t = bitset_iterate (&(QO_TERM_NODES (term)), &iter); t != -1; t = bitset_next_member (&iter))
	    {
	      if (t != location)
		{
		  if (QO_NODE_IS_OUTER_JOIN (on_node))
		    {
		      QO_ASSERT (env, t < location);
		      QO_ADD_OUTER_DEP_SET (on_node, QO_ENV_NODE (env, t));
		    }
		  else
		    {
		      /* relaxed for a SEMI node read with the duplicates removed (qo_node_can_be_placed ()) */
		      QO_ADD_SEMI_ANTI_DEP_SET (on_node, QO_ENV_NODE (env, t));
		    }
		}
	    }
	}
    }

wrapup:

  /* A negative selectivity means that the cardinality of the result depends only on the cardinality of the head, not
   * on the product of the cardinalities of the head and the tail as in the usual case.
   */
  switch (term_type)
    {
    case PT_PATH_INNER:
      QO_TERM_JOIN_TYPE (term) = JOIN_INNER;
      if (QO_NODE_NCARD (QO_TERM_TAIL (term)) == 0)
	{
	  QO_TERM_SELECTIVITY (term) = 0.0;
	}
      else
	{
	  QO_TERM_SELECTIVITY (term) = 1.0 / QO_NODE_NCARD (QO_TERM_TAIL (term));
	}
      break;

    case PT_PATH_OUTER:
      {
	QO_TERM *t_term;
	QO_NODE *t_node;

	/* Traverse previously generated terms */
	for (t = 0; t < env->nterms - 1; t++)
	  {

	    t_term = QO_ENV_TERM (env, t);

	    if (QO_TERM_CLASS (t_term) == QO_TC_PATH && QO_TERM_JOIN_TYPE (t_term) == JOIN_LEFT)
	      {
		if (head_node == NULL)
		  {
		    break;
		  }

		if ((QO_NODE_IDX (QO_TERM_HEAD (t_term)) == QO_NODE_IDX (head_node))
		    || (QO_NODE_IDX (QO_TERM_TAIL (t_term)) == QO_NODE_IDX (head_node)))
		  {
		    /* found previously generated head_nodes's path-term */

		    /* get tail node */
		    t_node = QO_TERM_TAIL (t_term);

		    /* apply ordered dependency to the tail node */
		    QO_ADD_OUTER_DEP_SET (tail_node, t_node);
		  }
	      }
	  }
      }
      [[fallthrough]];
    case PT_PATH_OUTER_WEASEL:
      /* These can't be implemented with index scans regardless because an index scan won't properly implement the
       * left-outer semantics of the path...
       */
      QO_TERM_JOIN_TYPE (term) = JOIN_LEFT;
      QO_TERM_SELECTIVITY (term) = -1.0;
      QO_TERM_CAN_USE_INDEX (term) = 0;

      /* For term_type is PT_PATH_OUTER_WEASEL, order dependency is needed. i.e. it's a path term. */
      if (term_type == PT_PATH_OUTER_WEASEL && head_node != NULL && tail_node != NULL)
	{
	  assert (QO_TERM_CLASS (term) == QO_TC_PATH);

	  QO_ADD_OUTER_DEP_SET (tail_node, head_node);
	}
      break;

    case PREDICATE_TERM:
      env->sel_hist_used = false;
      env->sel_hist_fallback = false;
      QO_TERM_SELECTIVITY (term) = qo_expr_selectivity (env, pt_expr);
      if (env->sel_hist_used && !env->sel_hist_fallback)
	{
	  QO_TERM_SET_FLAG (term, QO_TERM_SEL_FROM_HISTOGRAM);
	}
      break;

    default:
      QO_TERM_JOIN_TYPE (term) = JOIN_INNER;
      QO_TERM_SELECTIVITY (term) = -1.0;
      break;
    }				/* switch (term_type) */

  /* an OR-derived implied duplicate earns its keep only when it rejects most rows: when it does
   * not, keep it out of key ranges/filters as well -- an index scan repeated per outer row over
   * most of the index costs more than it saves, and an implied duplicate must never steer the
   * plan by itself (make_pred_from_plan () applies the same bound to the data filter it may
   * remain as) */
  if (QO_TERM_IS_FLAGED (term, QO_TERM_OR_DERIVED) && QO_TERM_SELECTIVITY (term) > 0.5)
    {
      QO_TERM_SET_FLAG (term, QO_TERM_NON_IDX_SARG_COLL);
      QO_TERM_CAN_USE_INDEX (term) = 0;
    }

  bitset_delset (&lhs_segs);
  bitset_delset (&rhs_segs);
  bitset_delset (&lhs_nodes);
  bitset_delset (&rhs_nodes);
  bitset_delset (&multi_col_segs);
}

/*
 * qo_expr_segs () -  Returns a bitset encoding all of the join graph segments
 *		      used in the pt_expr
 *   return: BITSET
 *   env(in):
 *   pt_expr(in): pointer to a conjunct
 *   result(out): BITSET of join segments (OUTPUT PARAMETER)
 */
void
qo_expr_segs (QO_ENV * env, PT_NODE * pt_expr, BITSET * result)
{
  QO_DETACHED_LINK link;

  if (pt_expr == NULL)
    {
      er_set (ER_WARNING_SEVERITY, ARG_FILE_LINE, ER_FAILED_ASSERTION, 1, "pt_expr != NULL");
      return;
    }

  /* remember the next link and then break it */
  qo_detach_link (env, &link, &pt_expr->next);

  /* use env to get the bitset to the walk functions */
  QO_ENV_TMP_BITSET (env) = result;

  (void) parser_walk_tree (env->parser, pt_expr, set_seg_expr, &env, pt_continue_walk, NULL);

  /* recover the next link */
  qo_reattach_link (env, &link);

  /* reset the temp pointer so we don't have a dangler */
  QO_ENV_TMP_BITSET (env) = NULL;
}

/*
 * set_seg_expr () -
 *   return: PT_NODE *
 *   parser(in): parser environment
 *   tree(in): tree to walk
 *   arg(in):
 *   continue_walk(in):
 *
 * Note: This walk "pre" function will set a bit in the bitset for
 *      each segment associated with the PT_NAME node.
 */
static PT_NODE *
set_seg_expr (PARSER_CONTEXT * parser, PT_NODE * tree, void *arg, int *continue_walk)
{
  QO_ENV *env = *(QO_ENV **) arg;

  *continue_walk = PT_CONTINUE_WALK;

  /*
   * Make sure we check all subqueries for embedded references.  This
   * stuff really ought to all be done in one pass.
   */
  switch (tree->node_type)
    {
    case PT_SPEC:
      (void) parser_walk_tree (parser, tree->info.spec.derived_table, set_seg_expr, arg, pt_continue_walk, NULL);
      /* the ON of a SEMI / ANTI JOIN that unnesting a subquery made can read an enclosing query */
      (void) parser_walk_tree (parser, tree->info.spec.on_cond, set_seg_expr, arg, pt_continue_walk, NULL);
      *continue_walk = PT_LIST_WALK;
      break;

    case PT_NAME:
      (void) set_seg_node (tree, env, QO_ENV_TMP_BITSET (env));
      *continue_walk = PT_LIST_WALK;
      break;

    case PT_DOT_:
      (void) set_seg_node (tree->info.dot.arg2, env, QO_ENV_TMP_BITSET (env));
      *continue_walk = PT_LIST_WALK;
      break;

    case PT_EXPR:
      if (tree->info.expr.op == PT_SYS_CONNECT_BY_PATH || tree->info.expr.op == PT_CONNECT_BY_ROOT
	  || tree->info.expr.op == PT_PRIOR)
	{
	  *continue_walk = PT_STOP_WALK;
	}
      if (pt_is_function_index_expr (parser, tree, false))
	{
	  int count_bits = bitset_cardinality (QO_ENV_TMP_BITSET (env));
	  (void) set_seg_node (tree, env, QO_ENV_TMP_BITSET (env));
	  if (bitset_cardinality (QO_ENV_TMP_BITSET (env)) - count_bits > 0)
	    {
	      *continue_walk = PT_LIST_WALK;
	    }
	}
      break;

    case PT_JSON_TABLE:
      (void) parser_walk_tree (parser, tree->info.json_table_info.expr, set_seg_expr, arg, pt_continue_walk, NULL);
      *continue_walk = PT_LIST_WALK;
      break;

    case PT_DBLINK_TABLE:
    case PT_DBLINK_TABLE_DML:
      *continue_walk = PT_LIST_WALK;
      break;

    default:
      break;
    }

  return tree;			/* don't alter tree structure */
}

/*
 * set_seg_node () -
 *   return: nothing
 *   attr(in): attribute to set the seg for
 *   env(in): optimizer environment
 *   bitset(in): bitset in which to set the bit for the segment
 */
static void
set_seg_node (PT_NODE * attr, QO_ENV * env, BITSET * bitset)
{
  QO_NODE *node;
  QO_SEGMENT *seg;
  PT_NODE *entity;

  node = lookup_node (attr, env, &entity);

  /* node will be null if this attr resolves to an enclosing scope */
  if (node != NULL && (seg = lookup_seg (node, attr, env)) != NULL)
    {
      /*
       * lookup_seg() really shouldn't ever fail here, but it used to
       * for shared variables, and it doesn't really hurt anyone just
       * to ignore failures here.
       */
      if (attr->node_type == PT_NAME)
	{
	  qo_seg_load_histogram (env, seg);
	  attr->info.name.histogram = seg->pt_node->info.name.histogram;
	  attr->info.name.null_frequency = seg->pt_node->info.name.null_frequency;
	}
      bitset_add (bitset, QO_SEG_IDX (seg));
    }

}

/*
 * expr_is_mergable () - Test if the pt_expr is an equi-join conjunct
 *   return: bool
 *   pt_expr(in):
 */
static bool
expr_is_mergable (PT_NODE * pt_expr)
{
  if (pt_expr->or_next == NULL)
    {				/* keep out OR conjunct */
      if (!pt_is_query (pt_expr->info.expr.arg1) && !pt_is_query (pt_expr->info.expr.arg2))
	{
	  if (pt_expr->info.expr.op == PT_EQ)
	    {
	      return true;
	    }
	  else if (pt_expr->info.expr.op == PT_RANGE)
	    {
	      PT_NODE *between_and;

	      between_and = pt_expr->info.expr.arg2;
	      if (between_and->or_next == NULL	/* has only one range */
		  && between_and->info.expr.op == PT_BETWEEN_EQ_NA)
		{
		  return true;
		}
	    }
	}
    }

  return false;
}

/*
 * qo_is_transitive_equality () - can the two columns of an equi-join term share an equivalence class?
 *   return: bool
 *   pt_expr(in): expression of a term that passes qo_is_equi_join_term ()
 *
 * Behavior:
 *   - True only when a third column equal to one side is also equal to the other side: a = b and b = c imply a = c.
 *
 * Reason:
 *   - Each pair of types converts its values its own way to compare them: with DOUBLE 0.1 = NUMERIC 0.1 and
 *     NUMERIC 0.1 = FLOAT 0.1, DOUBLE 0.1 = FLOAT 0.1 is false.
 *   - The accepted pairs split the types into groups that share no type, so judging each term alone keeps every
 *     equivalence class within one value space.
 *
 * Steps:
 *   Step 1: integers and NUMERIC share a class.
 *   Step 2: other columns of different types do not.
 *   Step 3: strings of the same type share a class only with the same collation.
 *   Step 4: other columns of the same type share a class, except collections, JSON and PT_TYPE_MAYBE.
 */
static bool
qo_is_transitive_equality (PT_NODE * pt_expr)
{
  PT_NODE *lhs = pt_expr->info.expr.arg1;
  PT_NODE *rhs = pt_eq_right_part (pt_expr);

  /* Step 1: an integer converts to NUMERIC without loss, and NUMERIC values compare exactly */
  if ((PT_IS_DISCRETE_NUMBER_TYPE (lhs->type_enum) || lhs->type_enum == PT_TYPE_NUMERIC)
      && (PT_IS_DISCRETE_NUMBER_TYPE (rhs->type_enum) || rhs->type_enum == PT_TYPE_NUMERIC))
    {
      return true;
    }

  /* Step 2: different types */
  if (lhs->type_enum != rhs->type_enum)
    {
      return false;
    }

  /* Step 3: strings */
  if (PT_IS_CHAR_STRING_TYPE (lhs->type_enum))
    {
      return (lhs->data_type != NULL && rhs->data_type != NULL
	      && lhs->data_type->info.data_type.collation_id == rhs->data_type->info.data_type.collation_id);
    }

  /* Step 4: the values of these types can differ in type themselves, and each pair of them converts its own way: the
   * JSON strings "1" and "1.0" both equal the JSON number 1 */
  return !(PT_IS_COLLECTION_TYPE (lhs->type_enum) || lhs->type_enum == PT_TYPE_JSON || lhs->type_enum == PT_TYPE_MAYBE);
}

/*
 * qo_is_equi_join_term () - Test if the term is an equi-join conjunct whose
 *			  left and right sides are simple attribute references
 *   return: bool
 *   term(in):
 */
bool
qo_is_equi_join_term (QO_TERM * term)
{
  PT_NODE *pt_expr;
  PT_NODE *rhs_expr;

  if (QO_TERM_IS_FLAGED (term, QO_TERM_SINGLE_PRED) && QO_TERM_IS_FLAGED (term, QO_TERM_EQUAL_OP))
    {
      if (QO_TERM_IS_FLAGED (term, QO_TERM_RANGELIST))
	{
	  /* keep out OR conjunct */
	  return false;
	}

      pt_expr = QO_TERM_PT_EXPR (term);
      if (pt_is_attr (pt_expr->info.expr.arg1))
	{
	  rhs_expr = pt_eq_right_part (pt_expr);

	  return pt_is_attr (rhs_expr);
	}
    }

  return false;
}

/*
 * qo_multi_node_key_node () - the node whose index a condition over three or more nodes gives a key range
 *   return: that node, or NULL
 *   term(in): a QO_TC_OTHER or QO_TC_DURING_JOIN term
 *
 * Note: the term compares a column of one node with values of the other nodes, e.g. u.id = p.a OR u.id = c.b.
 *       It is a key range of that node's index once the other nodes are joined (CBRD-28841). A QO_TC_OTHER term
 *       of the ON clause of an outer, semi or anti join node is left out: it is no inner join condition.
 */
QO_NODE *
qo_multi_node_key_node (QO_TERM * term)
{
  QO_ENV *env = QO_TERM_ENV (term);
  QO_NODE *on_node;

  if (QO_TERM_CAN_USE_INDEX (term) == 0 || bitset_cardinality (&(QO_TERM_NODES (term))) < 3)
    {
      return NULL;
    }

  if (QO_TERM_CLASS (term) == QO_TC_OTHER && QO_ON_COND_TERM (term))
    {
      on_node = QO_ENV_NODE (env, QO_TERM_LOCATION (term));
      if (QO_NODE_IS_OUTER_JOIN (on_node) || QO_NODE_IS_SEMI_ANTI_JOIN (on_node))
	{
	  return NULL;
	}
    }
  else if (QO_TERM_CLASS (term) != QO_TC_OTHER && QO_TERM_CLASS (term) != QO_TC_DURING_JOIN)
    {
      return NULL;
    }

  /* one side reads two or more nodes, so only the other side, a column of one node, is indexable */
  return QO_SEG_HEAD (term->index_seg[0]);
}

/*
 * is_dependent_table () - Returns true iff the tree represents a dependent
 *			   derived table for this query
 *   return: bool
 *   entity(in): entity spec for a from list entry
 */
static bool
is_dependent_table (PT_NODE * entity)
{
  if (entity->info.spec.derived_table == NULL)
    {
      return false;
    }

  /* this test is too pessimistic.  The argument must depend on a previous entity spec in the from list.
   * >>>> FIXME some day <<<<
   *
   * is this still a thing?
   */
  switch (entity->info.spec.derived_table_type)
    {
    case PT_IS_SET_EXPR:
    case PT_IS_CSELECT:
      return true;

    case PT_DERIVED_JSON_TABLE:
      return true;

    case PT_DERIVED_DBLINK_TABLE:
      return true;

    case PT_IS_SUBQUERY:
    default:
      // what else?
      return entity->info.spec.derived_table->info.query.correlation_level == 1;
    }
}

/*
 * get_term_subqueries () - walks the expression to see whether it contains any
 *			    correlated subqueries.  If so, it records the
 *			    identity of the containing term in the subquery
 *			    structure
 *   return:
 *   env(in): optimizer environment
 *   term(in):
 */
static void
get_term_subqueries (QO_ENV * env, QO_TERM * term)
{
  PT_NODE *pt_expr, *next;
  WALK_INFO info;

  if (QO_IS_DEP_TERM (term))
    {
      /*
       * This is a pseudo-term introduced to keep track of derived
       * table dependencies.  If the dependent derived table is based
       * on a subquery, we need to find that subquery and record it in
       * the pseudo-term.
       */
      pt_expr = QO_NODE_ENTITY_SPEC (QO_TERM_TAIL (term));
    }
  else
    {
      /*
       * This is a normal term, and we need to find all of the
       * correlated subqueries contained within it.
       */
      pt_expr = QO_TERM_PT_EXPR (term);
    }

  /*
   * This should only happen for dependent derived tables, either those
   * based on a set or when checking out QO_TC_DEP_JOIN terms
   * introduced for ddt's that depend on more than one thing.
   */
  if (pt_expr == NULL)
    {
      return;
    }

  next = pt_expr->next;
  pt_expr->next = NULL;

  info.env = env;
  info.term = term;

  (void) parser_walk_tree (QO_ENV_PARSER (env), pt_expr, check_subquery_pre, &info, pt_continue_walk, NULL);

  pt_expr->next = next;

}

/*
 * get_opcode_rank () -
 *   return:
 *   opcode(in):
 */
static int
get_opcode_rank (PT_OP_TYPE opcode)
{
  switch (opcode)
    {
      /* Group 1 -- light */
    case PT_COERCIBILITY:
      /* is always folded to constant : should not reach this code */
      assert (false);
    case PT_CHARSET:
    case PT_COLLATION:
    case PT_AND:
    case PT_OR:
    case PT_XOR:
    case PT_NOT:
    case PT_ASSIGN:

    case PT_IS_IN:
    case PT_IS_NOT_IN:
    case PT_BETWEEN:
    case PT_NOT_BETWEEN:

    case PT_EQ:
    case PT_EQ_SOME:
    case PT_NE_SOME:
    case PT_GE_SOME:
    case PT_GT_SOME:
    case PT_LT_SOME:
    case PT_LE_SOME:
    case PT_EQ_ALL:
    case PT_NE_ALL:
    case PT_GE_ALL:
    case PT_GT_ALL:
    case PT_LT_ALL:
    case PT_LE_ALL:

    case PT_NE:
    case PT_GE:
    case PT_GT:
    case PT_LT:
    case PT_LE:

    case PT_GT_INF:
    case PT_LT_INF:

    case PT_BIT_NOT:
    case PT_BIT_AND:
    case PT_BIT_OR:
    case PT_BIT_XOR:
    case PT_BITSHIFT_LEFT:
    case PT_BITSHIFT_RIGHT:
    case PT_DIV:
    case PT_MOD:

    case PT_NULLSAFE_EQ:

    case PT_PLUS:
    case PT_MINUS:
    case PT_TIMES:
    case PT_DIVIDE:
    case PT_UNARY_MINUS:

    case PT_EXISTS:

    case PT_BETWEEN_AND:
    case PT_BETWEEN_GE_LE:
    case PT_BETWEEN_GE_LT:
    case PT_BETWEEN_GT_LE:
    case PT_BETWEEN_GT_LT:

    case PT_BETWEEN_EQ_NA:
    case PT_BETWEEN_INF_LE:
    case PT_BETWEEN_INF_LT:
    case PT_BETWEEN_GE_INF:
    case PT_BETWEEN_GT_INF:

    case PT_RANGE:

    case PT_SYS_DATE:
    case PT_CURRENT_DATE:
    case PT_SYS_TIME:
    case PT_CURRENT_TIME:
    case PT_SYS_TIMESTAMP:
    case PT_CURRENT_TIMESTAMP:
    case PT_SYS_DATETIME:
    case PT_CURRENT_DATETIME:
    case PT_UTC_TIME:
    case PT_UTC_DATE:

    case PT_CURRENT_USER:
    case PT_LOCAL_TRANSACTION_ID:
    case PT_CURRENT_VALUE:
    case PT_NEXT_VALUE:

    case PT_INST_NUM:
    case PT_ROWNUM:
    case PT_ORDERBY_NUM:

    case PT_MODULUS:
    case PT_RAND:
    case PT_DRAND:
    case PT_RANDOM:
    case PT_DRANDOM:

    case PT_FLOOR:
    case PT_CEIL:
    case PT_SIGN:
    case PT_POWER:
    case PT_ROUND:
    case PT_LOG:
    case PT_EXP:
    case PT_SQRT:
    case PT_ABS:
    case PT_CHR:

    case PT_LEVEL:
    case PT_CONNECT_BY_ISLEAF:
    case PT_CONNECT_BY_ISCYCLE:

    case PT_IS_NULL:
    case PT_IS_NOT_NULL:
    case PT_IS:
    case PT_IS_NOT:

    case PT_ACOS:
    case PT_ASIN:
    case PT_ATAN:
    case PT_ATAN2:
    case PT_SIN:
    case PT_COS:
    case PT_TAN:
    case PT_COT:
    case PT_DEGREES:
    case PT_RADIANS:
    case PT_PI:
    case PT_LN:
    case PT_LOG2:
    case PT_LOG10:

    case PT_DATEF:
    case PT_TIMEF:
    case PT_TIME_FORMAT:
    case PT_TIMESTAMP:
    case PT_YEARF:
    case PT_MONTHF:
    case PT_DAYF:
    case PT_DAYOFMONTH:
    case PT_HOURF:
    case PT_MINUTEF:
    case PT_SECONDF:
    case PT_UNIX_TIMESTAMP:
    case PT_FROM_UNIXTIME:
    case PT_QUARTERF:
    case PT_WEEKDAY:
    case PT_DAYOFWEEK:
    case PT_DAYOFYEAR:
    case PT_TODAYS:
    case PT_FROMDAYS:
    case PT_TIMETOSEC:
    case PT_SECTOTIME:
    case PT_MAKEDATE:
    case PT_MAKETIME:
    case PT_ADDTIME:
    case PT_NEW_TIME:
    case PT_WEEKF:

    case PT_SCHEMA:
    case PT_DATABASE:
    case PT_VERSION:
    case PT_USER:
    case PT_ROW_COUNT:
    case PT_LAST_INSERT_ID:
    case PT_DEFAULTF:
    case PT_LIST_DBS:
    case PT_OID_OF_DUPLICATE_KEY:
    case PT_TYPEOF:
    case PT_EVALUATE_VARIABLE:
    case PT_DEFINE_VARIABLE:
    case PT_BIN:
    case PT_INET_ATON:
    case PT_INET_NTOA:
    case PT_FROM_TZ:
    case PT_DBTIMEZONE:
    case PT_SESSIONTIMEZONE:
    case PT_UTC_TIMESTAMP:
    case PT_SCHEMA_DEF:
      return RANK_EXPR_LIGHT;

      /* Group 2 -- medium */
    case PT_REPEAT:
    case PT_SPACE:
    case PT_SETEQ:
    case PT_SETNEQ:
    case PT_SUPERSETEQ:
    case PT_SUPERSET:
    case PT_SUBSET:
    case PT_SUBSETEQ:

    case PT_POSITION:
    case PT_FINDINSET:
    case PT_SUBSTRING:
    case PT_SUBSTRING_INDEX:
    case PT_OCTET_LENGTH:
    case PT_BIT_LENGTH:

    case PT_CHAR_LENGTH:
    case PT_LOWER:
    case PT_UPPER:
    case PT_HEX:
    case PT_ASCII:
    case PT_CONV:
    case PT_TRIM:

    case PT_LIKE_LOWER_BOUND:
    case PT_LIKE_UPPER_BOUND:
    case PT_LTRIM:
    case PT_RTRIM:
    case PT_LPAD:
    case PT_RPAD:
    case PT_REPLACE:
    case PT_TRANSLATE:

    case PT_STRCAT:
    case PT_TO_CHAR:
    case PT_TO_DATE:
    case PT_TO_NUMBER:
    case PT_TO_TIME:
    case PT_TO_TIMESTAMP:
    case PT_TO_DATETIME:

    case PT_TRUNC:
    case PT_INSTR:
    case PT_LEAST:
    case PT_GREATEST:
    case PT_ADD_MONTHS:
    case PT_LAST_DAY:
    case PT_MONTHS_BETWEEN:

    case PT_CASE:
    case PT_NULLIF:
    case PT_COALESCE:
    case PT_NVL:
    case PT_NVL2:
    case PT_DECODE:

    case PT_EXTRACT:
    case PT_LIKE_ESCAPE:
    case PT_CAST:

    case PT_PATH_EXPR_SET:

    case PT_IF:
    case PT_IFNULL:
    case PT_ISNULL:

    case PT_CONCAT:
    case PT_CONCAT_WS:
    case PT_FIELD:
    case PT_LEFT:
    case PT_RIGHT:
    case PT_LOCATE:
    case PT_MID:
    case PT_STRCMP:
    case PT_REVERSE:
    case PT_DISK_SIZE:

    case PT_BIT_COUNT:
    case PT_ADDDATE:
    case PT_DATE_ADD:
    case PT_SUBDATE:
    case PT_DATE_SUB:
    case PT_FORMAT:
    case PT_DATE_FORMAT:
    case PT_STR_TO_DATE:
    case PT_DATEDIFF:
    case PT_TIMEDIFF:
    case PT_TO_ENUMERATION_VALUE:
    case PT_TZ_OFFSET:
    case PT_INDEX_PREFIX:
    case PT_TO_DATETIME_TZ:
    case PT_TO_TIMESTAMP_TZ:
    case PT_CRC32:
    case PT_CONV_TZ:
    case PT_COLLECTION_TO_STRING:
      return RANK_EXPR_MEDIUM;

      /* Group 3 -- heavy */
    case PT_LIKE:
    case PT_NOT_LIKE:
    case PT_RLIKE:
    case PT_NOT_RLIKE:
    case PT_RLIKE_BINARY:
    case PT_NOT_RLIKE_BINARY:

    case PT_MD5:
    case PT_AES_ENCRYPT:
    case PT_AES_DECRYPT:
    case PT_SHA_ONE:
    case PT_SHA_TWO:
    case PT_ENCRYPT:
    case PT_DECRYPT:
    case PT_INDEX_CARDINALITY:
    case PT_ESTIMATED_TABLE_ROWS:
    case PT_ESTIMATED_AVG_ROW_LENGTH:
    case PT_ESTIMATED_DATA_LENGTH:
    case PT_ESTIMATED_DATA_FREE:
    case PT_CLASS_LAST_ANALYZED_BY_OID:
    case PT_CLASS_STATS_STRATEGY_BY_OID:
    case PT_SENSITIVITY_LABEL_GRADE_LEVEL:
    case PT_TO_BASE64:
    case PT_FROM_BASE64:
    case PT_SYS_GUID:
    case PT_UUID:
    case PT_SLEEP:

      return RANK_EXPR_HEAVY;
      /* special case operator */
    case PT_FUNCTION_HOLDER:
      /* should be solved at PT_EXPR */
      assert (false);
      return RANK_EXPR_MEDIUM;
      break;
    default:
      return RANK_EXPR_MEDIUM;
    }
}

/*
 * get_expr_fcode_rank () -
 *   return:
 *   fcode(in): function code
 *   Only the functions embedded in an expression (with PT_FUNCTION_HOLDER)
 *   should be added here.
 */
static int
get_expr_fcode_rank (FUNC_CODE fcode)
{
  switch (fcode)
    {
    case F_ELT:
      return RANK_EXPR_LIGHT;
    case F_JSON_ARRAY:
    case F_JSON_ARRAY_APPEND:
    case F_JSON_ARRAY_INSERT:
    case F_JSON_CONTAINS:
    case F_JSON_CONTAINS_PATH:
    case F_JSON_DEPTH:
    case F_JSON_EXTRACT:
    case F_JSON_GET_ALL_PATHS:
    case F_JSON_KEYS:
    case F_JSON_INSERT:
    case F_JSON_LENGTH:
    case F_JSON_MERGE:
    case F_JSON_MERGE_PATCH:
    case F_JSON_OBJECT:
    case F_JSON_PRETTY:
    case F_JSON_QUOTE:
    case F_JSON_REMOVE:
    case F_JSON_REPLACE:
    case F_JSON_SEARCH:
    case F_JSON_SET:
    case F_JSON_TYPE:
    case F_JSON_UNQUOTE:
    case F_JSON_VALID:
    case F_INSERT_SUBSTRING:
    case F_REGEXP_COUNT:
    case F_REGEXP_INSTR:
    case F_REGEXP_LIKE:
    case F_REGEXP_REPLACE:
    case F_REGEXP_SUBSTR:
      return RANK_EXPR_MEDIUM;
    case F_BENCHMARK:
      /* evaluates its expression many times: after the other terms, as the default ranked it */
      return RANK_EXPR_FUNCTION;
    default:
      /* each function must fill its rank */
      assert (false);
      return RANK_EXPR_FUNCTION;
    }
}

/*
 * get_operand_rank () -
 *   return:
 *   node(in):
 */
static int
get_operand_rank (PT_NODE * node)
{
  int rank = RANK_DEFAULT;

  if (node)
    {
      switch (node->node_type)
	{
	case PT_NAME:
	  rank = RANK_NAME;
	  break;

	case PT_VALUE:
	  rank = RANK_VALUE;
	  break;

	case PT_EXPR:
	  if (node->info.expr.op == PT_FUNCTION_HOLDER)
	    {
	      PT_NODE *function = node->info.expr.arg1;

	      assert (function != NULL);
	      if (function == NULL)
		{
		  rank = RANK_EXPR_MEDIUM;
		}
	      else
		{
		  rank = get_expr_fcode_rank (function->info.function.function_type);
		}
	    }
	  else
	    {
	      rank = get_opcode_rank (node->info.expr.op);
	    }
	  break;

	case PT_FUNCTION:
	  rank = RANK_EXPR_FUNCTION;
	  break;

	default:
	  break;
	}
    }

  return rank;
}

/*
 * get_term_rank () - walks the expression to see whether it contains any
 *		      rankable things. If so, it records the rank of the
 *		      containing term
 *   return:
 *   env(in): optimizer environment
 *   term(in): term to get
 */
static void
get_term_rank (QO_ENV * env, QO_TERM * term)
{
  PT_NODE *pt_expr;

  QO_TERM_RANK (term) = bitset_cardinality (&(QO_TERM_SUBQUERIES (term))) * RANK_QUERY;

  if (QO_IS_FAKE_TERM (term))
    {
      pt_expr = NULL;		/* do nothing */
    }
  else
    {
      pt_expr = QO_TERM_PT_EXPR (term);
    }

  if (pt_expr == NULL)
    {
      return;
    }

  /* At here, do not traverse OR list */
  switch (pt_expr->node_type)
    {
    case PT_EXPR:
      QO_TERM_RANK (term) += get_opcode_rank (pt_expr->info.expr.op);
      if (pt_expr->info.expr.arg1)
	QO_TERM_RANK (term) += get_operand_rank (pt_expr->info.expr.arg1);
      if (pt_expr->info.expr.arg2)
	QO_TERM_RANK (term) += get_operand_rank (pt_expr->info.expr.arg2);
      if (pt_expr->info.expr.arg3)
	QO_TERM_RANK (term) += get_operand_rank (pt_expr->info.expr.arg3);
      break;

    default:
      break;
    }
}

/*
 * qo_expr_op_may_wait () - the PT counterpart of regu_opcode_may_wait () (regu_var.hpp): an operator whose evaluation
 *			    may wait for what the row does not hold. The two lists are the same
 *   return: true if it is one
 *   op(in): operator
 */
bool
qo_expr_op_may_wait (PT_OP_TYPE op)
{
  switch (op)
    {
    case PT_NEXT_VALUE:
    case PT_CURRENT_VALUE:
    case PT_CURRENT_VALUE_BY_OID:
    case PT_INDEX_CARDINALITY:
    case PT_ESTIMATED_TABLE_ROWS:
    case PT_ESTIMATED_AVG_ROW_LENGTH:
    case PT_ESTIMATED_DATA_LENGTH:
    case PT_CLASS_LAST_ANALYZED_BY_OID:
    case PT_CLASS_STATS_STRATEGY_BY_OID:
    case PT_ESTIMATED_DATA_FREE:
    case PT_SENSITIVITY_LABEL_GRADE_LEVEL:
      return true;
    default:
      return false;
    }
}

/*
 * qo_is_lazy_table_subquery () - is the operand a table subquery its block does not run before its scans?
 *   return: true if it is one
 *   node(in): operand an operator reads as a table
 *
 * Note: a table subquery that reads no outer block runs once, before the scans of the block it is in and the
 *	 inputs of its hash or merge join open (pt_make_regu_subquery (), qexec_execute_mainblock_internal ()), and
 *	 one that reads that block is in QO_TERM_SUBQUERIES. One that reads a block beyond it is run by the first
 *	 evaluation of the term in each execution of the block: under the leaf latch if the term were a key filter.
 *	 The level a regeneration finds overwritten was 0 (uncorr_hoisted).
 */
static bool
qo_is_lazy_table_subquery (PT_NODE * node)
{
  return (node != NULL && PT_IS_QUERY (node) && node->info.query.correlation_level > 1
	  && !node->info.query.flag.uncorr_hoisted);
}

/*
 * qo_term_on_node () - the node whose ON clause the term is in
 *   return: the node, or NULL
 *   term(in): an ON condition
 */
static QO_NODE *
qo_term_on_node (QO_TERM * term)
{
  QO_ENV *env = QO_TERM_ENV (term);
  int i;

  for (i = 0; i < env->nnodes; i++)
    {
      if (QO_NODE_LOCATION (QO_ENV_NODE (env, i)) == QO_TERM_LOCATION (term))
	{
	  return QO_ENV_NODE (env, i);
	}
    }
  return NULL;
}

/*
 * qo_is_padding_on_cond_term () - is the term an ON condition of a join that pads rows?
 *   return: true if it is one
 *   term(in):
 *
 * Note: such a term stays with the scan of the padded side: evaluated after the join, as a WHERE term may be, it
 *	 would drop the padded rows. The ON condition of an inner join is not one, unless a right outer join after
 *	 it pads the tables before it.
 */
bool
qo_is_padding_on_cond_term (QO_TERM * term)
{
  QO_ENV *env = QO_TERM_ENV (term);
  QO_NODE *on_node, *node;
  int i;

  if (!QO_ON_COND_TERM (term))
    {
      return false;
    }
  on_node = qo_term_on_node (term);
  if (on_node == NULL || QO_NODE_PT_JOIN_TYPE (on_node) != PT_JOIN_INNER)
    {
      return true;
    }
  for (i = 0; i < env->nnodes; i++)
    {
      node = QO_ENV_NODE (env, i);
      if (QO_NODE_LOCATION (node) > QO_NODE_LOCATION (on_node)
	  && (QO_NODE_PT_JOIN_TYPE (node) == PT_JOIN_RIGHT_OUTER || QO_NODE_PT_JOIN_TYPE (node) == PT_JOIN_FULL_OUTER))
	{
	  return true;
	}
    }
  return false;
}

/*
 * qo_padding_on_cond_term_reaches () - may the scan of a node be given a padding ON condition as its data filter?
 *   return: true if it may
 *   term(in): qo_is_padding_on_cond_term ()
 *   node(in):
 *
 * Note: a left outer, semi or anti join evaluates its ON condition at the scan of its own table, the inner one. A
 *	 right outer join's padded side is every table before it. Otherwise (an inner join padded by a later right
 *	 outer join) any table the term reads may be the one.
 */
bool
qo_padding_on_cond_term_reaches (QO_TERM * term, QO_NODE * node)
{
  QO_NODE *on_node = qo_term_on_node (term);

  if (on_node == NULL)
    {
      return true;
    }
  if (QO_NODE_PT_JOIN_TYPE (on_node) == PT_JOIN_LEFT_OUTER || QO_NODE_IS_SEMI_ANTI_JOIN (on_node))
    {
      return node == on_node;
    }
  if (QO_NODE_PT_JOIN_TYPE (on_node) == PT_JOIN_RIGHT_OUTER || QO_NODE_PT_JOIN_TYPE (on_node) == PT_JOIN_FULL_OUTER)
    {
      return QO_NODE_LOCATION (node) < QO_NODE_LOCATION (on_node);
    }
  return node == on_node || BITSET_MEMBER (QO_TERM_NODES (term), QO_NODE_IDX (node));
}

/*
 * check_subquery_pre () - Pre routine to add to some bitset all correlated
 *			   subqueries found in an expression
 *   return: PT_NODE *
 *   parser(in): parser environmnet
 *   node(in): node to check
 *   arg(in):
 *   continue_walk(in):
 */
static PT_NODE *
check_subquery_pre (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  WALK_INFO *info = (WALK_INFO *) arg;

  /*
   * Be sure to reenable walking for list tails.
   */
  *continue_walk = PT_CONTINUE_WALK;

  if (node->node_type == PT_SELECT || node->node_type == PT_UNION || node->node_type == PT_DIFFERENCE
      || node->node_type == PT_INTERSECTION)
    {
      *continue_walk = PT_LIST_WALK;	/* NEVER need to look inside queries */

      if (node->info.query.correlation_level == 1)
	{
	  /*
	   * Find out the index of this subquery, and record that index
	   * in the enclosing term's subquery bitset.  This is lame,
	   * but I can't think of a better way to do it.  When we
	   * originally grabbed all of the subqueries we had no idea
	   * what expression they were in, so we have to discover it
	   * after the fact.  Oh well, this doesn't happen often
	   * anyway.
	   */
	  int i, N;
	  QO_ENV *env;

	  env = info->env;
	  for (i = 0, N = env->nsubqueries; i < N; i++)
	    {
	      if (node == env->subqueries[i].node)
		{
		  bitset_add (&(env->subqueries[i].terms), QO_TERM_IDX (info->term));
		  if (QO_TERM_CLASS (info->term) != QO_TC_TOTALLY_AFTER_JOIN)
		    {
		      bitset_add (&(QO_TERM_SUBQUERIES (info->term)), i);
		    }
		  /* else: it runs with the term, on the joined row (qo_to_xasl ()); no plan pins it, as none has its term */
		  break;
		}
	    }
	}
    }
  else if (node->node_type == PT_METHOD_CALL
	   || (node->node_type == PT_FUNCTION && node->info.function.function_type == F_CLASS_OF))
    {
      /* a stored procedure runs its SQL on another thread of the transaction; CLASS OF reads the object's heap */
      QO_TERM_SET_FLAG (info->term, QO_TERM_MAY_WAIT);
    }
  else if (node->node_type == PT_FUNCTION && node->info.function.function_type < F_TOP_TABLE_FUNC)
    {
      /* SET, MULTISET or SEQUENCE of a subquery: its argument is a table */
      PT_NODE *arg;

      for (arg = node->info.function.arg_list; arg != NULL; arg = arg->next)
	{
	  if (qo_is_lazy_table_subquery (arg))
	    {
	      QO_TERM_SET_FLAG (info->term, QO_TERM_MAY_WAIT);
	    }
	}
    }
  else if (node->node_type == PT_EXPR)
    {
      if (qo_expr_op_may_wait (node->info.expr.op))
	{
	  QO_TERM_SET_FLAG (info->term, QO_TERM_MAY_WAIT);
	}
      else
	{
	  switch (node->info.expr.op)
	    {
	    case PT_IS_IN:
	    case PT_IS_NOT_IN:
	    case PT_EQ_SOME:
	    case PT_NE_SOME:
	    case PT_GE_SOME:
	    case PT_GT_SOME:
	    case PT_LT_SOME:
	    case PT_LE_SOME:
	    case PT_EQ_ALL:
	    case PT_NE_ALL:
	    case PT_GE_ALL:
	    case PT_GT_ALL:
	    case PT_LT_ALL:
	    case PT_LE_ALL:
	      /* the operators whose second operand is a table (pt_to_pred_expr_local_with_arg ()) */
	      if (qo_is_lazy_table_subquery (node->info.expr.arg2))
		{
		  QO_TERM_SET_FLAG (info->term, QO_TERM_MAY_WAIT);
		}
	      break;
	    case PT_EXISTS:
	      if (qo_is_lazy_table_subquery (node->info.expr.arg1))
		{
		  QO_TERM_SET_FLAG (info->term, QO_TERM_MAY_WAIT);
		}
	      break;
	    default:
	      break;
	    }
	}
    }

  return node;			/* leave node unchanged */

}

/*
 * is_local_name () -
 *   return: 1 iff the expression is a name correlated to the current query
 *   env(in): Optimizer environment
 *   expr(in): The parse tree for the expression to examine
 */
static bool
is_local_name (QO_ENV * env, PT_NODE * expr)
{
  UINTPTR spec = 0;

  if (expr == NULL)
    {
      return false;
    }
  else if (expr->node_type == PT_NAME)
    {
      spec = expr->info.name.spec_id;
    }
  else if (expr->node_type == PT_DOT_)
    {
      spec = expr->info.dot.arg2->info.name.spec_id;
    }
  else if (expr->node_type == PT_EXPR && expr->info.expr.op == PT_PRIOR)
    {
      return is_local_name (env, expr->info.expr.arg1);
    }
  else if (pt_is_function_index_expr (env->parser, expr, false))
    {
      if (expr->info.expr.op == PT_FUNCTION_HOLDER)
	{
	  PT_NODE *arg = NULL;
	  PT_NODE *func = expr->info.expr.arg1;
	  for (arg = func->info.function.arg_list; arg != NULL; arg = arg->next)
	    {
	      PT_NODE *save_arg = arg;
	      arg = pt_function_index_skip_expr (arg);
	      if (arg->node_type == PT_NAME)
		{
		  if (is_local_name (env, arg) == false)
		    {
		      return false;
		    }
		}
	      arg = save_arg;
	    }
	}
      else
	{
	  PT_NODE *arg = NULL;
	  if (expr->info.expr.arg1)
	    {
	      arg = pt_function_index_skip_expr (expr->info.expr.arg1);
	      if (arg->node_type == PT_NAME)
		{
		  if (is_local_name (env, arg) == false)
		    {
		      return false;
		    }
		}
	    }
	  if (expr->info.expr.arg2)
	    {
	      arg = pt_function_index_skip_expr (expr->info.expr.arg2);
	      if (arg->node_type == PT_NAME)
		{
		  if (is_local_name (env, arg) == false)
		    {
		      return false;
		    }
		}
	    }
	  if (expr->info.expr.arg3)
	    {
	      arg = pt_function_index_skip_expr (expr->info.expr.arg3);
	      if (arg->node_type == PT_NAME)
		{
		  if (is_local_name (env, arg) == false)
		    {
		      return false;
		    }
		}
	    }
	}
      return true;
    }
  else
    {
      return false;
    }

  return (pt_find_entity (env->parser, env->pt_tree->info.query.q.select.from, spec) != NULL) ? true : false;
}

/*
 * pt_is_pseudo_const () -
 *   return: true if the expression can serve as a pseudo-constant
 *	     during predicate evaluation.  Used primarily to help
 *	     determine whether a predicate can be implemented
 *	     with an index scan
 *   env(in): The optimizer environment
 *   expr(in): The parse tree for the expression to examine
 */
bool
pt_is_pseudo_const (PT_NODE * expr)
{
  if (expr == NULL)
    {
      return false;
    }

  switch (expr->node_type)
    {
    case PT_VALUE:
    case PT_HOST_VAR:
      return true;

    case PT_SELECT:
    case PT_UNION:
    case PT_DIFFERENCE:
    case PT_INTERSECTION:
      return (expr->info.query.correlation_level != 1) ? true : false;

    case PT_NAME:
      /*
       * It is up to the calling context to ensure that the name is
       * actually a pseudo constant, either because it is a correlated
       * outer reference, or because it can otherwise be guaranteed to
       * be evaluated by the time it is referenced.
       */
      return true;

    case PT_DOT_:
      /*
       * It would be nice if we could use expressions that are
       * guaranteed to be independent of the attribute, but the current
       * XASL implementation can't guarantee that such expressions have
       * been evaluated by the time that we need them, so we have to
       * play it safe here and not use them.
       */
      return true;

    case PT_EXPR:
      switch (expr->info.expr.op)
	{
	case PT_FUNCTION_HOLDER:
	  return pt_is_pseudo_const (expr->info.expr.arg1);
	case PT_PLUS:
	case PT_STRCAT:
	case PT_MINUS:
	case PT_TIMES:
	case PT_DIVIDE:
	case PT_BIT_AND:
	case PT_BIT_OR:
	case PT_BIT_XOR:
	case PT_BITSHIFT_LEFT:
	case PT_BITSHIFT_RIGHT:
	case PT_DIV:
	case PT_MOD:
	case PT_LEFT:
	case PT_RIGHT:
	case PT_REPEAT:
	case PT_STRCMP:
	  return (pt_is_pseudo_const (expr->info.expr.arg1)
		  && pt_is_pseudo_const (expr->info.expr.arg2)) ? true : false;
	case PT_UNARY_MINUS:
	case PT_BIT_NOT:
	case PT_BIT_COUNT:
	case PT_QPRIOR:
	case PT_PRIOR:
	  return pt_is_pseudo_const (expr->info.expr.arg1);
	case PT_BETWEEN_AND:
	case PT_BETWEEN_GE_LE:
	case PT_BETWEEN_GE_LT:
	case PT_BETWEEN_GT_LE:
	case PT_BETWEEN_GT_LT:
	  return (pt_is_pseudo_const (expr->info.expr.arg1)
		  && pt_is_pseudo_const (expr->info.expr.arg2)) ? true : false;
	case PT_BETWEEN_EQ_NA:
	case PT_BETWEEN_INF_LE:
	case PT_BETWEEN_INF_LT:
	case PT_BETWEEN_GE_INF:
	case PT_BETWEEN_GT_INF:
	  return pt_is_pseudo_const (expr->info.expr.arg1);
	case PT_MODULUS:
	  return (pt_is_pseudo_const (expr->info.expr.arg1)
		  && pt_is_pseudo_const (expr->info.expr.arg2)) ? true : false;
	case PT_SCHEMA:
	case PT_DATABASE:
	case PT_VERSION:
	case PT_PI:
	case PT_USER:
	case PT_LAST_INSERT_ID:
	case PT_ROW_COUNT:
	case PT_DEFAULTF:
	case PT_LIST_DBS:
	case PT_OID_OF_DUPLICATE_KEY:
	case PT_SCHEMA_DEF:
	  return true;
	case PT_FLOOR:
	case PT_CEIL:
	case PT_SIGN:
	case PT_ABS:
	case PT_CHR:
	case PT_EXP:
	case PT_SQRT:
	case PT_ACOS:
	case PT_ASIN:
	case PT_ATAN:
	case PT_SIN:
	case PT_COS:
	case PT_TAN:
	case PT_COT:
	case PT_DEGREES:
	case PT_RADIANS:
	case PT_LN:
	case PT_LOG2:
	case PT_LOG10:
	case PT_DATEF:
	case PT_TIMEF:
	  return pt_is_pseudo_const (expr->info.expr.arg1);
	case PT_POWER:
	case PT_ROUND:
	case PT_TRUNC:
	case PT_LOG:
	  return (pt_is_pseudo_const (expr->info.expr.arg1)
		  && pt_is_pseudo_const (expr->info.expr.arg2)) ? true : false;
	case PT_INSTR:
	case PT_CONV:
	  return (pt_is_pseudo_const (expr->info.expr.arg1) && pt_is_pseudo_const (expr->info.expr.arg2)
		  && pt_is_pseudo_const (expr->info.expr.arg3)) ? true : false;
	case PT_POSITION:
	case PT_FINDINSET:
	  return (pt_is_pseudo_const (expr->info.expr.arg1)
		  && pt_is_pseudo_const (expr->info.expr.arg2)) ? true : false;
	case PT_SUBSTRING:
	case PT_SUBSTRING_INDEX:
	case PT_LOCATE:
	  return (pt_is_pseudo_const (expr->info.expr.arg1) && pt_is_pseudo_const (expr->info.expr.arg2)
		  && (expr->info.expr.arg3 ? pt_is_pseudo_const (expr->info.expr.arg3) : true)) ? true : false;
	case PT_CHAR_LENGTH:
	case PT_OCTET_LENGTH:
	case PT_BIT_LENGTH:
	case PT_LOWER:
	case PT_UPPER:
	case PT_HEX:
	case PT_ASCII:
	case PT_REVERSE:
	case PT_DISK_SIZE:
	case PT_SPACE:
	case PT_MD5:
	case PT_SHA_ONE:
	case PT_TO_BASE64:
	case PT_FROM_BASE64:
	case PT_BIN:
	case PT_TZ_OFFSET:
	case PT_CRC32:
	case PT_CONV_TZ:
	  return pt_is_pseudo_const (expr->info.expr.arg1);
	case PT_TRIM:
	case PT_LTRIM:
	case PT_RTRIM:
	case PT_LIKE_LOWER_BOUND:
	case PT_LIKE_UPPER_BOUND:
	case PT_FROM_UNIXTIME:
	case PT_AES_ENCRYPT:
	case PT_AES_DECRYPT:
	case PT_SHA_TWO:
	  return (pt_is_pseudo_const (expr->info.expr.arg1)
		  && (expr->info.expr.arg2 ? pt_is_pseudo_const (expr->info.expr.arg2) : true)) ? true : false;

	case PT_LPAD:
	case PT_RPAD:
	case PT_REPLACE:
	case PT_TRANSLATE:
	case PT_INDEX_PREFIX:
	  return (pt_is_pseudo_const (expr->info.expr.arg1) && pt_is_pseudo_const (expr->info.expr.arg2)
		  && (expr->info.expr.arg3 ? pt_is_pseudo_const (expr->info.expr.arg3) : true)) ? true : false;
	case PT_ADD_MONTHS:
	  return (pt_is_pseudo_const (expr->info.expr.arg1)
		  && pt_is_pseudo_const (expr->info.expr.arg2)) ? true : false;
	case PT_LAST_DAY:
	case PT_UNIX_TIMESTAMP:
	  if (expr->info.expr.arg1)
	    {
	      return pt_is_pseudo_const (expr->info.expr.arg1);
	    }
	  else
	    {
	      return true;
	    }
	case PT_YEARF:
	case PT_MONTHF:
	case PT_DAYF:
	case PT_DAYOFMONTH:
	case PT_HOURF:
	case PT_MINUTEF:
	case PT_SECONDF:
	case PT_QUARTERF:
	case PT_WEEKDAY:
	case PT_DAYOFWEEK:
	case PT_DAYOFYEAR:
	case PT_TODAYS:
	case PT_FROMDAYS:
	case PT_TIMETOSEC:
	case PT_SECTOTIME:
	case PT_TO_ENUMERATION_VALUE:
	  return pt_is_pseudo_const (expr->info.expr.arg1);
	case PT_TIMESTAMP:
	  return (pt_is_pseudo_const (expr->info.expr.arg1)
		  && pt_is_pseudo_const (expr->info.expr.arg2)) ? true : false;
	case PT_MONTHS_BETWEEN:
	case PT_TIME_FORMAT:
	case PT_FORMAT:
	case PT_ATAN2:
	case PT_ADDDATE:
	case PT_DATE_ADD:	/* 2 args because the 3rd is constant (unit) */
	case PT_SUBDATE:
	case PT_DATE_SUB:
	case PT_DATE_FORMAT:
	case PT_STR_TO_DATE:
	case PT_DATEDIFF:
	case PT_TIMEDIFF:
	case PT_MAKEDATE:
	case PT_ADDTIME:
	case PT_WEEKF:
	case PT_FROM_TZ:
	  return (pt_is_pseudo_const (expr->info.expr.arg1)
		  && pt_is_pseudo_const (expr->info.expr.arg2)) ? true : false;
	case PT_SYS_DATE:
	case PT_CURRENT_DATE:
	case PT_SYS_TIME:
	case PT_CURRENT_TIME:
	case PT_SYS_TIMESTAMP:
	case PT_CURRENT_TIMESTAMP:
	case PT_SYS_DATETIME:
	case PT_CURRENT_DATETIME:
	case PT_UTC_TIME:
	case PT_UTC_DATE:
	case PT_LOCAL_TRANSACTION_ID:
	case PT_CURRENT_USER:
	case PT_EVALUATE_VARIABLE:
	case PT_DBTIMEZONE:
	case PT_UTC_TIMESTAMP:
	  return true;
	case PT_TO_CHAR:
	case PT_TO_DATE:
	case PT_TO_TIME:
	case PT_TO_TIMESTAMP:
	case PT_TO_DATETIME:
	case PT_TO_NUMBER:
	case PT_TO_DATETIME_TZ:
	case PT_TO_TIMESTAMP_TZ:
	  return (pt_is_pseudo_const (expr->info.expr.arg1)
		  && (expr->info.expr.arg2 ? pt_is_pseudo_const (expr->info.expr.arg2) : true)) ? true : false;
	case PT_CURRENT_VALUE:
	case PT_NEXT_VALUE:
	  return true;
	case PT_CAST:
	  return pt_is_pseudo_const (expr->info.expr.arg1);
	case PT_CASE:
	case PT_DECODE:
	  return (pt_is_pseudo_const (expr->info.expr.arg1)
		  && pt_is_pseudo_const (expr->info.expr.arg2)) ? true : false;
	case PT_NULLIF:
	case PT_COALESCE:
	case PT_NVL:
	  return (pt_is_pseudo_const (expr->info.expr.arg1)
		  && pt_is_pseudo_const (expr->info.expr.arg2)) ? true : false;
	case PT_IF:
	  return (pt_is_pseudo_const (expr->info.expr.arg2)
		  && pt_is_pseudo_const (expr->info.expr.arg3)) ? true : false;
	case PT_IFNULL:
	  return (pt_is_pseudo_const (expr->info.expr.arg1)
		  && pt_is_pseudo_const (expr->info.expr.arg2)) ? true : false;

	case PT_ISNULL:
	  return pt_is_pseudo_const (expr->info.expr.arg1);
	case PT_CONCAT:
	  return (pt_is_pseudo_const (expr->info.expr.arg1)
		  && (expr->info.expr.arg2 ? pt_is_pseudo_const (expr->info.expr.arg2) : true)) ? true : false;
	case PT_CONCAT_WS:
	case PT_FIELD:
	  return (pt_is_pseudo_const (expr->info.expr.arg1)
		  && (expr->info.expr.arg2 ? pt_is_pseudo_const (expr->info.expr.arg2) : true)
		  && pt_is_pseudo_const (expr->info.expr.arg3)) ? true : false;
	case PT_MID:
	case PT_NVL2:
	case PT_MAKETIME:
	case PT_NEW_TIME:
	  return (pt_is_pseudo_const (expr->info.expr.arg1) && pt_is_pseudo_const (expr->info.expr.arg2)
		  && pt_is_pseudo_const (expr->info.expr.arg3)) ? true : false;
	case PT_EXTRACT:
	  return pt_is_pseudo_const (expr->info.expr.arg1);
	case PT_LEAST:
	case PT_GREATEST:
	  return (pt_is_pseudo_const (expr->info.expr.arg1)
		  && pt_is_pseudo_const (expr->info.expr.arg2)) ? true : false;
	case PT_COERCIBILITY:
	  /* is always folded to constant : should not reach this code */
	  assert (false);
	case PT_COLLATION:
	case PT_CHARSET:
	case PT_INET_ATON:
	case PT_INET_NTOA:
	  return pt_is_pseudo_const (expr->info.expr.arg1);
	default:
	  return false;
	}

    case PT_METHOD_CALL:
      PT_NODE * p;
      /*
       * Even if there are columns(PT_NAME) in the parameter of the Java Stored Procedure(METHOD_CALL),
       * it can be guaranteed to be evaluated by the time it is referenced.
       */
      for (p = expr->info.method_call.arg_list; p; p = p->next)
	{
	  if (!pt_is_pseudo_const (p))
	    {
	      return false;
	    }
	}
      return true;

    case PT_FUNCTION:
      {
	/*
	 * The is the case we encounter for predicates like
	 *
	 *      x in (a,b,c)
	 *
	 * Here the the expression '(a,b,c)' comes in as a multiset
	 * function call, with PT_NAMEs 'a', 'b', and 'c' as its arglist.
	 */
	PT_NODE *p;

	if (expr->info.function.function_type != F_SET && expr->info.function.function_type != F_MULTISET
	    && expr->info.function.function_type != F_SEQUENCE)
	  {
	    return false;
	  }
	for (p = expr->info.function.arg_list; p; p = p->next)
	  {
	    if (!pt_is_pseudo_const (p))
	      {
		return false;
	      }
	  }
	return true;
      }

    default:
      return false;
    }
}

/*
 * add_local_subquery () - This routine adds an entry to the optimizer
 *			   environment for the subquery
 *   return: nothing
 *   env(in): Optimizer environment
 *   node(in): The parse tree for the subquery being added
 */
static void
add_local_subquery (QO_ENV * env, PT_NODE * node)
{
  int i, n;
  QO_SUBQUERY *tmp;

  n = env->nsubqueries++;

  /*
   * Be careful here: the previously allocated QO_SUBQUERY terms
   * contain bitsets that may have self-relative internal pointers, and
   * those pointers have to be maintained in the new array.
   */
  tmp = NULL;
  if ((n + 1) > 0)
    {
      tmp = (QO_SUBQUERY *) malloc (sizeof (QO_SUBQUERY) * (n + 1));
      if (tmp == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (QO_SUBQUERY) * (n + 1));
	  env->nsubqueries--;
	  return;
	}
    }
  else
    {
      env->nsubqueries--;
      return;
    }

  if (env->subqueries)
    {
      memcpy (tmp, env->subqueries, n * sizeof (QO_SUBQUERY));
      for (i = 0; i < n; i++)
	{
	  QO_SUBQUERY *src, *dst;
	  src = &env->subqueries[i];
	  dst = &tmp[i];

	  if (src->segs.setp == src->segs.set.word)
	    {
	      dst->segs.setp = dst->segs.set.word;
	    }
	  if (src->nodes.setp == src->nodes.set.word)
	    {
	      dst->nodes.setp = dst->nodes.set.word;
	    }
	  if (src->terms.setp == src->terms.set.word)
	    {
	      dst->terms.setp = dst->terms.set.word;
	    }
	}
      free_and_init (env->subqueries);
    }
  env->subqueries = tmp;

  tmp = &env->subqueries[n];
  tmp->node = node;
  bitset_init (&tmp->segs, env);
  bitset_init (&tmp->nodes, env);
  bitset_init (&tmp->terms, env);
  qo_expr_segs (env, node, &tmp->segs);
  qo_seg_nodes (env, &tmp->segs, &tmp->nodes);
  tmp->idx = n;
}

/*
 * get_local_subqueries_pre () - Builds vector of locally correlated
 *				 (level 1) queries
 *   return:
 *   parser(in):
 *   node(in):
 *   arg(in):
 *   continue_walk(in):
 */
static PT_NODE *
get_local_subqueries_pre (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  QO_ENV *env;
  BITSET segs;

  *continue_walk = PT_CONTINUE_WALK;

  switch (node->node_type)
    {
    case PT_SELECT:
    case PT_UNION:
    case PT_DIFFERENCE:
    case PT_INTERSECTION:
      /* check for correlated subquery except for SELECT list */
      if (node->info.query.correlation_level == 1)
	{
	  env = (QO_ENV *) arg;
	  bitset_init (&segs, env);
	  qo_expr_segs (env, node, &segs);
	  if (bitset_is_empty (&segs))
	    {
	      /* reduce_equality_terms() can change a correlated subquery to uncorrelated one */
	      node->info.query.correlation_level = 0;
	    }
	  bitset_delset (&segs);
	}
      *continue_walk = PT_LIST_WALK;
      break;

    default:
      break;
    }

  return node;
}

/*
 * get_local_subqueries_post () - Builds vector of locally correlated
 *				  (level 1) queries
 *   return:
 *   parser(in):
 *   node(in):
 *   arg(in):
 *   continue_walk(in):
 */
static PT_NODE *
get_local_subqueries_post (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  QO_ENV *env = (QO_ENV *) arg;

  *continue_walk = PT_CONTINUE_WALK;

  switch (node->node_type)
    {
    case PT_SELECT:
    case PT_UNION:
    case PT_DIFFERENCE:
    case PT_INTERSECTION:
      if (node->info.query.correlation_level == 1)
	{
	  add_local_subquery (env, node);
	}
      break;

    default:
      break;
    }

  return node;
}

/*
 * get_local_subqueries () -
 *   return: non-zero if something went wrong
 *   env(in):
 *   node(in):
 *
 * Note:
 *	Gather the correlated level == 1 subqueries.
 *	EXCLUDE nested queries.
 *	INCLUDING the node being passed in.
 */
static void
get_local_subqueries (QO_ENV * env, PT_NODE * node)
{
  PARSER_CONTEXT *parser;
  PT_NODE *tree;
  QO_DETACHED_LINK next_link, select_list_link;
  int i;

  parser = QO_ENV_PARSER (env);
  tree = QO_ENV_PT_TREE (env);

  qo_detach_link (env, &next_link, &tree->next);
  qo_detach_link (env, &select_list_link, &tree->info.query.q.select.list);

  parser_walk_leaves (parser, tree, get_local_subqueries_pre, env, get_local_subqueries_post, env);

  /* restore next list pointer */
  qo_reattach_link (env, &select_list_link);
  qo_reattach_link (env, &next_link);

  /*
   * Now that all of the subqueries have been discovered, make
   * *another* pass and associate each with its enclosing QO_TERM, if any.
   */
  for (i = 0; i < env->nterms; i++)
    {
      get_term_subqueries (env, QO_ENV_TERM (env, i));
    }

  QO_ASSERT (env, env->subqueries != NULL || env->nsubqueries == 0);

}


/*
 * get_rank () - Gather term's rank
 *   return:
 *   env(in):
 */
static void
get_rank (QO_ENV * env)
{
  int i;

  for (i = 0; i < env->nterms; i++)
    {
      get_term_rank (env, QO_ENV_TERM (env, i));
    }
}

/*
 * get_referenced_attrs () - Returns the list of this entity's attributes that
 *			     are referenced in this query
 *   return:
 *   entity(in):
 */
static PT_NODE *
get_referenced_attrs (PT_NODE * entity)
{
  return (PT_SPEC_IS_DERIVED (entity)
	  || PT_SPEC_IS_CTE (entity)) ? entity->info.spec.as_attr_list : entity->info.spec.referenced_attrs;
}

/*
 * add_hint_args () - attach hint informations to QO_NODEs
 *   return:
 *   env(in):
 *   arg_list(in):
 *   hint(in):
 */
static void
add_hint_args (QO_ENV * env, PT_NODE * arg_list, PT_HINT_ENUM hint)
{
  PT_NODE *arg, *entity_spec;
  QO_NODE *node;
  int i;

  if (arg_list)
    {
      /* iterate over all nodes */
      for (i = 0; i < env->nnodes; i++)
	{
	  node = QO_ENV_NODE (env, i);
	  entity_spec = QO_NODE_ENTITY_SPEC (node);
	  /* check for spec list */
	  for (arg = arg_list; arg; arg = arg->next)
	    {
	      /* found match */
	      if (entity_spec->info.spec.id == arg->info.name.spec_id)
		{
		  QO_NODE_HINT (node) = (PT_HINT_ENUM) (QO_NODE_HINT (node) | hint);
		  break;
		}
	    }
	}
    }
  else
    {				/* FULLY HINTED */
      /* iterate over all nodes */
      for (i = 0; i < env->nnodes; i++)
	{
	  node = QO_ENV_NODE (env, i);
	  QO_NODE_HINT (node) = (PT_HINT_ENUM) (QO_NODE_HINT (node) | hint);
	}
    }

}

/*
 * add_hint () -
 *   return:
 *   env(in):
 *   tree(in):
 */
static void
add_hint (QO_ENV * env, PT_NODE * tree)
{
  PT_HINT_ENUM hint;
  int i, j, k;
  QO_NODE *node, *p_node = NULL;
  PT_NODE *arg, *p_arg, *spec, *p_spec;
  int last_ordered_idx = 0;

  hint = tree->info.query.q.select.hint;

  if (hint == PT_HINT_NONE)
    {
      return;
    }

  if (hint & PT_HINT_ORDERED)
    {
      /* iterate over all nodes */
      p_node = NULL;
      for (i = 0; i < env->nnodes; i++)
	{
	  node = QO_ENV_NODE (env, i);
	  if (p_node)
	    {			/* skip out the first ordered node */
	      bitset_assign (&(QO_NODE_OUTER_DEP_SET (node)), &(QO_NODE_OUTER_DEP_SET (p_node)));
	      bitset_add (&(QO_NODE_OUTER_DEP_SET (node)), QO_NODE_IDX (p_node));
	    }
#if 1				/* TEMPORARY CODE: DO NOT REMOVE ME !!! */
	  QO_NODE_HINT (node) = (PT_HINT_ENUM) (QO_NODE_HINT (node) | PT_HINT_ORDERED);
#endif
	  p_node = node;	/* save previous node */
	}			/* for (i = ... ) */
    }

  if (!(hint & PT_HINT_ORDERED) && (hint & PT_HINT_LEADING))
    {
      /* check if spec_id of LEADING match spec_id of tables. */
      bool found = true;
      for (arg = tree->info.query.q.select.leading; arg; arg = arg->next)
	{
	  for (i = 0; i < env->nnodes; i++)
	    {
	      node = QO_ENV_NODE (env, i);
	      spec = QO_NODE_ENTITY_SPEC (node);
	      if (spec->info.spec.id == arg->info.name.spec_id)
		{
		  p_node = QO_ENV_NODE (env, i);
		  break;
		}
	    }
	  if (i == env->nnodes)
	    {
	      /* not found */
	      found = false;
	      break;
	    }
	}

      if (found && tree->info.query.q.select.leading)
	{
	  if (!tree->info.query.q.select.leading->next)
	    {
	      /* If arg is one, it is the root node */
	      for (i = 0; i < env->nnodes; i++)
		{
		  node = QO_ENV_NODE (env, i);
		  if (node != p_node)
		    {		/* skip out the first ordered node */
		      bitset_add (&(QO_NODE_OUTER_DEP_SET (node)), QO_NODE_IDX (p_node));
		    }
		}
	    }
	  else
	    {
	      /* If there are two or more args, it only depends on the previous arg. */
	      for (i = 0; i < env->nnodes; i++)
		{
		  node = QO_ENV_NODE (env, i);
		  spec = QO_NODE_ENTITY_SPEC (node);
		  /* check for arg list */
		  p_arg = NULL;
		  for (arg = tree->info.query.q.select.leading, j = 0; arg; arg = arg->next, j++)
		    {
		      if (spec->info.spec.id == arg->info.name.spec_id)
			{
			  if (p_arg)
			    {	/* skip out the first leading spec */
			      /* find prev node */
			      for (k = 0; k < env->nnodes; k++)
				{
				  p_node = QO_ENV_NODE (env, k);
				  p_spec = QO_NODE_ENTITY_SPEC (p_node);
				  if (p_spec->info.spec.id == p_arg->info.name.spec_id)
				    {
				      bitset_assign (&(QO_NODE_OUTER_DEP_SET (node)),
						     &(QO_NODE_OUTER_DEP_SET (p_node)));
				      bitset_add (&(QO_NODE_OUTER_DEP_SET (node)), QO_NODE_IDX (p_node));
				      break;
				    }
				}
			    }
			  break;	/* exit loop for arg traverse */
			}
		      p_arg = arg;	/* save previous arg */
		    }
		}		/* for (i = ... ) */
	    }
	}
    }

  if (hint & PT_HINT_USE_NL)
    {
      add_hint_args (env, tree->info.query.q.select.use_nl, PT_HINT_USE_NL);
    }
  if (hint & PT_HINT_USE_IDX)
    {
      add_hint_args (env, tree->info.query.q.select.use_idx, PT_HINT_USE_IDX);
    }
  if (hint & PT_HINT_INDEX_SS)
    {
      add_hint_args (env, tree->info.query.q.select.index_ss, PT_HINT_INDEX_SS);
    }
  /* USE_DESC_IDX and NO_DESC_IDX turn every index scan of the block (pt_gen_optimized_plan ()): with either of them
   * the direction hints only make the tables skip scan candidates */
  if (hint & PT_HINT_INDEX_SS_ASC)
    {
      add_hint_args (env, tree->info.query.q.select.index_ss_asc,
		     (hint & (PT_HINT_USE_IDX_DESC | PT_HINT_NO_IDX_DESC)) ? PT_HINT_INDEX_SS : PT_HINT_INDEX_SS_ASC);
    }
  if (hint & PT_HINT_INDEX_SS_DESC)
    {
      add_hint_args (env, tree->info.query.q.select.index_ss_desc,
		     (hint & (PT_HINT_USE_IDX_DESC | PT_HINT_NO_IDX_DESC)) ? PT_HINT_INDEX_SS : PT_HINT_INDEX_SS_DESC);
    }
  if (hint & PT_HINT_INDEX_LS)
    {
      add_hint_args (env, tree->info.query.q.select.index_ls, PT_HINT_INDEX_LS);
    }
  if (hint & PT_HINT_USE_MERGE)
    {
      add_hint_args (env, tree->info.query.q.select.use_merge, PT_HINT_USE_MERGE);
    }
  if (hint & PT_HINT_NO_USE_HASH)
    {
      add_hint_args (env, tree->info.query.q.select.no_use_hash, PT_HINT_NO_USE_HASH);
    }
  if (hint & PT_HINT_USE_HASH)
    {
      add_hint_args (env, tree->info.query.q.select.use_hash, PT_HINT_USE_HASH);
    }
}

/*
 * add_using_index () - attach index names specified in USING INDEX clause to QO_NODEs
 *   return:
 *   env(in):
 *   using_index(in):
 */
static void
add_using_index (QO_ENV * env, PT_NODE * using_index)
{
  int i, n;
  QO_NODE *nodep;
  QO_USING_INDEX *uip;
  PT_NODE *indexp;
  bool is_none;

  if (!using_index)
    {
      /* no USING INDEX clause in the query; all QO_NODE_USING_INDEX(node) will contain NULL */
      return;
    }

  /* for each node */
  for (i = 0; i < env->nnodes; i++)
    {
      nodep = QO_ENV_NODE (env, i);
      is_none = false;

      /* count number of indexes for this node */
      n = 0;
      for (indexp = using_index; indexp; indexp = indexp->next)
	{
	  /* check for USING INDEX NONE or USING INDEX class.NONE cases */
	  if (indexp->info.name.original == NULL && indexp->info.name.resolved == NULL)
	    {
	      n = 0;
	      is_none = true;
	      break;		/* USING INDEX NONE case */
	    }
	  if (indexp->info.name.original == NULL
	      && !intl_identifier_casecmp (QO_NODE_NAME (nodep), indexp->info.name.resolved)
	      && indexp->etc == (void *) PT_IDX_HINT_CLASS_NONE)
	    {
	      n = 0;		/* USING INDEX class_name.NONE,... case */
	      is_none = true;
	      break;
	    }

	  /* check index type and count it accordingly */
	  if (indexp->info.name.original == NULL && indexp->info.name.resolved[0] == '*')
	    {
	      n++;		/* USING INDEX ALL EXCEPT case */
	    }
	  if (indexp->info.name.original && !intl_identifier_casecmp (QO_NODE_NAME (nodep), indexp->info.name.resolved))
	    {
	      n++;
	    }
	}
      /* if n == 0, it means that either no indexes in USING INDEX clause for this node or USING INDEX NONE case */

      if (n == 0 && !is_none)
	{
	  /* no index for this node in USING INDEX clause, however give it a chance to be assigned an index later */
	  QO_NODE_USING_INDEX (nodep) = NULL;
	  continue;
	}

      /* allocate QO_USING_INDEX structure */
      if (n == 0)
	{
	  uip = (QO_USING_INDEX *) malloc (SIZEOF_USING_INDEX (1));
	}
      else
	{
	  uip = (QO_USING_INDEX *) malloc (SIZEOF_USING_INDEX (n));
	}
      QO_NODE_USING_INDEX (nodep) = uip;

      if (uip == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, SIZEOF_USING_INDEX (n ? n : 1));
	  return;
	}

      QO_UI_N (uip) = n;

      /* USING INDEX NONE, or USING INDEX class_name.NONE,... case */
      if (is_none)
	{
	  continue;
	}

      /* attach indexes to QO_NODE */
      n = 0;
      for (indexp = using_index; indexp; indexp = indexp->next)
	{
	  /* check for USING INDEX NONE case */
	  if (indexp->info.name.original == NULL && indexp->info.name.resolved == NULL)
	    {
	      break;		/* USING INDEX NONE case */
	    }

	  /* attach index if necessary */
	  if (indexp->info.name.original == NULL && indexp->info.name.resolved[0] == '*')
	    {
	      /* USING INDEX ALL EXCEPT case */
	      QO_UI_INDEX (uip, n) = indexp->info.name.resolved;
	      QO_UI_FORCE (uip, n++) = (int) (UINT64) (indexp->etc);
	    }
	  if (indexp->info.name.original && !intl_identifier_casecmp (QO_NODE_NAME (nodep), indexp->info.name.resolved))
	    {
	      QO_UI_INDEX (uip, n) = indexp->info.name.original;
	      QO_UI_FORCE (uip, n++) = (int) (UINT64) (indexp->etc);
	    }
	}
    }
}

/*
 * qo_alloc_index () - Allocate a QO_INDEX structure with room for <n>
 *		       QO_INDEX_ENTRY elements.  The fields are initialized
 *   return: QO_CLASS_INFO *
 *   env(in): The current optimizer environment
 *   n(in): The node whose class info we want
 */
static QO_INDEX *
qo_alloc_index (QO_ENV * env, int n)
{
  int i;
  QO_INDEX *indexp;
  QO_INDEX_ENTRY *entryp;

  indexp = (QO_INDEX *) malloc (SIZEOF_INDEX (n));
  if (indexp == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, SIZEOF_INDEX (n));
      return NULL;
    }

  indexp->n = 0;
  indexp->max = n;

  for (i = 0; i < n; i++)
    {
      entryp = QO_INDEX_INDEX (indexp, i);

      entryp->next = NULL;
      entryp->class_ = NULL;
      entryp->col_num = 0;
      entryp->key_type = NULL;
      entryp->nsegs = 0;
      entryp->seg_idxs = NULL;
      entryp->rangelist_seg_idx = -1;
      entryp->seg_equal_terms = NULL;
      entryp->seg_other_terms = NULL;
      bitset_init (&(entryp->terms), env);
      entryp->all_unique_index_columns_are_equi_terms = false;
      entryp->cover_segments = false;
      entryp->is_iss_candidate = false;
      entryp->first_sort_column = -1;
      entryp->orderby_skip = false;
      entryp->groupby_skip = false;
      entryp->use_descending = false;
      entryp->statistics_attribute_name = NULL;
      entryp->constraints = NULL;
      entryp->ils_prefix_len = 0;
      entryp->rangelist_term_idx = -1;
      bitset_init (&(entryp->index_segs), env);
      bitset_init (&(entryp->multi_col_range_segs), env);
    }

  return indexp;
}

/*
 * qo_free_index () - Free the QO_INDEX structure and all elements contained
 *		      within it
 *   return: nothing
 *   env(in): The current optimizer environment
 *   indexp(in): A pointer to a previously-allocated index vector
 */
static void
qo_free_index (QO_ENV * env, QO_INDEX * indexp)
{
  int i, j;
  QO_INDEX_ENTRY *entryp;

  if (!indexp)
    {
      return;
    }

  for (i = 0; i < indexp->max; i++)
    {
      entryp = QO_INDEX_INDEX (indexp, i);
      bitset_delset (&(entryp->terms));
      bitset_delset (&(entryp->index_segs));
      bitset_delset (&(entryp->multi_col_range_segs));
      for (j = 0; j < entryp->nsegs; j++)
	{
	  bitset_delset (&(entryp->seg_equal_terms[j]));
	  bitset_delset (&(entryp->seg_other_terms[j]));
	}
      if (entryp->nsegs)
	{
	  if (entryp->seg_equal_terms)
	    {
	      free_and_init (entryp->seg_equal_terms);
	    }
	  if (entryp->seg_other_terms)
	    {
	      free_and_init (entryp->seg_other_terms);
	    }
	  if (entryp->seg_idxs)
	    {
	      free_and_init (entryp->seg_idxs);
	    }

	  if (entryp->statistics_attribute_name)
	    {
	      free_and_init (entryp->statistics_attribute_name);
	    }
	}
      entryp->constraints = NULL;
    }

  if (indexp)
    {
      free_and_init (indexp);
    }
}

/*
 * qo_get_class_info () -
 *   return: QO_CLASS_INFO *
 *   env(in): The current optimizer environment
 *   node(in): The node whose class info we want
 */
static QO_CLASS_INFO *
qo_get_class_info (QO_ENV * env, QO_NODE * node)
{
  PT_NODE *dom_set;
  int n;
  QO_CLASS_INFO *info;
  QO_CLASS_INFO_ENTRY *end;
  int i;

  dom_set = QO_NODE_ENTITY_SPEC (node)->info.spec.flat_entity_list;
  n = count_classes (dom_set);
  info = (QO_CLASS_INFO *) malloc (SIZEOF_CLASS_INFO (n));
  if (info == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, SIZEOF_CLASS_INFO (n));
      return NULL;
    }

  for (i = 0; i < n; ++i)
    {
      info->info[i].name = NULL;
      info->info[i].mop = NULL;
      info->info[i].smclass = NULL;
      info->info[i].stats = NULL;
      info->info[i].self_allocated = 0;
      OID_SET_NULL (&info->info[i].oid);
      info->info[i].index = NULL;
    }

  info->n = n;
  end = grok_classes (env, dom_set, &info->info[0]);

  QO_ASSERT (env, end == &info->info[n]);

  return info;

}

/*
 * qo_free_class_info () - Free the vector and all interally-allocated
 *			   structures
 *   return: nothing
 *   env(in): The current optimizer environment
 *   info(in): A pointer to a previously-allocated info vector
 */
static void
qo_free_class_info (QO_ENV * env, QO_CLASS_INFO * info)
{
  int i;

  if (info == NULL)
    {
      return;
    }

  /*
   * The CLASS_STATS structures that are pointed to by the various
   * members of info[] will be automatically freed by the garbage
   * collector.  Make sure that we null out our mop pointer so that the
   * garbage collector doesn't mistakenly believe that the class object
   * is still in use.
   */
  for (i = 0; i < info->n; ++i)
    {
      qo_free_index (env, info->info[i].index);
      info->info[i].name = NULL;
      info->info[i].mop = NULL;
      if (info->info[i].self_allocated)
	{
	  free_and_init (info->info[i].stats);
	}
      info->info[i].smclass = NULL;
    }
  if (info)
    {
      free_and_init (info);
    }
}

/*
 * count_classes () - Count the number of object-based classes in the domain set
 *   return: int
 *   p(in):
 */
static int
count_classes (PT_NODE * p)
{
  int n;

  for (n = 0; p; p = p->next)
    {
      n++;
    }

  return n;
}

/*
 * grok_classes () -
 *   return: QO_CLASS_INFO_ENTRY *
 *   env(in): The current optimizer environment
 *   p(in): The flat list of entity_specs
 *   info(in): The next info slot to be initialized
 *
 * Note: Populate the info array by traversing the given flat list.
 *	info is assumed to point to a vector of QO_CLASS_INFO_ENTRY
 *	structures that is long enough to accept entries for all
 *	remaining object-based classes.  This should be the case if
 *	the length of the array was determined using count_classes()
 *	above.
 */
static QO_CLASS_INFO_ENTRY *
grok_classes (QO_ENV * env, PT_NODE * p, QO_CLASS_INFO_ENTRY * info)
{
  HFID *hfid;
  SM_CLASS *smclass;
  int is_class = 0;

  for (; p; p = p->next)
    {
      info->mop = p->info.name.db_object;
      is_class = db_is_class (info->mop);
      if (is_class < 0)
	{
	  return NULL;
	}
      info->normal_class = is_class;
      if (info->mop)
	{
	  info->oid = *WS_OID (info->mop);
	  info->name = sm_get_ch_name (info->mop);
	  info->smclass = sm_get_class_with_statistics (info->mop);
	}
      else
	{
	  PARSER_CONTEXT *parser = env->parser;
	  PT_INTERNAL_ERROR (parser, "info");
	  return info;
	}

      smclass = info->smclass;
      if (smclass == NULL)
	{
	  PARSER_CONTEXT *parser = env->parser;
	  /* report why the class could not be fetched, e.g. the server went down */
	  if (er_errid () != NO_ERROR)
	    {
	      PT_ERRORc (parser, QO_ENV_PT_TREE (env), er_msg ());
	    }
	  else
	    {
	      PT_INTERNAL_ERROR (parser, "info");
	    }
	  return info;
	}

      if (smclass->stats == NULL)
	{
	  info->stats = (CLASS_STATS *) malloc (sizeof (CLASS_STATS));
	  if (info->stats == NULL)
	    {
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (CLASS_STATS));
	      return NULL;
	    }

	  info->self_allocated = 1;
	  info->stats->n_attrs = 0;
	  info->stats->attr_stats = NULL;
	  qo_estimate_statistics (info->mop, info->stats);
	}
      else if (smclass->stats->heap_num_pages == 0)
	{
	  if (!info->normal_class || ((hfid = sm_get_ch_heap (info->mop)) && !HFID_IS_NULL (hfid)))
	    {
	      qo_estimate_statistics (info->mop, smclass->stats);
	    }
	}

      info++;
    }

  return info;
}

/*
 * qo_get_attr_info_func_index () - Find the statistics information about
 *			        the function index that underlies this segment
 *   return: QO_ATTR_INFO *
 *   env(in): The current optimizer environment
 *   seg(in): A (pointer to) a join graph segment
 *   expr_str(in):
 */
static QO_ATTR_INFO *
qo_get_attr_info_func_index (QO_ENV * env, QO_SEGMENT * seg, const char *expr_str)
{
  QO_NODE *nodep;
  QO_CLASS_INFO_ENTRY *class_info_entryp;
  SM_CLASS_CONSTRAINT *consp;
  QO_ATTR_INFO *attr_infop = NULL;
  QO_ATTR_CUM_STATS *cum_statsp;
  BTREE_STATS *bstatsp = NULL;
  ATTR_STATS *attr_statsp = NULL;
  int n, i, j, k;
  int attr_id;
  int n_attrs;
  CLASS_STATS *stats;

  nodep = QO_SEG_HEAD (seg);

  if (QO_NODE_INFO (nodep) == NULL || !(QO_NODE_INFO (nodep)->info[0].normal_class))
    {
      /* if there's no class information or the class is not normal class */
      return NULL;
    }

  /* number of class information entries */
  n = QO_NODE_INFO_N (nodep);
  QO_ASSERT (env, n > 0);

  /* pointer to QO_CLASS_INFO_ENTRY[] array of the node */
  class_info_entryp = &QO_NODE_INFO (nodep)->info[0];

  /* allocate QO_ATTR_INFO within the current optimizer environment */
  attr_infop = (QO_ATTR_INFO *) malloc (sizeof (QO_ATTR_INFO));
  if (attr_infop == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (QO_ATTR_INFO));
      return NULL;
    }

  attr_infop->hist_class = NULL;
  attr_infop->hist_attr_id = -1;
  attr_infop->prev_histogram = NULL;

  cum_statsp = &attr_infop->cum_stats;
  cum_statsp->type = pt_type_enum_to_db (QO_SEG_PT_NODE (seg)->type_enum);
  cum_statsp->valid_limits = false;
  cum_statsp->is_indexed = false;
  cum_statsp->leafs = cum_statsp->pages = cum_statsp->height = 0;
  cum_statsp->keys = 0;
  cum_statsp->key_type = NULL;
  cum_statsp->pkeys_size = 0;
  cum_statsp->pkeys = NULL;
  attr_infop->ndv = 0;

  /* set the statistics from the class information(QO_CLASS_INFO_ENTRY) */
  for (i = 0; i < n; class_info_entryp++, i++)
    {
      stats = QO_GET_CLASS_STATS (class_info_entryp);
      QO_ASSERT (env, stats != NULL);
      if (stats->attr_stats == NULL)
	{
	  /* the attribute statistics of the class were not set */
	  continue;
	  /* We'll consider the segment to be indexed only if all of the attributes it represents are indexed. The
	   * current optimization strategy makes it inconvenient to try to construct "mixed" (segment and index) scans
	   * of a node that represents more than one node.
	   */
	}

      for (consp = class_info_entryp->smclass->constraints; consp; consp = consp->next)
	{
	  /* search the attribute from the class information */
	  attr_statsp = stats->attr_stats;
	  n_attrs = stats->n_attrs;

	  if (consp->index_status != SM_NORMAL_INDEX)
	    {
	      /* Skip not normal indexes. */
	      continue;
	    }

	  if (consp->func_index_info && consp->func_index_info->col_id == 0
	      && pt_str_compare_print (expr_str, consp->func_index_info->expr_str) == 0)
	    {
	      attr_id = consp->attributes[0]->id;

	      for (j = 0; j < n_attrs; j++, attr_statsp++)
		{
		  if (attr_statsp->id == attr_id)
		    {
		      break;
		    }
		}
	      if (j == n_attrs)
		{
		  /* attribute not found, what happens to the class attribute? */
		  continue;
		}

	      bstatsp = attr_statsp->bt_stats;
	      for (j = 0; j < attr_statsp->n_btstats; j++, bstatsp++)
		{
		  if (BTID_IS_EQUAL (&bstatsp->btid, &consp->index_btid) && bstatsp->has_function == 1)
		    {
		      break;
		    }
		}

	      if (cum_statsp->valid_limits == false)
		{
		  /* first time */
		  cum_statsp->valid_limits = true;
		}

	      /* This should always happen. We must find a matching index. */
	      assert (j < attr_statsp->n_btstats);

	      cum_statsp->is_indexed = true;

	      cum_statsp->leafs += bstatsp->leafs;
	      cum_statsp->pages += bstatsp->pages;
	      cum_statsp->height = MAX (cum_statsp->height, bstatsp->height);

	      if (cum_statsp->pkeys_size == 0 ||	/* the first found */
		  cum_statsp->keys < bstatsp->keys)
		{
		  cum_statsp->keys = bstatsp->keys;
		  cum_statsp->key_type = bstatsp->key_type;
		  cum_statsp->pkeys_size = bstatsp->pkeys_size;
		  /* alloc pkeys[] within the current optimizer environment */
		  if (cum_statsp->pkeys)
		    {
		      free_and_init (cum_statsp->pkeys);
		    }
		  cum_statsp->pkeys = (INT64 *) malloc (SIZEOF_ATTR_CUM_STATS_PKEYS (cum_statsp->pkeys_size));
		  if (cum_statsp->pkeys == NULL)
		    {
		      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
			      SIZEOF_ATTR_CUM_STATS_PKEYS (cum_statsp->pkeys_size));
		      qo_free_attr_info (env, attr_infop);
		      return NULL;
		    }

		  assert (cum_statsp->pkeys_size <= BTREE_STATS_PKEYS_NUM);
		  /* not i: that counts the classes of the loop this one is inside (CBRD-28746) */
		  for (k = 0; k < cum_statsp->pkeys_size; k++)
		    {
		      cum_statsp->pkeys[k] = bstatsp->pkeys[k];
		    }
		}
	    }
	}
    }

  return attr_infop;
}

/* a histogram copy qo_copy_histogram_value () made, on the list its parser keeps */
struct parser_histogram_copy
{
  DB_VALUE *value;
  PARSER_HISTOGRAM_COPY *next;
};

/*
 * qo_histogram_value_equals () - whether a histogram copy holds the very bytes of a histogram blob
 *   return: true when copy is not NULL and has src's type, precision and bits
 *   copy(in): a parser-arena copy, or NULL
 *   src(in): a histogram blob, BIT or VARBIT, not NULL
 */
static bool
qo_histogram_value_equals (DB_VALUE * copy, DB_VALUE * src)
{
  const char *copy_buf, *src_buf;
  int copy_bit_len = 0, src_bit_len = 0;

  if (copy == NULL || DB_IS_NULL (copy) || DB_VALUE_DOMAIN_TYPE (copy) != DB_VALUE_DOMAIN_TYPE (src)
      || DB_VALUE_PRECISION (copy) != DB_VALUE_PRECISION (src))
    {
      return false;
    }

  copy_buf = db_get_bit (copy, &copy_bit_len);
  src_buf = db_get_bit (src, &src_bit_len);
  return (copy_buf != NULL && src_buf != NULL && copy_bit_len == src_bit_len
	  && memcmp (copy_buf, src_buf, (src_bit_len + 7) / 8) == 0);
}

/*
 * qo_copy_histogram_value () - parser-arena copy of a cached histogram blob
 *   return: the copy, or NULL when there is nothing usable to copy
 *   parser(in):
 *   src(in): DB_VALUE owned by the workspace class cache (smclass->histogram)
 *   prev(in): the copy the name carried before this optimization, or NULL
 *
 * Note: PT_NAME.histogram used to alias the cache-owned blob directly, but the cache frees the
 *	 blob on any statistics refresh or class decache (sm_get_class_with_statistics () when
 *	 the server reports newer statistics, sm_get_statistics_force (),
 *	 sm_update_statistics (), install_new_representation (), classobj_free_class ()) while
 *	 the annotation is consumed only later, by the term analysis.  A self-join's later FROM
 *	 entities re-fetch the very class the earlier entities annotated, so term selectivity
 *	 read freed memory: usually a silently wrong join selectivity, and a crash when the
 *	 block had been reused.  Copy the blob into the parser arena, whose lifetime covers the
 *	 whole optimization, so the annotation owns what it points to.  The buffer is arena
 *	 memory, so the copy carries no need_clear and is freed with the parser.
 *
 *	 Arena memory is freed only with the parser, and a replan (BIND_SENSITIVE, a plan variant)
 *	 optimizes the statement again with the same parser: a fresh copy each time would pile up
 *	 one copy per column per replan until the statement is closed.  So a copy of the very same
 *	 blob is handed out again: the one the name already carries (an earlier optimization's, or
 *	 the bind fingerprint's, both arena copies), or else one the parser made before.  The parser
 *	 keeps the list because a name does not always outlive the optimization: UPDATE and DELETE
 *	 build their SELECT anew from copies at every compilation (pt_to_upd_del_query ()).  Handing
 *	 out the same pointer also keeps the bind-term memo valid, which takes the pointer for the
 *	 histogram's identity; a changed blob still gets a new copy.
 */
static DB_VALUE *
qo_copy_histogram_value (PARSER_CONTEXT * parser, DB_VALUE * src, DB_VALUE * prev)
{
  DB_VALUE *copy;
  PARSER_HISTOGRAM_COPY *entry;
  const char *src_buf;
  char *buf;
  int bit_len = 0, size;
  DB_TYPE src_type;

  if (src == NULL || DB_IS_NULL (src))
    {
      return NULL;
    }

  src_type = DB_VALUE_DOMAIN_TYPE (src);
  if (src_type != DB_TYPE_BIT && src_type != DB_TYPE_VARBIT)
    {
      /* not a histogram blob shape; annotating nothing beats annotating a guess */
      return NULL;
    }

  src_buf = db_get_bit (src, &bit_len);
  if (src_buf == NULL || bit_len <= 0)
    {
      return NULL;
    }
  size = (bit_len + 7) / 8;

  if (qo_histogram_value_equals (prev, src))
    {
      return prev;
    }
  for (entry = parser->histogram_copies; entry != NULL; entry = entry->next)
    {
      if (qo_histogram_value_equals (entry->value, src))
	{
	  return entry->value;
	}
    }

  copy = (DB_VALUE *) parser_alloc (parser, (int) sizeof (DB_VALUE));
  buf = (char *) parser_alloc (parser, size);
  entry = (PARSER_HISTOGRAM_COPY *) parser_alloc (parser, (int) sizeof (PARSER_HISTOGRAM_COPY));
  if (copy == NULL || buf == NULL || entry == NULL)
    {
      return NULL;		/* same effect as having no histogram */
    }

  memcpy (buf, src_buf, size);
  if (src_type == DB_TYPE_BIT)
    {
      db_make_bit (copy, DB_VALUE_PRECISION (src), buf, bit_len);
    }
  else
    {
      db_make_varbit (copy, DB_VALUE_PRECISION (src), buf, bit_len);
    }

  entry->value = copy;
  entry->next = parser->histogram_copies;
  parser->histogram_copies = entry;

  return copy;
}

/*
 * qo_seg_load_histogram () - put the histogram of a segment's column on the segment's name
 *   return: nothing
 *   env(in): optimizer environment
 *   seg(in): segment
 *
 * Note: Every reader of a histogram must come through here first; without it the column looks like one that has no
 *	 histogram.  The blob is looked up again in the class cache, which may have replaced it since qo_get_attr_info ()
 *	 found it, and copied, since the cache can free it before the term analysis consumes the annotation
 *	 (qo_copy_histogram_value ()).
 */
void
qo_seg_load_histogram (QO_ENV * env, QO_SEGMENT * seg)
{
  QO_ATTR_INFO *info = QO_SEG_INFO (seg);
  HIST_STATS *hist_stats;
  int h;

  if (info == NULL || info->hist_class == NULL)
    {
      return;
    }

  hist_stats = QO_GET_HIST_STATS (info->hist_class);
  if (hist_stats != NULL && hist_stats->attr_ids != NULL)
    {
      for (h = 0; h < hist_stats->n_attrs; h++)
	{
	  if (hist_stats->attr_ids[h] == info->hist_attr_id)
	    {
	      QO_SEG_PT_NODE (seg)->info.name.histogram =
		qo_copy_histogram_value (QO_ENV_PARSER (env), hist_stats->histogram[h], info->prev_histogram);
	      break;
	    }
	}
    }
  info->hist_class = NULL;
}

/*
 * qo_get_attr_info () - Find the ATTR_STATS information about each actual
 *			 attribute that underlies this segment
 *   return: QO_ATTR_INFO *
 *   env(in): The current optimizer environment
 *   seg(in): A (pointer to) a join graph segment
 */
static QO_ATTR_INFO *
qo_get_attr_info (QO_ENV * env, QO_SEGMENT * seg)
{
  QO_NODE *nodep;
  QO_CLASS_INFO_ENTRY *class_info_entryp;
  QO_ATTR_INFO *attr_infop;
  int attr_id;
  QO_ATTR_CUM_STATS *cum_statsp;
  ATTR_STATS *attr_statsp;
  BTREE_STATS *bt_statsp;
  int n_attrs;
  const char *name;
  int n, i, j;
  int n_func_indexes;
  int n_unavail_indexes;
  SM_CLASS_CONSTRAINT *consp;
  CLASS_STATS *stats;
  HIST_STATS *hist_stats;
  bool is_reserved_name = false;

  if ((QO_SEG_PT_NODE (seg))->info.name.meta_class == PT_RESERVED)
    {
      is_reserved_name = true;
    }

  /* actual attribute name of the given segment */
  name = QO_SEG_NAME (seg);
  /* QO_NODE of the given segment */
  nodep = QO_SEG_HEAD (seg);

  if (QO_NODE_INFO (nodep) == NULL || !(QO_NODE_INFO (nodep)->info[0].normal_class))
    {
      /* if there's no class information or the class is not normal class */
      return NULL;
    }

  /* number of class information entries */
  n = QO_NODE_INFO_N (nodep);
  QO_ASSERT (env, n > 0);

  /* pointer to QO_CLASS_INFO_ENTRY[] array of the node */
  class_info_entryp = &QO_NODE_INFO (nodep)->info[0];

  /* allocate QO_ATTR_INFO within the current optimizer environment */
  attr_infop = (QO_ATTR_INFO *) malloc (sizeof (QO_ATTR_INFO));
  if (attr_infop == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (QO_ATTR_INFO));
      return NULL;
    }

  attr_infop->hist_class = NULL;
  attr_infop->hist_attr_id = -1;
  /* the copy an earlier optimization of this tree left: reused when the blob is unchanged */
  attr_infop->prev_histogram = QO_SEG_PT_NODE (seg)->info.name.histogram;

  /* initialize QO_ATTR_CUM_STATS structure of QO_ATTR_INFO */
  cum_statsp = &attr_infop->cum_stats;
  if (is_reserved_name)
    {
      cum_statsp->type = pt_Reserved_name_table[(QO_SEG_PT_NODE (seg))->info.name.reserved_id].type;
      cum_statsp->valid_limits = false;
      cum_statsp->is_indexed = true;
      cum_statsp->leafs = cum_statsp->pages = cum_statsp->height = 0;
      cum_statsp->keys = 0;
      cum_statsp->key_type = NULL;
      cum_statsp->pkeys_size = 0;
      cum_statsp->pkeys = NULL;
      attr_infop->ndv = 0;

      return attr_infop;
    }

  /* not a reserved name */
  cum_statsp->type = sm_att_type_id (class_info_entryp->mop, name);
  cum_statsp->valid_limits = false;
  cum_statsp->is_indexed = true;
  cum_statsp->leafs = cum_statsp->pages = cum_statsp->height = 0;
  cum_statsp->keys = 0;
  cum_statsp->key_type = NULL;
  cum_statsp->pkeys_size = 0;
  cum_statsp->pkeys = NULL;
  attr_infop->ndv = 0;

  /* unknown until a class's statistics record the column: a class without attribute statistics, or without this
   * attribute in them, leaves the loop below before its own reset, and the zero that parser_init_node () leaves would
   * read as "no NULL" (CBRD-28310) */
  QO_SEG_PT_NODE (seg)->info.name.histogram = NULL;
  QO_SEG_PT_NODE (seg)->info.name.null_frequency = -1.0;

  /* set the statistics from the class information(QO_CLASS_INFO_ENTRY) */
  for (i = 0; i < n; class_info_entryp++, i++)
    {
      attr_id = sm_att_id (class_info_entryp->mop, name);

      /* pointer to ATTR_STATS of CLASS_STATS of QO_CLASS_INFO_ENTRY */
      stats = QO_GET_CLASS_STATS (class_info_entryp);
      hist_stats = QO_GET_HIST_STATS (class_info_entryp);
      QO_ASSERT (env, stats != NULL);
      if (stats->attr_stats == NULL)
	{
	  /* the attribute statistics of the class were not set */
	  cum_statsp->is_indexed = false;
	  continue;
	  /* We'll consider the segment to be indexed only if all of the attributes it represents are indexed. The
	   * current optimization strategy makes it inconvenient to try to construct "mixed" (segment and index) scans
	   * of a node that represents more than one node.
	   */
	}

      /* The stats vector isn't kept in id order because of the effects of schema updates (attribute deletion, most
       * notably). We need to search it to find the stats record we're interested in. Worse, there doesn't even need to
       * be an entry for this particular attribute in the vector. If we're dealing with a class that was created after
       * the last statistics update, it won't have any information associated with it, or if we're dealing with certain
       * kinds of attributes they simply won't be recorded. In these cases we just make the best guess we can.
       */

      /* search the attribute from the class information */
      attr_statsp = stats->attr_stats;
      n_attrs = stats->n_attrs;
      for (j = 0; j < n_attrs; j++, attr_statsp++)
	{
	  if (attr_statsp->id == attr_id)
	    {
	      break;
	    }
	}
      if (j == n_attrs)
	{
	  /* attribute not found, what happens to the class attribute? */
	  cum_statsp->is_indexed = false;
	  continue;
	}

      /* set Number of Distinct Values */
      attr_infop->ndv += attr_statsp->ndv;

      /* find histogram. hist_stats->histogram[] is filled in class attribute-list order, which is
       * NOT the attr_stats order searched above (attr_stats loses id order on schema updates such
       * as column drops), so match the slot by attribute id instead of reusing that index. */
      attr_infop->hist_class = NULL;
      /* -1 until the column's slot is found: unknown, so the planner falls back to its default selectivity. 0 would
       * say the column has no NULL and make IS NULL select nothing, as with the empty histogram CREATE TABLE caches,
       * whose slots carry no attribute id (do_cache_empty_histogram (), CBRD-28310) */
      QO_SEG_PT_NODE (seg)->info.name.null_frequency = -1.0;
      if (hist_stats != NULL && hist_stats->attr_ids != NULL)
	{
	  int h;

	  for (h = 0; h < hist_stats->n_attrs; h++)
	    {
	      if (hist_stats->attr_ids[h] == attr_id)
		{
		  /* copied when a predicate needs it (qo_seg_load_histogram ()) */
		  attr_infop->hist_class = class_info_entryp;
		  attr_infop->hist_attr_id = attr_id;
		  QO_SEG_PT_NODE (seg)->info.name.null_frequency = hist_stats->null_frequency[h];
		  break;
		}
	    }
	}

      if (cum_statsp->valid_limits == false)
	{
	  /* first time */
	  cum_statsp->type = attr_statsp->type;
	  cum_statsp->valid_limits = true;
	}

      n_func_indexes = 0;
      n_unavail_indexes = 0;
      for (j = 0; j < attr_statsp->n_btstats; j++)
	{
	  if (attr_statsp->bt_stats[j].has_function == 1)
	    {
	      n_func_indexes++;
	    }
	  /* each index of the attribute: the first one's visibility counted n times made a visible index unusable
	   * when an invisible one came first, and an invisible function index is counted once (CBRD-28746) */
	  else if (!sm_is_index_visible (class_info_entryp->smclass->constraints, attr_statsp->bt_stats[j].btid))
	    {
	      n_unavail_indexes++;
	    }
	}

      if ((attr_statsp->n_btstats - (n_func_indexes + n_unavail_indexes) <= 0) || (!attr_statsp->bt_stats))
	{
	  /* the attribute does not have any usable index */
	  cum_statsp->is_indexed = false;
	  continue;
	  /* We'll consider the segment to be indexed only if all of the attributes it represents are indexed. The
	   * current optimization strategy makes it inconvenient to try to construct "mixed" (segment and index) scans
	   * of a node that represents more than one node.
	   */
	}

      /* Because we cannot know which index will be selected for this attribute when there're more than one indexes on
       * this attribute, use the statistics of the MIN keys index.
       */
      bt_statsp = &attr_statsp->bt_stats[0];
      for (j = 1; j < attr_statsp->n_btstats; j++)
	{
	  if (bt_statsp->keys > attr_statsp->bt_stats[j].keys)
	    {
	      bt_statsp = &attr_statsp->bt_stats[j];
	    }
	}

      if (QO_NODE_ENTITY_SPEC (nodep)->info.spec.only_all == PT_ALL)
	{
	  /* class hierarchy spec for example: select ... from all p */

	  /* check index uniqueness */
	  for (consp = sm_class_constraints (class_info_entryp->mop); consp; consp = consp->next)
	    {
	      if (SM_IS_CONSTRAINT_UNIQUE_FAMILY (consp->type) && BTID_IS_EQUAL (&bt_statsp->btid, &consp->index_btid))
		{
		  break;
		}
	    }

	  if (consp && consp->index_status == SM_NORMAL_INDEX)	/* is unique index */
	    {
	      /* is class hierarchy index: set unique index statistics */
	      cum_statsp->leafs = bt_statsp->leafs;
	      cum_statsp->pages = bt_statsp->pages;
	      cum_statsp->height = bt_statsp->height;
	      cum_statsp->keys = bt_statsp->keys;
	      cum_statsp->key_type = bt_statsp->key_type;
	      cum_statsp->pkeys_size = bt_statsp->pkeys_size;
	      /* alloc pkeys[] within the current optimizer environment */
	      if (cum_statsp->pkeys != NULL)
		{
		  free_and_init (cum_statsp->pkeys);	/* free alloced */
		}
	      cum_statsp->pkeys = (INT64 *) malloc (SIZEOF_ATTR_CUM_STATS_PKEYS (cum_statsp->pkeys_size));
	      if (cum_statsp->pkeys == NULL)
		{
		  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
			  SIZEOF_ATTR_CUM_STATS_PKEYS (cum_statsp->pkeys_size));
		  qo_free_attr_info (env, attr_infop);
		  return NULL;
		}

	      assert (cum_statsp->pkeys_size <= BTREE_STATS_PKEYS_NUM);
	      for (j = 0; j < cum_statsp->pkeys_size; j++)
		{
		  cum_statsp->pkeys[j] = bt_statsp->pkeys[j];
		}

	      /* immediately return the allocated QO_ATTR_INFO */
	      return attr_infop;
	    }
	}

      /* keep cumulative totals of index statistics */
      cum_statsp->leafs += bt_statsp->leafs;
      cum_statsp->pages += bt_statsp->pages;
      /* Assume that the key distributions overlap here, so that the number of distinct keys in all of the attributes
       * equal to the maximum number of distinct keys in any one of the attributes. This is probably not far from the
       * truth; it is almost certainly a better guess than assuming that all key ranges are distinct.
       */
      cum_statsp->height = MAX (cum_statsp->height, bt_statsp->height);
      if (cum_statsp->pkeys_size == 0 ||	/* the first found */
	  cum_statsp->keys < bt_statsp->keys)
	{
	  cum_statsp->keys = bt_statsp->keys;
	  cum_statsp->key_type = bt_statsp->key_type;
	  cum_statsp->pkeys_size = bt_statsp->pkeys_size;
	  /* alloc pkeys[] within the current optimizer environment */
	  if (cum_statsp->pkeys)
	    {
	      free_and_init (cum_statsp->pkeys);
	    }
	  cum_statsp->pkeys = (INT64 *) malloc (SIZEOF_ATTR_CUM_STATS_PKEYS (cum_statsp->pkeys_size));
	  if (cum_statsp->pkeys == NULL)
	    {
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
		      SIZEOF_ATTR_CUM_STATS_PKEYS (cum_statsp->pkeys_size));
	      qo_free_attr_info (env, attr_infop);
	      return NULL;
	    }

	  assert (cum_statsp->pkeys_size <= BTREE_STATS_PKEYS_NUM);
	  for (j = 0; j < cum_statsp->pkeys_size; j++)
	    {
	      cum_statsp->pkeys[j] = bt_statsp->pkeys[j];
	    }
	}

    }				/* for (i = 0; i < n; ...) */

  /* return the allocated QO_ATTR_INFO */
  return attr_infop;
}

/*
 * qo_free_attr_info () - Free the vector and any internally allocated
 *			  structures
 *   return: nothing
 *   env(in): The current optimizer environment
 *   info(in): A pointer to a previously allocated info vector
 */
static void
qo_free_attr_info (QO_ENV * env, QO_ATTR_INFO * info)
{
  QO_ATTR_CUM_STATS *cum_statsp;

  if (info)
    {
      cum_statsp = &info->cum_stats;
      if (cum_statsp->pkeys)
	{
	  free_and_init (cum_statsp->pkeys);
	}
      free_and_init (info);
    }
}

/*
 * qo_get_index_info () - Get index statistical information
 *   return:
 *   env(in): The current optimizer environment
 *   node(in): A join graph node
 */
static void
qo_get_index_info (QO_ENV * env, QO_NODE * node)
{
  QO_NODE_INDEX *node_indexp;
  QO_NODE_INDEX_ENTRY *ni_entryp;
  QO_INDEX_ENTRY *index_entryp;
  QO_ATTR_CUM_STATS *cum_statsp;
  QO_SEGMENT *segp;
  QO_NODE *seg_node;
  QO_CLASS_INFO_ENTRY *class_info_entryp = NULL;
  const char *name;
  int attr_id, n_attrs;
  ATTR_STATS *attr_statsp;
  BTREE_STATS *bt_statsp;
  int i, j, k;
  CLASS_STATS *stats;

  /* pointer to QO_NODE_INDEX structure of QO_NODE */
  node_indexp = QO_NODE_INDEXES (node);

  /* for each index list(linked list of QO_INDEX_ENTRY) rooted at the node (all elements of QO_NODE_INDEX_ENTRY[]
   * array) */
  for (i = 0, ni_entryp = QO_NI_ENTRY (node_indexp, 0); i < QO_NI_N (node_indexp); i++, ni_entryp++)
    {
      cum_statsp = &(ni_entryp)->cum_stats;
      cum_statsp->is_indexed = true;

      /* The linked list of QO_INDEX_ENTRY was built by 'qo_find_node_index()' function. It is the list of compatible
       * indexes under class hierarchy.
       */
      /* for each index entry(QO_INDEX_ENTRY) on the list, acquire the statistics and cumulate them */
      for (j = 0, index_entryp = (ni_entryp)->head; index_entryp != NULL; j++, index_entryp = index_entryp->next)
	{
	  /* The index information is associated with the first attribute of index keys in the case of multi-column
	   * index and 'seg_idx[]' array of QO_INDEX_ENTRY structure was built by 'qo_find_index_seg_and_term()'
	   * function to keep the order of index key attributes. So, 'seg_idx[0]' is the right segment denoting the
	   * attribute that contains the index statistics that we want to get. If seg_idx[0] is null (-1), then the
	   * name of the first attribute is taken from index_entryp->statistics_attribute_name
	   */
	  segp = NULL;
	  for (k = 0; k < index_entryp->nsegs; k++)
	    {
	      if (index_entryp->seg_idxs[k] != -1)
		{
		  segp = QO_ENV_SEG (env, (index_entryp->seg_idxs[k]));

		  if (segp != NULL)
		    {
		      break;
		    }
		}
	    }

	  if (segp == NULL)
	    {
	      index_entryp->key_type = NULL;
	      continue;
	    }

	  /* QO_NODE of the given segment */
	  seg_node = QO_SEG_HEAD (segp);

	  if (k == 0)
	    {
	      /* actual attribute name of the given segment */
	      name = QO_SEG_NAME (segp);
	    }
	  else
	    {
	      /* actual attribute name of the given segment */
	      name = index_entryp->statistics_attribute_name;
	    }

	  /* pointer to QO_CLASS_INFO_ENTRY[] array of the node */
	  class_info_entryp = &QO_NODE_INFO (seg_node)->info[j];

	  /* pointer to ATTR_STATS of CLASS_STATS of QO_CLASS_INFO_ENTRY */
	  stats = QO_GET_CLASS_STATS (class_info_entryp);
	  QO_ASSERT (env, stats != NULL);

	  /* search the attribute from the class information */
	  attr_statsp = stats->attr_stats;
	  n_attrs = stats->n_attrs;

	  if (!index_entryp->is_func_index)
	    {
	      attr_id = sm_att_id (class_info_entryp->mop, name);
	    }
	  else
	    {
	      /* function index with the function expression as the first attribute */
	      attr_id = index_entryp->constraints->attributes[0]->id;
	    }

	  for (k = 0; k < n_attrs; k++, attr_statsp++)
	    {
	      if (attr_statsp->id == attr_id)
		{
		  break;
		}
	    }

	  index_entryp->key_type = NULL;
	  if (k >= n_attrs)	/* not found */
	    {
	      attr_statsp = NULL;
	      continue;
	    }

	  if (cum_statsp->valid_limits == false)
	    {
	      /* first time */
	      cum_statsp->type = attr_statsp->type;
	      cum_statsp->valid_limits = true;
	    }

	  /* find the index that we are interesting within BTREE_STATS[] array */
	  bt_statsp = attr_statsp->bt_stats;
	  for (k = 0; k < attr_statsp->n_btstats; k++, bt_statsp++)
	    {
	      if (BTID_IS_EQUAL (&bt_statsp->btid, &(index_entryp->constraints->index_btid)))
		{
		  if (!index_entryp->is_func_index || bt_statsp->has_function == 1)
		    {
		      index_entryp->key_type = bt_statsp->key_type;
		      break;
		    }
		}
	    }			/* for (k = 0, ...) */

	  if (k == attr_statsp->n_btstats)
	    {
	      /* cannot find index in this attribute. what happens? */
	      continue;
	    }

	  if (QO_NODE_ENTITY_SPEC (node)->info.spec.only_all == PT_ALL)
	    {
	      /* class hierarchy spec for example: select ... from all p */

	      /* check index uniqueness */
	      if (SM_IS_CONSTRAINT_UNIQUE_FAMILY (index_entryp->constraints->type))
		{
		  /* is class hierarchy index: set unique index statistics */
		  cum_statsp->leafs = bt_statsp->leafs;
		  cum_statsp->pages = bt_statsp->pages;
		  cum_statsp->height = bt_statsp->height;
		  cum_statsp->keys = bt_statsp->keys;
		  cum_statsp->key_type = bt_statsp->key_type;
		  cum_statsp->pkeys_size = bt_statsp->pkeys_size;
		  /* alloc pkeys[] within the current optimizer environment */
		  if (cum_statsp->pkeys)
		    {
		      free_and_init (cum_statsp->pkeys);
		    }
		  cum_statsp->pkeys = (INT64 *) malloc (SIZEOF_ATTR_CUM_STATS_PKEYS (cum_statsp->pkeys_size));
		  if (cum_statsp->pkeys == NULL)
		    {
		      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
			      SIZEOF_ATTR_CUM_STATS_PKEYS (cum_statsp->pkeys_size));
		      return;	/* give up */
		    }

		  assert (cum_statsp->pkeys_size <= BTREE_STATS_PKEYS_NUM);
		  for (k = 0; k < cum_statsp->pkeys_size; k++)
		    {
		      cum_statsp->pkeys[k] = bt_statsp->pkeys[k];
		    }

		  /* immediately finish getting index statistics */
		  break;	/* for (j = 0, ... ) */
		}
	    }

	  /* keep cumulative totals of index statistics */
	  cum_statsp->leafs += bt_statsp->leafs;
	  cum_statsp->pages += bt_statsp->pages;
	  /* Assume that the key distributions overlap here, so that the number of distinct keys in all of the
	   * attributes equal to the maximum number of distinct keys in any one of the attributes. This is probably not
	   * far from the truth; it is almost certainly a better guess than assuming that all key ranges are distinct.
	   */
	  cum_statsp->height = MAX (cum_statsp->height, bt_statsp->height);
	  if (cum_statsp->pkeys_size == 0 ||	/* the first found */
	      cum_statsp->keys < bt_statsp->keys)
	    {
	      cum_statsp->keys = bt_statsp->keys;
	      cum_statsp->key_type = bt_statsp->key_type;
	      cum_statsp->pkeys_size = bt_statsp->pkeys_size;
	      /* alloc pkeys[] within the current optimizer environment */
	      if (cum_statsp->pkeys)
		{
		  free_and_init (cum_statsp->pkeys);
		}
	      cum_statsp->pkeys = (INT64 *) malloc (SIZEOF_ATTR_CUM_STATS_PKEYS (cum_statsp->pkeys_size));
	      if (cum_statsp->pkeys == NULL)
		{
		  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
			  SIZEOF_ATTR_CUM_STATS_PKEYS (cum_statsp->pkeys_size));
		  return;	/* give up */
		}

	      assert (cum_statsp->pkeys_size <= BTREE_STATS_PKEYS_NUM);
	      for (k = 0; k < cum_statsp->pkeys_size; k++)
		{
		  cum_statsp->pkeys[k] = bt_statsp->pkeys[k];
		}
	    }
	}			/* for (j = 0, ... ) */
    }				/* for (i = 0, ...) */
}

/*
 * qo_free_node_index_info () - Free the vector and any internally allocated
 *				structures
 *   return: nothing
 *   env(in): The current optimizer environment
 *   node_indexp(in): A pointer to QO_NODE_INDEX structure of QO_NODE
 */
static void
qo_free_node_index_info (QO_ENV * env, QO_NODE_INDEX * node_indexp)
{
  QO_NODE_INDEX_ENTRY *ni_entryp;
  QO_ATTR_CUM_STATS *cum_statsp;
  int i;

  if (node_indexp)
    {
      /* for each index list(linked list of QO_INDEX_ENTRY) rooted at the node (all elements of QO_NODE_INDEX_ENTRY[]
       * array) */
      for (i = 0, ni_entryp = QO_NI_ENTRY (node_indexp, 0); i < QO_NI_N (node_indexp); i++, ni_entryp++)
	{
	  cum_statsp = &(ni_entryp)->cum_stats;
	  if (cum_statsp->pkeys)
	    {
	      free_and_init (cum_statsp->pkeys);
	    }
	}

      free_and_init (node_indexp);
    }
}

/*
 * qo_data_compare () -
 *   return: 1, 0, -1
 *   data1(in):
 *   data2(in):
 *   type(in):
 *
 * Note: This is a simplified function that works with DB_DATA
 *      instead of DB_VALUE, which is the same function of 'qst_data_compare()'.
 */
static int
qo_data_compare (DB_DATA * data1, DB_DATA * data2, DB_TYPE type)
{
  int result;

  switch (type)
    {
    case DB_TYPE_INTEGER:
      result = (data1->i < data2->i) ? -1 : ((data1->i > data2->i) ? 1 : 0);
      break;
    case DB_TYPE_SHORT:
      result = ((data1->sh < data2->sh) ? -1 : ((data1->sh > data2->sh) ? 1 : 0));
      break;
    case DB_TYPE_BIGINT:
      result = ((data1->bigint < data2->bigint) ? -1 : ((data1->bigint > data2->bigint) ? 1 : 0));
      break;
    case DB_TYPE_FLOAT:
      result = (data1->f < data2->f) ? -1 : ((data1->f > data2->f) ? 1 : 0);
      break;
    case DB_TYPE_DOUBLE:
      result = (data1->d < data2->d) ? -1 : ((data1->d > data2->d) ? 1 : 0);
      break;
    case DB_TYPE_DATE:
      result = ((data1->date < data2->date) ? -1 : ((data1->date > data2->date) ? 1 : 0));
      break;
    case DB_TYPE_TIME:
      result = ((data1->time < data2->time) ? -1 : ((data1->time > data2->time) ? 1 : 0));
      break;

    case DB_TYPE_TIMESTAMPLTZ:
    case DB_TYPE_TIMESTAMP:
      result = ((data1->utime < data2->utime) ? -1 : ((data1->utime > data2->utime) ? 1 : 0));
      break;
    case DB_TYPE_TIMESTAMPTZ:
      result = ((data1->timestamptz.timestamp < data2->timestamptz.timestamp)
		? -1 : ((data1->timestamptz.timestamp > data2->timestamptz.timestamp) ? 1 : 0));
      break;
    case DB_TYPE_DATETIMELTZ:
    case DB_TYPE_DATETIME:
      if (data1->datetime.date < data2->datetime.date)
	{
	  result = -1;
	}
      else if (data1->datetime.date > data2->datetime.date)
	{
	  result = 1;
	}
      else if (data1->datetime.time < data2->datetime.time)
	{
	  result = -1;
	}
      else if (data1->datetime.time > data2->datetime.time)
	{
	  result = 1;
	}
      else
	{
	  result = 0;
	}
      break;
    case DB_TYPE_DATETIMETZ:
      if (data1->datetimetz.datetime.date < data2->datetimetz.datetime.date)
	{
	  result = -1;
	}
      else if (data1->datetimetz.datetime.date > data2->datetimetz.datetime.date)
	{
	  result = 1;
	}
      else if (data1->datetimetz.datetime.time < data2->datetimetz.datetime.time)
	{
	  result = -1;
	}
      else if (data1->datetimetz.datetime.time > data2->datetimetz.datetime.time)
	{
	  result = 1;
	}
      else
	{
	  result = 0;
	}
      break;
    case DB_TYPE_MONETARY:
      result = ((data1->money.amount < data2->money.amount)
		? -1 : ((data1->money.amount > data2->money.amount) ? 1 : 0));
      break;
    default:
      /* not numeric type */
      result = 0;
      break;
    }

  return result;
}

/*
 * qo_estimate_statistics () - Make a wild-ass guess at the appropriate
 *			       statistics for this class.  The statistics
 *			       manager doesn't know anything about this class,
 *			       so we're on our own.
 *   return: nothing
 *   class_mop(in): The mop of the class whose statistics need to be
                    fabricated
 *   statblock(in): The CLASS_STATS structure to be populated
 */
static void
qo_estimate_statistics (MOP class_mop, CLASS_STATS * statblock)
{
  /*
   * It would be nice if we could the get the actual number of pages
   * allocated for the class; at least then we could make some sort of
   * realistic guess at the upper bound of the number of objects (we
   * can already figure out the "average" size of an object).
   *
   * Really, the statistics manager ought to be doing this on its own.
   */

  statblock->heap_num_pages = NOMINAL_HEAP_SIZE (class_mop);
  statblock->heap_num_objects = ((INT64) statblock->heap_num_pages * DB_PAGESIZE) / NOMINAL_OBJECT_SIZE (class_mop);

}

/*
 * qo_env_new () -
 *   return:
 *   parser(in):
 *   query(in):
 */
static QO_ENV *
qo_env_new (PARSER_CONTEXT * parser, PT_NODE * query)
{
  QO_ENV *env;
  PT_NODE *spec;

  env = (QO_ENV *) malloc (sizeof (QO_ENV));
  if (env == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (QO_ENV));
      return NULL;
    }

  env->parser = parser;
  env->pt_tree = query;
  env->nsegs = 0;
  env->nnodes = 0;
  env->nedges = 0;
  env->neqclasses = 0;
  env->nterms = 0;
  env->nsubqueries = 0;
  env->npartitions = 0;
  env->final_plan = NULL;
  env->segs = NULL;
  env->nodes = NULL;
  env->eqclasses = NULL;
  env->terms = NULL;
  env->subqueries = NULL;
  env->partitions = NULL;
  bitset_init (&(env->final_segs), env);
  env->tmp_bitset = NULL;
  env->implied_pairs = NULL;
  env->bail_out = 0;
  env->planner = NULL;
  env->alt_plan = NULL;
  env->alt_planner = NULL;
  env->dump_enable = prm_get_bool_value (PRM_ID_QO_DUMP);
  env->serial_level = -1;
  env->reads_list_in_order = -1;
  bitset_init (&(env->fake_terms), env);
  bitset_init (&QO_ENV_SORT_LIMIT_NODES (env), env);
  db_make_null (&QO_ENV_LIMIT_VALUE (env));
  env->limit_guessed = false;
  env->limit_guess_priced = false;

  assert (query->node_type == PT_SELECT);
  if (PT_SELECT_INFO_IS_FLAGED (query, PT_SELECT_INFO_COLS_SCHEMA)
      || PT_SELECT_INFO_IS_FLAGED (query, PT_SELECT_FULL_INFO_COLS_SCHEMA) || query->flag.is_system_generated_stmt
      || ((spec = query->info.query.q.select.from) != NULL && spec->info.spec.derived_table_type == PT_IS_SHOWSTMT))
    {
      env->plan_dump_enabled = false;
    }
  else
    {
      env->plan_dump_enabled = true;
    }
  env->multi_range_opt_candidate = false;
  env->sel_hist_used = false;
  env->sel_hist_fallback = false;
  env->fk_join_info = NULL;
  env->n_fk_join_info = 0;
  env->detached_links = NULL;

  return env;
}

#if 0
/*
 * qo_malloc () - Try to allocate the requested number of bytes.  If that
 *                fails, throw to some enclosing unwind-protect handler
 *   return: void *
 *   env(in): The optimizer environment from which the request is issued
 *   size(in): The number of bytes requested
 *   file(in): The file from which qo_malloc() was called
 *   line(in): The line number of from which qo_malloc() was called
 */
void *
qo_malloc (QO_ENV * env, unsigned size, const char *file, int line)
{
  void *p;

  p = malloc (size);
  if (p == NULL)
    {
      longjmp (env->catch, 1);
    }
  return p;

}
#endif

/*
 * qo_abort () -
 *   return:
 *   env(in):
 *   file(in):
 *   line(in):
 */
void
qo_abort (QO_ENV * env, const char *file, int line)
{
  QO_DETACHED_LINK *link;

  er_set (ER_WARNING_SEVERITY, file, line, ER_FAILED_ASSERTION, 1, "false");

  /* the statement runs without a plan from here: give it back the tree as it was. The frames that
   * cut these links are not unwound yet, and will never run their own restore */
  for (link = env->detached_links; link != NULL; link = link->prev)
    {
      *link->slot = link->saved;
    }
  env->detached_links = NULL;

  longjmp (env->catch_, 2);
}

/*
 * qo_detach_link () - cut a parse tree link for the moment
 *   return:
 *   env(in):
 *   link(out): the record of the cut, in the frame of the caller
 *   slot(in/out): the link
 *
 * Note: the optimizer cuts the next link of a conjunct to look at that conjunct alone, and a failed
 *	 assertion beneath (QO_ASSERT, QO_ABORT) jumps out past the statement that would put the link
 *	 back. The statement then ran without a plan and without the conjuncts after the cut. A link
 *	 cut where qo_abort() may be reached before it is put back is to be cut here.
 */
void
qo_detach_link (QO_ENV * env, QO_DETACHED_LINK * link, PT_NODE ** slot)
{
  link->slot = slot;
  link->saved = *slot;
  link->prev = env->detached_links;
  env->detached_links = link;

  *slot = NULL;
}

/*
 * qo_reattach_link () - put back the link qo_detach_link () cut last
 *   return:
 *   env(in):
 *   link(in):
 */
void
qo_reattach_link (QO_ENV * env, QO_DETACHED_LINK * link)
{
  assert (env->detached_links == link);

  *link->slot = link->saved;
  env->detached_links = link->prev;
}

/*
 * qo_env_free () -
 *   return:
 *   env(in):
 */
void
qo_env_free (QO_ENV * env)
{
  if (env)
    {
      int i;

      /*
       * Be sure to use Nnodes, Nterms, and Nsegs as the loop limits in
       * the code below, because those are the sizes of the allocated
       * arrays; nnodes, nterms, and nsegs are the extents of those
       * arrays that were actually used, but the entries past those
       * extents need to be cleaned up too.
       */

      if (env->segs)
	{
	  for (i = 0; i < env->Nsegs; ++i)
	    {
	      qo_seg_free (QO_ENV_SEG (env, i));
	    }
	  free_and_init (env->segs);
	}

      if (env->nodes)
	{
	  for (i = 0; i < env->Nnodes; ++i)
	    {
	      qo_node_free (QO_ENV_NODE (env, i));
	    }
	  free_and_init (env->nodes);
	}

      if (env->eqclasses)
	{
	  for (i = 0; i < env->neqclasses; ++i)
	    {
	      qo_eqclass_free (QO_ENV_EQCLASS (env, i));
	    }
	  free_and_init (env->eqclasses);
	}

      if (env->terms)
	{
	  for (i = 0; i < env->Nterms; ++i)
	    {
	      qo_term_free (QO_ENV_TERM (env, i));
	    }
	  free_and_init (env->terms);
	}

      /* Scratch pairs buffer that survived a longjmp out of qo_generate_implied_join_terms(). */
      if (env->implied_pairs)
	{
	  free_and_init (env->implied_pairs);
	}

      if (env->partitions)
	{
	  for (i = 0; i < env->npartitions; ++i)
	    {
	      qo_partition_free (QO_ENV_PARTITION (env, i));
	    }
	  free_and_init (env->partitions);
	}

      if (env->subqueries)
	{
	  for (i = 0; i < env->nsubqueries; ++i)
	    {
	      qo_subquery_free (&env->subqueries[i]);
	    }
	  free_and_init (env->subqueries);
	}

      if (env->fk_join_info)
	{
	  for (i = 0; i < env->n_fk_join_info; ++i)
	    {
	      free_and_init (env->fk_join_info[i].fk_col_segs);
	      free_and_init (env->fk_join_info[i].col_eqclasses);
	      free_and_init (env->fk_join_info[i].col_terms);
	    }
	  free_and_init (env->fk_join_info);
	}

      bitset_delset (&(env->final_segs));
      bitset_delset (&(env->fake_terms));
      bitset_delset (&QO_ENV_SORT_LIMIT_NODES (env));
      pr_clear_value (&QO_ENV_LIMIT_VALUE (env));

      if (env->alt_plan != NULL || env->alt_planner != NULL)
	{
	  qo_planner_discard_candidate (env->alt_plan, env->alt_planner);
	  env->alt_plan = NULL;
	  env->alt_planner = NULL;
	}

      if (env->planner)
	{
	  qo_planner_free (env->planner);
	}

      free_and_init (env);
    }
}

/*
 * qo_exchange () -
 *   return:
 *   t0(in):
 *   t1(in):
 */
static void
qo_exchange (QO_TERM * t0, QO_TERM * t1)
{

  /*
   * 'env' attribute is the same in both, don't bother with it.
   */
  TERMCLASS_EXCHANGE (t0->term_class, t1->term_class);
  BITSET_EXCHANGE (t0->nodes, t1->nodes);
  BITSET_EXCHANGE (t0->segments, t1->segments);
  DOUBLE_EXCHANGE (t0->selectivity, t1->selectivity);
  INT_EXCHANGE (t0->rank, t1->rank);
  PT_NODE_EXCHANGE (t0->pt_expr, t1->pt_expr);
  INT_EXCHANGE (t0->location, t1->location);
  BITSET_EXCHANGE (t0->subqueries, t1->subqueries);
  JOIN_TYPE_EXCHANGE (t0->join_type, t1->join_type);
  INT_EXCHANGE (t0->can_use_index, t1->can_use_index);
  SEGMENTPTR_EXCHANGE (t0->index_seg[0], t1->index_seg[0]);
  SEGMENTPTR_EXCHANGE (t0->index_seg[1], t1->index_seg[1]);
  SEGMENTPTR_EXCHANGE (t0->seg, t1->seg);
  SEGMENTPTR_EXCHANGE (t0->oid_seg, t1->oid_seg);
  NODEPTR_EXCHANGE (t0->head, t1->head);
  NODEPTR_EXCHANGE (t0->tail, t1->tail);
  EQCLASSPTR_EXCHANGE (t0->eqclass, t1->eqclass);
  SEGMENTPTR_EXCHANGE (t0->nominal_seg, t1->nominal_seg);
  FLAG_EXCHANGE (t0->flag, t1->flag);
  INT_PTR_EXCHANGE (t0->multi_col_segs, t1->multi_col_segs);
  INT_EXCHANGE (t0->multi_col_cnt, t1->multi_col_cnt);
  INT_EXCHANGE (t0->pred_order, t1->pred_order);
  /*
   * DON'T exchange the 'idx' values!
   */
}

/*
 * qo_sort_edges_by_selectivity () - sort the join terms (the edge zone) on selectivity as descending order
 *   return: void
 *   env(in):
 */
static void
qo_sort_edges_by_selectivity (QO_ENV * env)
{
  int t1, t2;
  QO_TERM *term1, *term2;

  for (t1 = 0; t1 < env->nedges - 1; t1++)
    {
      term1 = QO_ENV_TERM (env, t1);
      for (t2 = t1 + 1; t2 < env->nedges; t2++)
	{
	  term2 = QO_ENV_TERM (env, t2);
	  if (QO_TERM_SELECTIVITY (term1) < QO_TERM_SELECTIVITY (term2))
	    {
	      qo_exchange (term1, term2);
	    }
	}
    }
}

/*
 * qo_discover_edges () -
 *   return:
 *   env(in):
 */
static void
qo_discover_edges (QO_ENV * env)
{
  int i, j, n;
  QO_TERM *term, *edge, *edge2;
  QO_NODE *node;
  PT_NODE *pt_expr;
  int t;
  BITSET_ITERATOR iter;
  BITSET direct_nodes;
  int t1, t2;
  QO_TERM *term1, *term2;

  bitset_init (&direct_nodes, env);

  i = 0;
  n = env->nterms;

  while (i < n)
    {
      term = QO_ENV_TERM (env, i);
      if (QO_IS_EDGE_TERM (term))
	{
	  env->nedges++;
	  i++;
	}
      else
	{
	  if (i < --n)
	    {
	      /*
	       * Exchange the terms at the two boundaries.  This moves
	       * a known non-edge up to just below the section of other
	       * non-edge terms, and moves a term of unknown "edgeness"
	       * down to just above the section of known edges.  Leave
	       * the bottom boundary alone, but move the upper boundary
	       * down one notch.
	       */
	      qo_exchange (QO_ENV_TERM (env, i), QO_ENV_TERM (env, n));
	    }
	}
    }

  qo_sort_edges_by_selectivity (env);
  /* sort sarg-term on pred_order desc, selectivity asc */
  for (t1 = i; t1 < env->nterms - 1; t1++)
    {
      term1 = QO_ENV_TERM (env, t1);
      for (t2 = t1 + 1; t2 < env->nterms; t2++)
	{
	  term2 = QO_ENV_TERM (env, t2);

	  if (QO_TERM_PRED_ORDER (term1) < QO_TERM_PRED_ORDER (term2))
	    {
	      qo_exchange (term1, term2);
	    }
	  else if ((QO_TERM_PRED_ORDER (term1) == QO_TERM_PRED_ORDER (term2))
		   && (QO_TERM_SELECTIVITY (term1) > QO_TERM_SELECTIVITY (term2)))
	    {
	      qo_exchange (term1, term2);
	    }
	}
    }

  for (n = env->nterms; i < n; i++)
    {
      term = QO_ENV_TERM (env, i);
      if (QO_TERM_CLASS (term) == QO_TC_SARG)
	{
	  QO_ASSERT (env, bitset_cardinality (&(QO_TERM_NODES (term))) == 1);
	  qo_node_add_sarg (QO_ENV_NODE (env, bitset_first_member (&(QO_TERM_NODES (term)))), term);
	}
    }

  /*
   * Check some invariants.  If something has gone wrong during the
   * discovery phase to violate these invariants, it will mean certain
   * death for later phases, so we need to discover it now while it's
   * convenient.
   */
  for (i = 0, n = env->nedges; i < n; i++)
    {
      edge = QO_ENV_TERM (env, i);
      QO_ASSERT (env, QO_TERM_HEAD (edge) != NULL);
      QO_ASSERT (env, QO_TERM_TAIL (edge) != NULL);

      if (QO_TERM_JOIN_TYPE (edge) != JOIN_INNER && QO_TERM_CLASS (edge) != QO_TC_JOIN)
	{
	  for (j = 0; j < n; j++)
	    {
	      edge2 = QO_ENV_TERM (env, j);
	      if (i != j && bitset_is_equivalent (&(QO_TERM_NODES (edge)), &(QO_TERM_NODES (edge2))))
		{
		  QO_TERM_JOIN_TYPE (edge2) = QO_TERM_JOIN_TYPE (edge);
		}
	    }
	}

      pt_expr = QO_TERM_PT_EXPR (edge);

      /* check for always true transitive join term */
      if (pt_expr && PT_EXPR_INFO_IS_FLAGED (pt_expr, PT_EXPR_INFO_TRANSITIVE))
	{
	  BITSET_CLEAR (direct_nodes);

	  for (j = 0; j < n; j++)
	    {
	      edge2 = QO_ENV_TERM (env, j);
	      if (bitset_intersects (&(QO_TERM_NODES (edge2)), &(QO_TERM_NODES (edge))))
		{
		  bitset_union (&direct_nodes, &(QO_TERM_NODES (edge2)));
		}
	    }			/* for (j = 0; ...) */

	  /* check for direct connected nodes */
	  for (t = bitset_iterate (&direct_nodes, &iter); t != -1; t = bitset_next_member (&iter))
	    {
	      node = QO_ENV_NODE (env, t);
	      if (!QO_NODE_SARGABLE (node))
		{
		  break;	/* give up */
		}
	    }

	  /* found dummy join edge. it is used for planning only */
	  if (t == -1)
	    {
	      QO_TERM_CLASS (edge) = QO_TC_DUMMY_JOIN;

	      /* keep out from m-join edge */
	      QO_TERM_CLEAR_FLAG (edge, QO_TERM_MERGEABLE_EDGE);
	    }
	}
    }

  bitset_delset (&direct_nodes);
}

/*
 * qo_get_null_suppliers_of_nodes () - Collect every preceding outer join on_node that
 *   can null-pad a node in REFS: a LEFT OUTER on_node that is itself in REFS,
 *   or a RIGHT/FULL OUTER on_node whose own outer_dep_set holds a node in REFS.
 *   The RIGHT/FULL OUTER check also reads a path node in REFS as the head node of its path.
 *   env(in):
 *   node(in): on_node whose ON clause reads REFS; NULL for a WHERE term (no location bound)
 *   refs(in): nodes read by NODE's ON clause or by one of its terms
 *   suppliers(out): caller-initialized bitset; this adds the index of each
 *	  such outer join on_node to it.
 *
 * Note: Built from REFS and node join types, not from NODE's own
 *   QO_NODE_OUTER_DEP_SET, which add_hint() also fills for ORDERED/LEADING.
 *   The RIGHT/FULL OUTER check still reads k_node's QO_NODE_OUTER_DEP_SET,
 *   so a node an ORDERED/LEADING hint put there can also count as a supplier.
 */
static void
qo_get_null_suppliers_of_nodes (QO_ENV * env, QO_NODE * node, BITSET * refs, BITSET * suppliers)
{
  int k;
  QO_NODE *k_node;
  bool null_supplies;
  BITSET path_refs;
  BITSET *right_refs = refs;

  bitset_init (&path_refs, env);
  if (qo_refs_path_node (env, refs))
    {
      bitset_assign (&path_refs, refs);
      qo_add_path_head_nodes (env, &path_refs);
      right_refs = &path_refs;
    }

  for (k = 1; k < env->nnodes; k++)
    {
      k_node = QO_ENV_NODE (env, k);
      if (node != NULL && (k_node == node || QO_NODE_LOCATION (k_node) >= QO_NODE_LOCATION (node)))
	{
	  continue;
	}

      null_supplies = false;
      if (QO_NODE_PT_JOIN_TYPE (k_node) == PT_JOIN_LEFT_OUTER)
	{
	  null_supplies = BITSET_MEMBER (*refs, k);
	}
      else if (QO_NODE_PT_JOIN_TYPE (k_node) == PT_JOIN_RIGHT_OUTER
	       || QO_NODE_PT_JOIN_TYPE (k_node) == PT_JOIN_FULL_OUTER)
	{
	  null_supplies = bitset_intersects (right_refs, &(QO_NODE_OUTER_DEP_SET (k_node)));
	}

      if (null_supplies)
	{
	  bitset_add (suppliers, k);
	}
    }

  bitset_delset (&path_refs);
}

/*
 * qo_refs_path_node () - Check whether REFS holds a path node.
 *   return: true if a node in REFS is a path entity
 *   env(in):
 *   refs(in):
 */
static bool
qo_refs_path_node (QO_ENV * env, BITSET * refs)
{
  BITSET_ITERATOR iter;
  int n;

  for (n = bitset_iterate (refs, &iter); n != -1; n = bitset_next_member (&iter))
    {
      if (QO_NODE_LOCATION (QO_ENV_NODE (env, n)) < 0)
	{
	  return true;
	}
    }

  return false;
}

/*
 * qo_add_path_head_nodes () - Add to NODES the head node of every path term whose tail is in NODES,
 *   repeated until nested paths reach their first head.
 *   return: void
 *   env(in):
 *   nodes(in/out):
 */
static void
qo_add_path_head_nodes (QO_ENV * env, BITSET * nodes)
{
  QO_TERM *term;
  int i, head_idx;
  bool changed;

  do
    {
      changed = false;
      for (i = 0; i < env->nterms; i++)
	{
	  term = QO_ENV_TERM (env, i);
	  if (QO_TERM_CLASS (term) != QO_TC_PATH || !BITSET_MEMBER (*nodes, QO_NODE_IDX (QO_TERM_TAIL (term))))
	    {
	      continue;
	    }

	  head_idx = QO_NODE_IDX (QO_TERM_HEAD (term));
	  if (!BITSET_MEMBER (*nodes, head_idx))
	    {
	      bitset_add (nodes, head_idx);
	      changed = true;
	    }
	}
    }
  while (changed);
}

/*
 * qo_get_on_cond_null_suppliers () - qo_get_null_suppliers_of_nodes () over every node
 *   NODE's ON clause reads, except NODE itself.
 *   env(in):
 *   node(in):
 *   suppliers(out): caller-initialized bitset
 */
static void
qo_get_on_cond_null_suppliers (QO_ENV * env, QO_NODE * node, BITSET * suppliers)
{
  int i;
  QO_TERM *term;
  BITSET refs;

  bitset_init (&refs, env);

  for (i = 0; i < env->nterms; i++)
    {
      term = QO_ENV_TERM (env, i);
      if (QO_ON_COND_TERM (term) && QO_TERM_LOCATION (term) == QO_NODE_LOCATION (node))
	{
	  bitset_union (&refs, &(QO_TERM_NODES (term)));
	}
    }
  bitset_remove (&refs, QO_NODE_IDX (node));

  qo_get_null_suppliers_of_nodes (env, node, &refs, suppliers);

  bitset_delset (&refs);
}

/*
 * qo_add_null_supplier_dep_set () -
 *   An on_node whose ON clause reads node M must be joined after every preceding
 *   outer join on_node that can null-pad M: a LEFT OUTER on_node that is M itself,
 *   or a RIGHT/FULL OUTER on_node whose outer_dep_set holds M.
 */
static void
qo_add_null_supplier_dep_set (QO_ENV * env)
{
  int n, k;
  QO_NODE *node, *k_node;
  BITSET suppliers;
  BITSET_ITERATOR bi;

  bitset_init (&suppliers, env);

  for (n = 1; n < env->nnodes; n++)
    {
      node = QO_ENV_NODE (env, n);
      if (QO_NODE_PT_JOIN_TYPE (node) == PT_JOIN_NONE)
	{
	  continue;
	}

      BITSET_CLEAR (suppliers);
      qo_get_on_cond_null_suppliers (env, node, &suppliers);

      for (k = bitset_iterate (&suppliers, &bi); k != -1; k = bitset_next_member (&bi))
	{
	  if (BITSET_MEMBER (QO_NODE_OUTER_DEP_SET (node), k))
	    {
	      continue;
	    }
	  k_node = QO_ENV_NODE (env, k);
	  QO_ADD_OUTER_DEP_SET (node, k_node);
	}
    }

  bitset_delset (&suppliers);
}

/*
 * qo_classify_outerjoin_terms () -
 *   return:
 *   env(in):
 *
 * Note:
 * Term Classify Matrix
 * --+-----+---------------------+----------+---------------+------------------
 * NO|Major|Minor                |nidx_self |dep_set        | Classify
 * --+-----+---------------------+----------+---------------+------------------
 * N1|ON   |TC_sarg/other        |-         |pad ref        |TC_dj
 * O1|ON   |TC_sarg(on_conn)     |!Right    |!Outer(ex R_on)|TC_sarg(ow TC_dj)
 * O2|ON   |TC_join              |term_tail=|=on_node       |TC_join(ow O3)
 * O3|ON   |TC_other(n>0,on_conn)|-         |!Outer(ex R_on)|TC_dj
 * O4|ON   |TC_other(n==0)       |-         |-              |TC_dj
 * W1|WHERE|TC_sarg              |!Left     |!Right         |TC_sarg(ow TC_aj)
 * W2|WHERE|TC_join              |!Outer    |!Right,!pad ref|TC_join(ow TC_aj)
 * W3|WHERE|TC_other(n>0)        |!Outer    |!Right,!pad ref|TC_other(ow TC_aj)
 * W4|WHERE|TC_other(n==0)       |-         |-              |TC_aj
 * --+-----+---------------------+----------+---------------+------------------
 */
static void
qo_classify_outerjoin_terms (QO_ENV * env)
{
  bool is_null_padded, is_outerjoin_for_or_pred;
  int n, i, t;
  BITSET_ITERATOR iter;
  QO_NODE *node, *on_node;
  QO_TERM *term;
  int nidx_self;		/* node index of term */
  BITSET dep_set, prev_dep_set, suppliers;

  for (i = 0; i < env->nterms; i++)
    {
      term = QO_ENV_TERM (env, i);
      QO_ASSERT (env, QO_TERM_LOCATION (term) >= 0);

      if (QO_OUTER_JOIN_TERM (term))
	{
	  break;
	}
    }

  if (i >= env->nterms)
    {
      return;			/* not found outer join term; do nothing */
    }

  bitset_init (&dep_set, env);
  bitset_init (&prev_dep_set, env);
  bitset_init (&suppliers, env);

  for (i = 0; i < env->nterms; i++)
    {
      term = QO_ENV_TERM (env, i);
      QO_ASSERT (env, QO_TERM_LOCATION (term) >= 0);

      on_node = QO_ENV_NODE (env, QO_TERM_LOCATION (term));
      QO_ASSERT (env, on_node != NULL);

      if (QO_ON_COND_TERM (term))
	{
	  QO_ASSERT (env, QO_NODE_IDX (on_node) > 0);
	  QO_ASSERT (env, QO_NODE_LOCATION (on_node) > 0);
	  QO_ASSERT (env, QO_NODE_PT_JOIN_TYPE (on_node) != PT_JOIN_NONE);

	  /* is explicit join ON cond */
	  QO_ASSERT (env, QO_TERM_LOCATION (term) == QO_NODE_LOCATION (on_node));

	  /* an ON term that reads a node a preceding outer join fills with NULL is not a scan filter of that node
	   * nor an edge of that outer join: evaluate it when on_node joins, after the padding */
	  if (QO_TERM_CLASS (term) == QO_TC_SARG || QO_TERM_CLASS (term) == QO_TC_OTHER)
	    {
	      BITSET_CLEAR (suppliers);
	      qo_get_null_suppliers_of_nodes (env, on_node, &(QO_TERM_NODES (term)), &suppliers);
	      if (!bitset_is_empty (&suppliers))
		{
		  QO_TERM_CLASS (term) = QO_TC_DURING_JOIN;
		  continue;
		}
	    }

	  if (QO_NODE_PT_JOIN_TYPE (on_node) == PT_JOIN_INNER || QO_NODE_IS_SEMI_ANTI_JOIN (on_node))
	    {
	      /* inner / semi / anti: structurally inner, no outer-join classification */
	      continue;
	    }

	  /* is explicit outer-joined ON cond */
	  QO_ASSERT (env, QO_NODE_IS_OUTER_JOIN (on_node));
	}
      else
	{
	  QO_ASSERT (env, QO_NODE_IDX (on_node) == 0);
	  QO_ASSERT (env, QO_NODE_LOCATION (on_node) == 0);
	  QO_ASSERT (env, QO_NODE_PT_JOIN_TYPE (on_node) == PT_JOIN_NONE);
	}

      nidx_self = -1;		/* init */
      is_outerjoin_for_or_pred = false;
      for (t = bitset_iterate (&(QO_TERM_NODES (term)), &iter); t != -1; t = bitset_next_member (&iter))
	{
	  node = QO_ENV_NODE (env, t);
	  nidx_self = MAX (nidx_self, QO_NODE_IDX (node));
	  if (QO_TERM_IS_FLAGED (term, QO_TERM_OR_PRED) && QO_NODE_IS_OUTER_JOIN (node))
	    {
	      is_outerjoin_for_or_pred = true;	/* for OR predicate */
	    }
	}
      QO_ASSERT (env, nidx_self < env->nnodes);

      /* nidx_self is -1 iff term nodes is empty */

      /* STEP 1: check nidx_self */
      if (QO_TERM_CLASS (term) == QO_TC_SARG)
	{
	  QO_ASSERT (env, nidx_self >= 0);

	  node = QO_ENV_NODE (env, nidx_self);

	  if (QO_ON_COND_TERM (term))
	    {
	      if (QO_NODE_PT_JOIN_TYPE (node) == PT_JOIN_RIGHT_OUTER
		  || QO_NODE_PT_JOIN_TYPE (node) == PT_JOIN_FULL_OUTER)
		{
		  QO_TERM_CLASS (term) = QO_TC_DURING_JOIN;
		}
	    }
	  else
	    {
	      if (QO_NODE_PT_JOIN_TYPE (node) == PT_JOIN_LEFT_OUTER
		  || QO_NODE_PT_JOIN_TYPE (node) == PT_JOIN_FULL_OUTER)
		{
		  QO_TERM_CLASS (term) = QO_TC_AFTER_JOIN;
		}
	      else if (qo_refs_path_node (env, &(QO_TERM_NODES (term))))
		{
		  /* nothing depends on a path node, so the dependency closure below cannot see its null-padded head */
		  BITSET_CLEAR (suppliers);
		  qo_get_null_suppliers_of_nodes (env, NULL, &(QO_TERM_NODES (term)), &suppliers);
		  if (!bitset_is_empty (&suppliers))
		    {
		      QO_TERM_CLASS (term) = QO_TC_AFTER_JOIN;
		    }
		}
	    }
	}
      else if (QO_TERM_CLASS (term) == QO_TC_JOIN)
	{
	  QO_ASSERT (env, nidx_self >= 0);

	  node = QO_ENV_NODE (env, nidx_self);

	  if (QO_ON_COND_TERM (term))
	    {
	      /* is already checked at qo_analyze_term () */
	      QO_ASSERT (env, QO_NODE_IDX (QO_TERM_TAIL (term)) == QO_NODE_IDX (on_node));
	      QO_ASSERT (env, QO_NODE_IDX (QO_TERM_HEAD (term)) < QO_NODE_IDX (QO_TERM_TAIL (term)));
	    }
	  else
	    {
	      /* a join edge would evaluate it with the outer join that null-pads a node it reads, before the padding */
	      BITSET_CLEAR (suppliers);
	      qo_get_null_suppliers_of_nodes (env, NULL, &(QO_TERM_NODES (term)), &suppliers);
	      if (QO_NODE_IS_OUTER_JOIN (node) || is_outerjoin_for_or_pred || !bitset_is_empty (&suppliers))
		{
		  QO_TERM_CLASS (term) = QO_TC_AFTER_JOIN;

		  QO_TERM_JOIN_TYPE (term) = NO_JOIN;

		  /* keep out from m-join edge */
		  QO_TERM_CLEAR_FLAG (term, QO_TERM_MERGEABLE_EDGE);
		}
	    }
	}
      else if (QO_TERM_CLASS (term) == QO_TC_OTHER)
	{
	  if (nidx_self >= 0)
	    {
	      node = QO_ENV_NODE (env, nidx_self);
	      BITSET_CLEAR (suppliers);
	      if (!QO_ON_COND_TERM (term))
		{
		  qo_get_null_suppliers_of_nodes (env, NULL, &(QO_TERM_NODES (term)), &suppliers);
		}
	      if (QO_NODE_IS_OUTER_JOIN (node) || is_outerjoin_for_or_pred || !bitset_is_empty (&suppliers))
		{
		  if (QO_ON_COND_TERM (term))
		    {
		      QO_TERM_CLASS (term) = QO_TC_DURING_JOIN;
		    }
		  else
		    {
		      QO_TERM_CLASS (term) = QO_TC_AFTER_JOIN;
		    }
		}
	    }
	  else
	    {
	      if (QO_ON_COND_TERM (term))
		{
		  QO_TERM_CLASS (term) = QO_TC_DURING_JOIN;
		}
	      else
		{
		  QO_TERM_CLASS (term) = QO_TC_AFTER_JOIN;
		}
	    }
	}

      if (!
	  (QO_TERM_CLASS (term) == QO_TC_SARG || QO_TERM_CLASS (term) == QO_TC_JOIN
	   || QO_TERM_CLASS (term) == QO_TC_OTHER))
	{
	  continue;		/* no need to classify */
	}

      /* Predicate placement follows both kinds of join dependency in the original graph, regardless of
       * whether the planner later reads a SEMI node with DISTINCT. */

      QO_ASSERT (env, nidx_self >= 0);

      is_null_padded = false;	/* init */

      BITSET_CLEAR (dep_set);

      bitset_add (&dep_set, nidx_self);

      do
	{
	  bitset_assign (&prev_dep_set, &dep_set);

	  for (n = 0; n < env->nnodes; n++)
	    {
	      node = QO_ENV_NODE (env, n);

	      if (bitset_intersects (&dep_set, &(QO_NODE_OUTER_DEP_SET (node)))
		  || bitset_intersects (&dep_set, &(QO_NODE_SEMI_ANTI_DEP_SET (node))))
		{
		  bitset_add (&dep_set, QO_NODE_IDX (node));
		}
	    }
	}
      while (!bitset_is_equivalent (&prev_dep_set, &dep_set));

      /* STEP 2: check iff term nodes are connected with ON cond */
      if (QO_ON_COND_TERM (term))
	{
	  if (!BITSET_MEMBER (dep_set, QO_NODE_IDX (on_node)))
	    {
	      is_null_padded = true;
	    }
	}

      /* STEP 3: check outer-dep nodeset join type */
      bitset_remove (&dep_set, nidx_self);	/* remove me */
      if (QO_ON_COND_TERM (term))
	{
	  QO_ASSERT (env, QO_TERM_LOCATION (term) == QO_NODE_LOCATION (on_node));

	  if (QO_NODE_PT_JOIN_TYPE (on_node) == PT_JOIN_RIGHT_OUTER)
	    {
	      bitset_remove (&dep_set, QO_NODE_IDX (on_node));	/* remove ON */
	    }
	}

      for (t = bitset_iterate (&dep_set, &iter); t != -1 && !is_null_padded; t = bitset_next_member (&iter))
	{
	  node = QO_ENV_NODE (env, t);

	  if (QO_ON_COND_TERM (term))
	    {
	      if (QO_NODE_LOCATION (node) > QO_NODE_LOCATION (on_node))
		{
		  continue;	/* out of ON cond scope */
		}

	      if (QO_NODE_PT_JOIN_TYPE (node) == PT_JOIN_LEFT_OUTER)
		{
		  is_null_padded = true;
		}
	    }

	  if (QO_NODE_PT_JOIN_TYPE (node) == PT_JOIN_RIGHT_OUTER || QO_NODE_PT_JOIN_TYPE (node) == PT_JOIN_FULL_OUTER)
	    {
	      is_null_padded = true;
	    }
	}

      if (!is_null_padded)
	{
	  continue;		/* go ahead */
	}

      /* Found a non-sargable node among the join dependencies. */

      if (QO_ON_COND_TERM (term))
	{
	  QO_TERM_CLASS (term) = QO_TC_DURING_JOIN;
	}
      else
	{
	  QO_TERM_CLASS (term) = QO_TC_AFTER_JOIN;
	}

      if (QO_TERM_CLASS (term) != QO_TC_JOIN)
	{
	  QO_TERM_JOIN_TYPE (term) = NO_JOIN;

	  /* keep out from m-join edge */
	  QO_TERM_CLEAR_FLAG (term, QO_TERM_MERGEABLE_EDGE);
	}

    }				/* for (i = 0; ...) */

  bitset_delset (&suppliers);
  bitset_delset (&prev_dep_set);
  bitset_delset (&dep_set);
}

/*
 * qo_classify_antijoin_terms () - classify the ON-clause terms of anti joins
 *   return:
 *   env(in):
 *
 * Note: qo_classify_outerjoin_terms () only turns the ON-clause terms of semi/anti joins that read a NULL-padded
 *   node into during-join terms, and leaves the rest of them to this function.
 *   An anti join emits an outer row only when no inner row satisfies its whole ON clause,
 *   so an ON-clause term that does not read the anti node must not become a sarg of an outer node.
 *
 * Term Classify Matrix (same notation as qo_classify_outerjoin_terms ())
 * --+-----+---------------------+----------+---------------+------------------
 * NO|Major|Minor                |nidx_self |dep_set        | Classify
 * --+-----+---------------------+----------+---------------+------------------
 * A1|ON   |TC_sarg(anti on)     |on_node   |-              |TC_sarg(ow TC_dj)
 * A2|ON   |TC_other(anti on)    |-         |-              |TC_dj
 * --+-----+---------------------+----------+---------------+------------------
 */
static void
qo_classify_antijoin_terms (QO_ENV * env)
{
  QO_TERM *term;
  QO_NODE *node;
  int i;

  for (i = 0; i < env->nterms; i++)
    {
      term = QO_ENV_TERM (env, i);

      if (!QO_ON_COND_TERM (term))
	{
	  continue;
	}

      node = QO_ENV_NODE (env, QO_TERM_LOCATION (term));
      if (QO_NODE_PT_JOIN_TYPE (node) != PT_JOIN_ANTI)
	{
	  continue;
	}

      if ((QO_TERM_CLASS (term) == QO_TC_SARG && !BITSET_MEMBER (QO_TERM_NODES (term), QO_NODE_IDX (node)))
	  || QO_TERM_CLASS (term) == QO_TC_OTHER)
	{
	  QO_TERM_CLASS (term) = QO_TC_DURING_JOIN;
	}
    }
}

/*
 * qo_classify_hashable_terms () - CBRD-28060: flag the mergeable terms whose operands hash alike (QO_TERM_HASHABLE)
 *   return: nothing
 *   env(in): the optimizer environment
 *
 * Reason:
 *   A hash join is made only of mergeable terms, and whether a term hashes alike depends on the term alone, so it
 *   is decided once here instead of for every join the enumeration examines.
 */
static void
qo_classify_hashable_terms (QO_ENV * env)
{
  for (int t = 0; t < env->nterms; t++)
    {
      QO_TERM *term = QO_ENV_TERM (env, t);

      if (QO_TERM_IS_FLAGED (term, QO_TERM_MERGEABLE_EDGE)
	  && qo_is_hashable_expr (QO_ENV_PARSER (env), QO_TERM_PT_EXPR (term)))
	{
	  QO_TERM_SET_FLAG (term, QO_TERM_HASHABLE);
	}
    }
}

/*
 * qo_find_index_terms () - Find the terms which contain the passed segments
 *			    and terms which contain just the passed segments
 *   return:
 *   env(in): The environment used
 *   segsp(in): Passed BITSET of interested segments
 *   index_entry(in):
 */
static void
qo_find_index_terms (QO_ENV * env, BITSET * segsp, QO_INDEX_ENTRY * index_entry)
{
  int t;
  QO_TERM *qo_termp;

  assert (index_entry != NULL);

  BITSET_CLEAR (index_entry->terms);

  /* traverse all terms */
  for (t = 0; t < env->nterms; t++)
    {
      /* get the pointer to QO_TERM structure */
      qo_termp = QO_ENV_TERM (env, t);

      /* Fake terms (e.g., dependency links) won't have pt_expr's associated with them. They can't be implemented as
       * indexed sargs, either, so don't worry about them here.
       */
      if (!QO_TERM_PT_EXPR (qo_termp))
	{
	  continue;
	}
      /* 'qo_analyze_term()' function verifies that all indexable terms are expression so that they have 'pt_expr'
       * field of type PT_EXPR. */

      /* if the segments that give rise to the term are in the given segment set */
      if (bitset_intersects (&(QO_TERM_SEGS (qo_termp)), segsp))
	{
	  /* collect this term */
	  bitset_add (&(index_entry->terms), t);
	}
    }				/* for (t = 0; t < env->nterms; t++) */

  /* add index segs */
  bitset_union (&(index_entry->index_segs), segsp);
}

/*
 * qo_find_index_seg_terms () - Find the terms which contain the passed segment.
 *                               Only indexable and SARG terms are included
 *   return:
 *   env(in): The environment used
 *   index_entry(in/out): Index entry
 *   idx(in): Passed idx of an interested segment
 */
static void
qo_find_index_seg_terms (QO_ENV * env, QO_INDEX_ENTRY * index_entry, int idx, BITSET * index_segsp)
{
  int t;
  QO_TERM *qo_termp;
  BITSET_ITERATOR iter;

  /* traverse all terms */
  for (t = 0; t < env->nterms; t++)
    {
      /* get the pointer to QO_TERM structure */
      qo_termp = QO_ENV_TERM (env, t);

      /* ignore this term if it is not marked as indexable by 'qo_analyze_term()' */
      if (!qo_termp->can_use_index)
	{
	  continue;
	}

      /* Fake terms (e.g., dependency links) won't have pt_expr's associated with them. They can't be implemented as
       * indexed sargs, either, so don't worry about them here.
       */
      if (!QO_TERM_PT_EXPR (qo_termp))
	{
	  continue;
	}
      /* 'qo_analyze_term()' function verifies that all indexable terms are expression so that they have 'pt_expr'
       * field of type PT_EXPR.
       */

      /* if the term is sarg and the given segment is involed in the expression that gives rise to the term */
      if (QO_TERM_CLASS (qo_termp) == QO_TC_SARG && BITSET_MEMBER (QO_TERM_SEGS (qo_termp), index_entry->seg_idxs[idx]))
	{
	  /* check for range list term; RANGE (r1, r2, ...) */
	  if (QO_TERM_IS_FLAGED (qo_termp, QO_TERM_RANGELIST))
	    {
	      if (index_entry->rangelist_seg_idx == -1)
		{
		  index_entry->rangelist_seg_idx = idx;
		  index_entry->rangelist_term_idx = QO_TERM_IDX (qo_termp);
		}
	      else if (QO_TERM_IDX (qo_termp) != index_entry->rangelist_term_idx)
		{
		  /* (a,b) range (={..},..) if a is rangelist_seg_idx then b can scan using index */
		  continue;	/* already found. give up */
		}
	    }

	  /* collect this term */
	  if (QO_TERM_IS_FLAGED (qo_termp, QO_TERM_EQUAL_OP))
	    {
	      bitset_add (&(index_entry->seg_equal_terms[idx]), t);
	    }
	  else
	    {
	      bitset_add (&(index_entry->seg_other_terms[idx]), t);
	    }
	}

    }				/* for (t = 0; ... */

}

/*
 * is_equivalent_indexes () - Compare the two index entries
 *   return: True/False
 *   index1(in): First index entry
 *   index2(in): Second index entry
 *
 * Note: Return true if they are equivalent
 *     and false otherwise.  In order to be equivalent, the index entries
 *     must contain the same segments specified in the same order
 */
static int
is_equivalent_indexes (QO_INDEX_ENTRY * index1, QO_INDEX_ENTRY * index2)
{
  int i, equivalent;

  /*
   *  If the number of segments is different, then the indexes can't
   *  be equivalent (cheap test).
   */
  if (index1->nsegs != index2->nsegs)
    {
      return false;
    }

  /*
   * Now compare the two indexes element by element
   */
  equivalent = true;
  for (i = 0; i < index1->nsegs; i++)
    {
      if ((index1->seg_idxs[i]) != (index2->seg_idxs[i]))
	{
	  equivalent = false;
	  break;
	}
    }

  return equivalent;
}

/*
 * qo_find_matching_index () -
 *   return: int (index of matching index entry, or -1)
 *   index_entry(in): Index entry to match
 *   class_indexes(in): Array of index entries to search
 *
 * Note:
 *     Given a index entry, search the index array looking for a match.
 *     The array index of the matching entry is returned (if found).
 *     A -1 is returned if a matching entry is not found.
 *
 *     Indexes which are already a part of a heirarchical compatible index
 *     list are not considered (these are identifialbe since their next
 *     pointer is non-NULL).
 */
static int
qo_find_matching_index (QO_INDEX_ENTRY * index_entry, QO_INDEX * class_indexes)
{
  int i;

  for (i = 0; i < class_indexes->n; i++)
    {
      /*
       *  A matching index is found if the index node is not already a member
       *  of a heirarchical compatible index list (i.e. next pointer is NULL)
       *  and if it matches the passes <index_entry>.
       */
      if (QO_INDEX_INDEX (class_indexes, i)->next == NULL
	  && is_equivalent_indexes (index_entry, QO_INDEX_INDEX (class_indexes, i)))
	{
	  break;
	}
    }

  /*
   *  If a match is found, return its index, otherwise return -1
   */
  if (i < class_indexes->n)
    {
      return i;
    }
  else
    {
      return -1;
    }
}

/*
 * is_index_compatible () -
 *   return: int (True/False)
 *   class_info(in): Class info structure
 *   n(in): Index into class info structure.  This determines the level
 *          in the class hierarchy that we're currently concerned with
 *   index_entry(in): Index entry to match against
 *
 * Note:
 *     This is a recursive function which is used to verify that a
 *     given index entry is compatible across the class hierarchy.
 *     An index entry is compatible if there exists an index definition
 *     on the same sequence of attributes at each level in the class
 *     hierarchy.  If the index entry is compatible, the entry will be
 *     marked as such throughout the hierarchy.
 */
static QO_INDEX_ENTRY *
is_index_compatible (QO_CLASS_INFO * class_info, int n, QO_INDEX_ENTRY * index_entry)
{
  QO_CLASS_INFO_ENTRY *class_entry;
  QO_INDEX *class_indexes;
  QO_INDEX_ENTRY *index;
  int i;

  if (n >= class_info->n)
    {
      return NULL;
    }

  class_entry = &(class_info->info[n]);
  class_indexes = class_entry->index;

  i = qo_find_matching_index (index_entry, class_indexes);
  if (i < 0)
    {
      return NULL;
    }

  index = QO_INDEX_INDEX (class_indexes, i);
  if (n == (class_info->n - 1))
    {
      index->next = NULL;
      return index;
    }
  else
    {
      index->next = is_index_compatible (class_info, n + 1, index);
      if (index->next == NULL)
	{
	  return NULL;
	}
      else
	{
	  return index;
	}
    }

/*  return NULL;*/
}

/*
 * qo_find_index_segs () -
 *   return:
 *   env(in):
 *   consp(in):
 *   nodep(in):
 *   seg_idx(in):
 *   seg_idx_num(in):
 *   nseg_idxp(in):
 *   segs(in):
 */
static bool
qo_find_index_segs (QO_ENV * env, SM_CLASS_CONSTRAINT * consp, QO_NODE * nodep, int *seg_idx, int seg_idx_num,
		    int *nseg_idxp, BITSET * segs)
{
  QO_SEGMENT *segp;
  SM_ATTRIBUTE *attrp;
  BITSET working;
  BITSET_ITERATOR iter;
  int i, iseg;
  bool matched;
  int count_matched_index_attributes = 0;

  /* working set; indexed segments */
  bitset_init (&working, env);
  bitset_assign (&working, &(QO_NODE_SEGS (nodep)));

  /* for each attribute of this constraint */
  for (i = 0; *nseg_idxp < seg_idx_num; i++)
    {
      if (consp->func_index_info && i == consp->func_index_info->col_id)
	{
	  matched = false;
	  for (iseg = bitset_iterate (&working, &iter); iseg != -1; iseg = bitset_next_member (&iter))
	    {
	      segp = QO_ENV_SEG (env, iseg);
	      if (QO_SEG_FUNC_INDEX (segp) == true
		  && pt_str_compare_print (QO_SEG_NAME (segp), consp->func_index_info->expr_str) == 0)
		{
		  bitset_add (segs, iseg);	/* add the segment to the index segment set */
		  bitset_remove (&working, iseg);	/* remove the segment from the working set */
		  seg_idx[*nseg_idxp] = iseg;	/* remember the order of the index segments */
		  (*nseg_idxp)++;	/* number of index segments, 'seg_idx[]' */
		  /* If we're handling with a multi-column index, then only equality expressions are allowed except for
		   * the last matching segment.
		   */
		  matched = true;
		  count_matched_index_attributes++;
		  break;
		}
	    }
	  if (!matched)
	    {
	      seg_idx[*nseg_idxp] = -1;	/* not found matched segment */
	      (*nseg_idxp)++;	/* number of index segments, 'seg_idx[]' */
	    }			/* if (!matched) */

	  if (*nseg_idxp == seg_idx_num)
	    {
	      break;
	    }
	}

      attrp = consp->attributes[i];

      matched = false;
      /* for each indexed segments of this node, compare the name of the segment with the one of the attribute */
      for (iseg = bitset_iterate (&working, &iter); iseg != -1; iseg = bitset_next_member (&iter))
	{
	  segp = QO_ENV_SEG (env, iseg);

	  if (!intl_identifier_casecmp (QO_SEG_NAME (segp), attrp->header.name))
	    {

	      bitset_add (segs, iseg);	/* add the segment to the index segment set */
	      bitset_remove (&working, iseg);	/* remove the segment from the working set */
	      seg_idx[*nseg_idxp] = iseg;	/* remember the order of the index segments */
	      (*nseg_idxp)++;	/* number of index segments, 'seg_idx[]' */
	      /* If we're handling with a multi-column index, then only equality expressions are allowed except for the
	       * last matching segment.
	       */
	      matched = true;
	      count_matched_index_attributes++;
	      break;
	    }			/* if (!intl_identifier_casecmp...) */

	}			/* for (iseg = bitset_iterate(&working, &iter); ...) */

      if (!matched)
	{
	  seg_idx[*nseg_idxp] = -1;	/* not found matched segment */
	  (*nseg_idxp)++;	/* number of index segments, 'seg_idx[]' */
	}			/* if (!matched) */

    }				/* for (i = 0; consp->attributes[i]; i++) */

  bitset_delset (&working);

  return count_matched_index_attributes > 0;
  /* this index is feasible to use if at least one attribute of index is specified(matched) */
}

/*
 * qo_print_func_index_expr () - print an expression to match it against a function index expression
 *   return: printed expression
 *   parser(in):
 *   expr(in):
 *
 * note: Merged views wrap terms in parentheses, which the stored index expression never has.
 */
char *
qo_print_func_index_expr (PARSER_CONTEXT * parser, PT_NODE * expr)
{
  int save_paren = expr->info.expr.paren_type;
  char *expr_str;

  expr->info.expr.paren_type = 0;
  expr_str = parser_print_function_index_expr (parser, expr);
  expr->info.expr.paren_type = save_paren;

  return expr_str;
}

typedef struct qo_seg_fi_walk_arg QO_SEG_FI_WALK_ARG;
struct qo_seg_fi_walk_arg
{
  const char *func_expr_str;
  UINTPTR spec_id;
  const char *col_name;
  bool in_subquery;
  bool found_raw;
};

/*
 * qo_seg_used_raw_walk () - parse tree pre walk function that detects a reference to the column outside of the
 *   function index expression
 *   return: PT_NODE *
 *   parser(in):
 *   tree(in):
 *   arg(in):
 *   continue_walk(in):
 */
static PT_NODE *
qo_seg_used_raw_walk (PARSER_CONTEXT * parser, PT_NODE * tree, void *arg, int *continue_walk)
{
  QO_SEG_FI_WALK_ARG *info = (QO_SEG_FI_WALK_ARG *) arg;

  *continue_walk = PT_CONTINUE_WALK;

  if (info->found_raw)
    {
      *continue_walk = PT_STOP_WALK;
      return tree;
    }

  if (!info->in_subquery && PT_IS_QUERY_NODE_TYPE (tree->node_type))
    {
      /* a subquery is evaluated from the raw column, not from the scan's routed function result */
      PT_NODE *save_next = tree->next;

      tree->next = NULL;
      info->in_subquery = true;
      (void) parser_walk_tree (parser, tree, qo_seg_used_raw_walk, info, NULL, NULL);
      info->in_subquery = false;
      tree->next = save_next;

      *continue_walk = info->found_raw ? PT_STOP_WALK : PT_LIST_WALK;
      return tree;
    }

  if (!info->in_subquery && pt_is_function_index_expr (parser, tree, false))
    {
      UINTPTR expr_spec_id = 0;

      /* the printed expression omits aliases, so skip only what pt_get_func_index_result_attr () routes */
      if (!pt_is_join_expr (tree, &expr_spec_id) && expr_spec_id == info->spec_id)
	{
	  char *expr_str = qo_print_func_index_expr (parser, tree);

	  if (expr_str != NULL && info->func_expr_str != NULL
	      && pt_str_compare_print (expr_str, info->func_expr_str) == 0)
	    {
	      *continue_walk = PT_LIST_WALK;
	      return tree;
	    }
	}
    }

  if (tree->node_type == PT_NAME && tree->info.name.spec_id == info->spec_id && tree->info.name.original != NULL
      && info->col_name != NULL && !intl_identifier_casecmp (tree->info.name.original, info->col_name))
    {
      info->found_raw = true;
      *continue_walk = PT_STOP_WALK;
    }

  return tree;
}

/*
 * qo_func_index_arg_used_raw () - check whether a column is referenced in a parse tree list outside of the function
 *   index expression
 *   return: bool
 *   parser(in):
 *   tree(in): parse tree list to search
 *   func_expr_str(in): printed function index expression
 *   col(in): the column (PT_NAME)
 */
bool
qo_func_index_arg_used_raw (PARSER_CONTEXT * parser, PT_NODE * tree, const char *func_expr_str, PT_NODE * col)
{
  QO_SEG_FI_WALK_ARG info;

  info.func_expr_str = func_expr_str;
  info.spec_id = col->info.name.spec_id;
  info.col_name = col->info.name.original;
  info.in_subquery = false;
  info.found_raw = false;

  (void) parser_walk_tree (parser, tree, qo_seg_used_raw_walk, &info, NULL, NULL);

  return info.found_raw;
}

/*
 * qo_find_func_index_seg () - find the segment of a function index expression the query uses on a node
 *   return: the segment, or NULL
 *   env(in): the environment
 *   nodep(in): the node
 *   expr_str(in): printed function index expression
 */
QO_SEGMENT *
qo_find_func_index_seg (QO_ENV * env, QO_NODE * nodep, const char *expr_str)
{
  QO_SEGMENT *seg;
  int i;

  if (expr_str == NULL)
    {
      return NULL;
    }

  for (i = 0; i < env->nsegs; i++)
    {
      seg = QO_ENV_SEG (env, i);
      /* segment names are copies of expr_str, so strcmp skips the costly casecmp on the usual match */
      if (seg != NULL && QO_SEG_FUNC_INDEX (seg) && QO_SEG_HEAD (seg) == nodep && QO_SEG_NAME (seg) != NULL
	  && (strcmp (QO_SEG_NAME (seg), expr_str) == 0 || pt_str_compare_print (QO_SEG_NAME (seg), expr_str) == 0))
	{
	  return seg;
	}
    }

  return NULL;
}

/*
 * qo_seg_used_only_in_func_index () - check whether a column is an argument of the function index expression that
 *   the query uses only inside that expression, so that a covering scan reading the function result from the key
 *   never needs the column itself
 *   return: bool
 *   env(in): the environment
 *   index_entry(in): the function index entry
 *   seg(in): the column segment
 *   scan_terms(in): terms the index scan evaluates from the key without the column value, or NULL
 */
bool
qo_seg_used_only_in_func_index (QO_ENV * env, QO_INDEX_ENTRY * index_entry, QO_SEGMENT * seg, BITSET * scan_terms)
{
  PARSER_CONTEXT *parser = QO_ENV_PARSER (env);
  PT_NODE *tree = QO_ENV_PT_TREE (env);
  PT_NODE *pt_seg, *func_expr = NULL, *save_next;
  QO_SEGMENT *fi_seg;
  const char *expr_str;
  bool is_arg;
  int i;

  if (index_entry == NULL || index_entry->constraints == NULL || index_entry->constraints->func_index_info == NULL)
    {
      return false;
    }

  if (tree == NULL || tree->node_type != PT_SELECT)
    {
      return false;
    }

  pt_seg = QO_SEG_PT_NODE (seg);
  if (pt_seg == NULL || pt_seg->node_type != PT_NAME)
    {
      return false;
    }

  /* grouping and aggregation evaluate the function from the raw argument */
  if (tree->info.query.q.select.group_by != NULL || pt_has_aggregate (parser, tree))
    {
      return false;
    }

  for (i = 0; i < env->nterms; i++)
    {
      if (BITSET_MEMBER (QO_TERM_SEGS (QO_ENV_TERM (env, i)), QO_SEG_IDX (seg))
	  && (scan_terms == NULL || !BITSET_MEMBER (*scan_terms, i)))
	{
	  return false;
	}
    }

  expr_str = index_entry->constraints->func_index_info->expr_str;
  fi_seg = qo_find_func_index_seg (env, QO_SEG_HEAD (seg), expr_str);
  func_expr = (fi_seg != NULL) ? QO_SEG_PT_NODE (fi_seg) : NULL;
  if (func_expr == NULL)
    {
      return false;
    }

  save_next = func_expr->next;
  func_expr->next = NULL;
  is_arg = qo_func_index_arg_used_raw (parser, func_expr, NULL, pt_seg);
  func_expr->next = save_next;
  if (!is_arg)
    {
      return false;
    }

  return (!qo_func_index_arg_used_raw (parser, tree->info.query.q.select.list, expr_str, pt_seg)
	  && !qo_func_index_arg_used_raw (parser, tree->info.query.order_by, expr_str, pt_seg));
}

/*
 * qo_session_dependent_walk () - parse tree pre walk function that detects a value depending on the session time
 *   zone or language
 *   return: PT_NODE *
 *   parser(in):
 *   tree(in):
 *   arg(in/out): bool, set when found
 *   continue_walk(in/out):
 */
static PT_NODE *
qo_session_dependent_walk (PARSER_CONTEXT * parser, PT_NODE * tree, void *arg, int *continue_walk)
{
  bool *found = (bool *) arg;

  if (tree->type_enum == PT_TYPE_TIMESTAMP || PT_IS_LTZ_TYPE (tree->type_enum))
    {
      *found = true;
    }
  else if (tree->node_type == PT_EXPR)
    {
      switch (tree->info.expr.op)
	{
	  /* these take a hidden date or number language argument, or convert with the session time zone */
	case PT_DATE_FORMAT:
	case PT_TIME_FORMAT:
	case PT_FORMAT:
	case PT_STR_TO_DATE:
	case PT_TO_CHAR:
	case PT_TO_DATE:
	case PT_TO_TIME:
	case PT_TO_TIMESTAMP:
	case PT_TO_DATETIME:
	case PT_TO_DATETIME_TZ:
	case PT_TO_TIMESTAMP_TZ:
	case PT_TO_NUMBER:
	case PT_UNIX_TIMESTAMP:
	case PT_FROM_UNIXTIME:
	  *found = true;
	  break;
	default:
	  break;
	}
    }

  *continue_walk = *found ? PT_STOP_WALK : PT_CONTINUE_WALK;
  return tree;
}

/*
 * qo_is_session_dependent_expr () - check whether an expression may give another value in another session
 *   return: bool
 *   parser(in):
 *   expr(in): function index expression
 */
static bool
qo_is_session_dependent_expr (PARSER_CONTEXT * parser, PT_NODE * expr)
{
  PT_NODE *save_next;
  bool found = false;

  if (expr == NULL)
    {
      return true;
    }

  save_next = expr->next;
  expr->next = NULL;
  (void) parser_walk_tree (parser, expr, qo_session_dependent_walk, &found, NULL, NULL);
  expr->next = save_next;

  return found;
}

/*
 * qo_negative_zero_walk () - parse tree pre walk function that detects an operator giving -0 from a nonzero argument
 *   return: PT_NODE *
 *   parser(in):
 *   tree(in):
 *   arg(in/out): bool, set when found
 *   continue_walk(in/out):
 */
static PT_NODE *
qo_negative_zero_walk (PARSER_CONTEXT * parser, PT_NODE * tree, void *arg, int *continue_walk)
{
  bool *found = (bool *) arg;

  if (tree->node_type == PT_EXPR)
    {
      switch (tree->info.expr.op)
	{
	case PT_CEIL:
	case PT_ROUND:
	case PT_TRUNC:
	case PT_MOD:
	case PT_MODULUS:
	  *found = true;
	  break;
	default:
	  break;
	}
    }

  *continue_walk = *found ? PT_STOP_WALK : PT_CONTINUE_WALK;
  return tree;
}

/*
 * qo_may_give_negative_zero_expr () - check whether a floating point expression may give -0 for a row whose
 *   arguments are not -0
 *   return: bool
 *   parser(in):
 *   expr(in): function index expression
 */
static bool
qo_may_give_negative_zero_expr (PARSER_CONTEXT * parser, PT_NODE * expr)
{
  PT_NODE *save_next;
  bool found = false;

  if (expr == NULL)
    {
      return true;
    }

  save_next = expr->next;
  expr->next = NULL;
  (void) parser_walk_tree (parser, expr, qo_negative_zero_walk, &found, NULL, NULL);
  expr->next = save_next;

  return found;
}

/*
 * qo_is_func_index_routable () - check whether the function result of a function index scan can be read from the
 *   index key instead of being computed from its arguments
 *   return: bool
 *   env(in): the environment
 *   nodep(in): the scanned node
 */
bool
qo_is_func_index_routable (QO_ENV * env, QO_NODE * nodep)
{
  PT_NODE *tree = QO_ENV_PT_TREE (env);
  PT_NODE *spec = QO_NODE_ENTITY_SPEC (nodep);

  if (tree == NULL || tree->node_type != PT_SELECT || spec == NULL)
    {
      return false;
    }

  /* these scans read rows from the heap at run time (locks, hierarchical steps), where the result does not exist */
  if (PT_SPEC_NEEDS_HEAP_REEVAL (spec) || tree->flag.is_click_counter || tree->info.query.q.select.connect_by != NULL)
    {
      return false;
    }

  return true;
}

/*
 * qo_is_func_index_key_result_exact () - check whether the function result kept in the key is the value the query
 *   would compute from the row
 *   return: bool
 *   env(in): the environment
 *   index_entry(in): the function index entry
 *   fi_seg(in): the segment of the function index expression
 */
static bool
qo_is_func_index_key_result_exact (QO_ENV * env, QO_INDEX_ENTRY * index_entry, QO_SEGMENT * fi_seg)
{
  TP_DOMAIN *fi_domain = index_entry->constraints->func_index_info->fi_domain;

  /* the key keeps the value computed in the session that stored the row */
  if (qo_is_session_dependent_expr (QO_ENV_PARSER (env), QO_SEG_PT_NODE (fi_seg)))
    {
      return false;
    }

  /* equal keys keep the value of one row only, so the result must be identical whenever it compares equal */
  if (fi_domain == NULL || TP_TYPE_NOT_SUPPORT_COVERING (TP_DOMAIN_TYPE (fi_domain))
      || (TP_TYPE_HAS_COLLATION (TP_DOMAIN_TYPE (fi_domain))
	  && !lang_get_collation (TP_DOMAIN_COLLATION (fi_domain))->options.allow_index_opt))
    {
      return false;
    }

  /* -0 compares equal to 0, so a row computing 0 may read the -0 another row stored, or the other way round */
  if ((TP_DOMAIN_TYPE (fi_domain) == DB_TYPE_FLOAT || TP_DOMAIN_TYPE (fi_domain) == DB_TYPE_DOUBLE
       || TP_DOMAIN_TYPE (fi_domain) == DB_TYPE_MONETARY)
      && qo_may_give_negative_zero_expr (QO_ENV_PARSER (env), QO_SEG_PT_NODE (fi_seg)))
    {
      return false;
    }

  return true;
}

/*
 * qo_is_func_index_key_filter_routable () - check whether a key filter of a function index scan can read the
 *   function result from the key
 *   return: bool
 *   env(in): the environment
 *   nodep(in): the scanned node
 *   index_entry(in): the function index entry
 */
bool
qo_is_func_index_key_filter_routable (QO_ENV * env, QO_NODE * nodep, QO_INDEX_ENTRY * index_entry)
{
  QO_SEGMENT *fi_seg;

  if (!qo_is_func_index_routable (env, nodep))
    {
      return false;
    }

  fi_seg = qo_find_func_index_seg (env, nodep, index_entry->constraints->func_index_info->expr_str);
  if (fi_seg == NULL)
    {
      return true;
    }

  return qo_is_func_index_key_result_exact (env, index_entry, fi_seg);
}

/*
 * qo_is_coverage_index () - check if the index cover all query segments
 *   return: bool
 *   env(in): The environment
 *   nodep(in): The node
 *   index_entry(in): The index entry
 */
static bool
qo_is_coverage_index (QO_ENV * env, QO_NODE * nodep, QO_INDEX_ENTRY * index_entry)
{
  int i, j, seg_idx;
  QO_SEGMENT *seg;
  bool found;
  QO_CLASS_INFO *class_infop = NULL;
  QO_NODE *seg_nodep = NULL;
  QO_TERM *qo_termp;
  PT_NODE *pt_node;

  if (env == NULL || nodep == NULL || index_entry == NULL)
    {
      return false;
    }

  /*
   * If NO_COVERING_IDX hint is given, we do not generate a plan for
   * covering index scan.
   */
  QO_ASSERT (env, QO_ENV_PT_TREE (env)->node_type == PT_SELECT);
  if (QO_ENV_PT_TREE (env)->node_type == PT_SELECT
      && (QO_ENV_PT_TREE (env)->info.query.q.select.hint & PT_HINT_NO_COVERING_IDX))
    {
      return false;
    }

  for (i = 0; i < index_entry->nsegs; i++)
    {
      seg_idx = (index_entry->seg_idxs[i]);
      if (seg_idx == -1)
	{
	  continue;
	}

      /* We do not use covering index if there is a path expression */
      seg = QO_ENV_SEG (env, seg_idx);
      pt_node = QO_SEG_PT_NODE (seg);
      if (pt_node->node_type == PT_DOT_ || (pt_node->node_type == PT_NAME && pt_node->info.name.resolved == NULL))
	{
	  return false;
	}
    }

  for (i = 0; i < env->nsegs; i++)
    {
      seg = QO_ENV_SEG (env, i);

      if (seg == NULL)
	{
	  continue;
	}

      if (QO_SEG_IS_OID_SEG (seg))
	{
	  found = false;
	  for (j = 0; j < env->nterms; j++)
	    {
	      qo_termp = QO_ENV_TERM (env, j);
	      if (BITSET_MEMBER (QO_TERM_SEGS (qo_termp), i))
		{
		  found = true;
		  break;
		}
	    }

	  if (found == false)
	    {
	      continue;
	    }
	}

      /* the segment should belong to the given node */
      seg_nodep = QO_SEG_HEAD (seg);
      if (seg_nodep == NULL || seg_nodep != nodep)
	{
	  continue;
	}

      class_infop = QO_NODE_INFO (seg_nodep);
      if (class_infop == NULL || !(class_infop->info[0].normal_class))
	{
	  return false;
	}
      QO_ASSERT (env, class_infop->n > 0);

      found = false;
      for (j = 0; j < class_infop->n; j++)
	{
	  if (class_infop->info[j].mop == index_entry->class_->mop)
	    {
	      found = true;
	      break;
	    }
	}
      if (!found)
	{
	  continue;
	}

      /* the arguments of the expression are separate segments, so a plain index covers them by its key columns */
      if (QO_SEG_FUNC_INDEX (seg))
	{
	  continue;
	}

      found = false;
      for (j = 0; j < index_entry->col_num; j++)
	{
	  if (index_entry->seg_idxs[j] == QO_SEG_IDX (seg))
	    {
	      found = true;
	      break;
	    }
	}

      /* a function argument missing from the key is allowed only inside the indexed expression */
      if (!found && !qo_seg_used_only_in_func_index (env, index_entry, seg, NULL))
	{
	  return false;
	}
    }

  if (index_entry->constraints != NULL && index_entry->constraints->func_index_info != NULL)
    {
      COLL_OPT coll_opt;
      SM_FUNCTION_INFO *fi_info = index_entry->constraints->func_index_info;
      QO_SEGMENT *fi_seg = qo_find_func_index_seg (env, nodep, fi_info->expr_str);

      /* the function result is not read from the key */
      if (fi_seg == NULL)
	{
	  return true;
	}

      /* pt_to_index_info drops coverage on these gates after the function result has already been routed */
      if (!qo_is_func_index_routable (env, nodep))
	{
	  return false;
	}

      if (!qo_check_type_index_covering (index_entry))
	{
	  return false;
	}
      qo_check_coll_optimization (index_entry, &coll_opt);
      if (!coll_opt.allow_index_opt)
	{
	  return false;
	}

      if (!qo_is_func_index_key_result_exact (env, index_entry, fi_seg))
	{
	  return false;
	}

      /* only a sarg of this node is evaluated by its own scan where the result is routed; join, subquery and
       * during/after-join terms of an outer join are built from the raw argument */
      for (i = 0; i < env->nterms; i++)
	{
	  qo_termp = QO_ENV_TERM (env, i);
	  if (bitset_is_empty (&(QO_TERM_SUBQUERIES (qo_termp)))
	      && bitset_cardinality (&(QO_TERM_NODES (qo_termp))) <= 1 && QO_TERM_CLASS (qo_termp) == QO_TC_SARG)
	    {
	      continue;
	    }

	  if (BITSET_MEMBER (QO_TERM_SEGS (qo_termp), QO_SEG_IDX (fi_seg)))
	    {
	      return false;
	    }
	}
    }

  return true;
}

/*
 * qo_get_ils_prefix_length () - get prefix length of loose scan
 *   returns: prefix length or -1 if loose scan not possible
 *   env(in): environment
 *   nodep(in): graph node
 *   index_entry(in): index structure
 */
static int
qo_get_ils_prefix_length (QO_ENV * env, QO_NODE * nodep, QO_INDEX_ENTRY * index_entry)
{
  PT_NODE *tree;
  int prefix_len = 0, i;
  bool single_tuple;
  QO_ILS_AGG_CHECK agg_check;

  /* check for nulls */
  if (env == NULL || nodep == NULL || index_entry == NULL)
    {
      return 0;
    }

  agg_check.plain = true;

  /* loose scan has no point on single column index */
  if (!QO_ENTRY_MULTI_COL (index_entry))
    {
      return 0;
    }
  assert (index_entry->nsegs > 1);

  tree = env->pt_tree;
  QO_ASSERT (env, tree != NULL);

  if (tree->node_type != PT_SELECT)
    {
      return 0;			/* not applicable */
    }

  /* check hint */
  if (tree->info.query.q.select.hint & PT_HINT_NO_INDEX_LS)
    {
      return 0;			/* disable loose index scan */
    }
  else if (!(tree->info.query.q.select.hint & PT_HINT_INDEX_LS) || !(QO_NODE_HINT (nodep) & PT_HINT_INDEX_LS))
    {
      return 0;			/* disable loose index scan */
    }

  if (PT_SELECT_INFO_IS_FLAGED (tree, PT_SELECT_INFO_DISABLE_LOOSE_SCAN))
    {
      return 0;			/* not applicable */
    }

  if (pt_has_inst_num (env->parser, tree->info.query.q.select.where)
      || pt_has_inst_num (env->parser, tree->info.query.q.select.list))
    {
      /* ROWNUM numbers every row the scan returns, before DISTINCT, and a loose scan skips some of them */
      return 0;			/* not applicable */
    }

  if (pt_has_analytic (env->parser, tree))
    {
      /* an analytic function of this block is computed over every row the scan returns, before DISTINCT, while a
       * loose scan returns one row for each value of the key prefix and skips the rest: COUNT (*) OVER () would count
       * the prefix values, not the rows (CBRD-28641). A GROUP BY with analytic functions is planned with them in an
       * outer query, so the grouping block itself keeps the loose scan. */
      return 0;			/* not applicable */
    }

  if (index_entry->cover_segments
      && (tree->info.query.all_distinct == PT_DISTINCT || PT_SELECT_INFO_IS_FLAGED (tree, PT_SELECT_INFO_HAS_AGG)))
    {
      /* this is a select, index is covering all segments and it's either a DISTINCT query or GROUP BY query with
       * DISTINCT functions
       */

      /* see if only a prefix of the index is used */
      for (i = index_entry->nsegs - 1; i >= 0; i--)
	{
	  if (index_entry->seg_idxs[i] != -1)
	    {
	      prefix_len = i + 1;
	      break;
	    }
	}
    }
  else
    {
      /* not applicable */
      return 0;
    }

  /* no need to continue if no prefix detected */
  if (prefix_len == -1 || prefix_len == index_entry->col_num)
    {
      return 0;
    }

  single_tuple = pt_is_single_tuple (env->parser, env->pt_tree);
  if (single_tuple)
    {
      /* an aggregate skips the NULL a plain column of the node is in a row whose key is all NULL, so a single tuple
       * query of such aggregates loses nothing with that row; NVL (c, 'z') or another node's column reads a value
       * from it (CBRD-28564) */
      agg_check.spec_id = QO_NODE_ENTITY_SPEC (nodep)->info.spec.id;
      (void) parser_walk_tree (env->parser, tree->info.query.q.select.list, qo_ils_agg_arg_pre, &agg_check, NULL, NULL);
      if (agg_check.plain)
	{
	  (void) parser_walk_tree (env->parser, tree->info.query.q.select.having, qo_ils_agg_arg_pre, &agg_check,
				   NULL, NULL);
	}
    }

  if (!single_tuple || !agg_check.plain)
    {
      /* if not a single tuple query, then we either have a GROUP BY clause or we don't have any kind of aggregation;
       * a row whose key is all NULL is not in the index, so the loose scan would lose its group, its DISTINCT row or
       * the value an aggregate reads from it.  Such a row qualifies when no term is used, and CBRD-28564: also when
       * the terms used do not reject it, as a NOT EXISTS whose subquery reads the key or an IS NULL does not; the ON
       * condition of a join is not counted
       */
      if (bitset_cardinality (&index_entry->terms) <= 0 || !qo_all_null_key_rejected (env, nodep, index_entry))
	{
	  /* NULL keys can't be skipped; disable ILS */
	  return 0;
	}
    }

  /* all done */
  return prefix_len;
}

/*
 * qo_all_null_key_rejected () - CBRD-28564: can no row whose key is all NULL satisfy the terms of the query? The
 *   index holds no such key, so a scan of the index alone (a loose index scan) would leave that row out.
 *   returns: true if such a row cannot qualify
 *   env(in): environment
 *   nodep(in): graph node
 *   index_entry(in): index structure that covers every column of the node the query reads
 */
static bool
qo_all_null_key_rejected (QO_ENV * env, QO_NODE * nodep, QO_INDEX_ENTRY * index_entry)
{
  BITSET_ITERATOR iter;
  QO_TERM *termp;
  QO_SEGMENT *segp;
  PT_NODE *expr, *name;
  UINTPTR spec_id;
  bool func_index;
  int t, i;

  /* a key column NOT NULL by schema, or a term that rejects a NULL of a key column, as the sort skip asks */
  if (qo_index_holds_all_rows (env, index_entry))
    {
      return true;
    }

  spec_id = QO_NODE_ENTITY_SPEC (nodep)->info.spec.id;
  func_index = (index_entry->constraints->func_index_info != NULL);

  for (t = bitset_iterate (&index_entry->terms, &iter); t != -1; t = bitset_next_member (&iter))
    {
      termp = QO_ENV_TERM (env, t);
      expr = QO_TERM_PT_EXPR (termp);
      if (expr == NULL || QO_IS_PATH_TERM (termp) || QO_IS_FAKE_TERM (termp))
	{
	  continue;
	}
      if (QO_ON_COND_TERM (termp))
	{
	  QO_NODE *join_nodep = QO_ENV_NODE (env, QO_TERM_LOCATION (termp));

	  /* the ON condition of a join counts only where the join drops the rows it does not match: an inner join's,
	   * a semi join's (an IN subquery), and a LEFT OUTER JOIN's on the side it pads with NULL, the node the term is
	   * located at, whose rows show only where the condition holds. An outer join's does not filter its preserved
	   * rows and an anti join's keeps the rows it does not match, as qo_classify_antijoin_terms () reads the join
	   * of a term */
	  if (QO_NODE_PT_JOIN_TYPE (join_nodep) != PT_JOIN_INNER && QO_NODE_PT_JOIN_TYPE (join_nodep) != PT_JOIN_SEMI
	      && !(QO_NODE_PT_JOIN_TYPE (join_nodep) == PT_JOIN_LEFT_OUTER && join_nodep == nodep))
	    {
	      continue;
	    }
	}

      if (!func_index)
	{
	  /* the index covers the columns of the node the term reads, so taking all of them as NULL takes the key as
	   * all NULL: also an OR over two key columns rejects the row, which the check by column above gives up on */
	  if (qo_expr_rejects_null (env->parser, expr, spec_id, NULL))
	    {
	      return true;
	    }
	  continue;
	}

      /* an indexed expression can be NULL while its argument is not: take only a key column as NULL */
      for (i = 0; i < index_entry->nsegs; i++)
	{
	  if (index_entry->seg_idxs[i] == -1)
	    {
	      continue;
	    }
	  segp = QO_ENV_SEG (env, index_entry->seg_idxs[i]);
	  if (QO_SEG_FUNC_INDEX (segp))
	    {
	      /* a key range or key filter term on the indexed expression (=, <, BETWEEN, IN, RANGE) is not TRUE on a
	       * NULL key value */
	      if ((BITSET_MEMBER (index_entry->seg_equal_terms[i], t)
		   || BITSET_MEMBER (index_entry->seg_other_terms[i], t)) && !qo_check_nullable_op (expr))
		{
		  return true;
		}
	      continue;
	    }
	  name = QO_SEG_PT_NODE (segp);
	  if (name != NULL && name->node_type == PT_NAME && qo_expr_rejects_null (env->parser, expr, spec_id, name))
	    {
	      return true;
	    }
	}
    }

  return false;
}

/*
 * qo_ils_agg_arg_pre () - CBRD-28564: is the argument of every aggregate a plain column of the node a loose index
 *   scan reads? Such a column is NULL in a row whose key is all NULL, which the aggregate skips; NVL (c, 'z'), an
 *   expression or another node's column is not. A subquery is not entered
 *   return: node
 *   parser(in):
 *   node(in):
 *   arg(in/out): QO_ILS_AGG_CHECK
 *   continue_walk(in/out):
 */
static PT_NODE *
qo_ils_agg_arg_pre (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  QO_ILS_AGG_CHECK *check = (QO_ILS_AGG_CHECK *) arg;
  PT_NODE *agg_arg;

  if (PT_IS_QUERY_NODE_TYPE (node->node_type))
    {
      /* an aggregate in a subquery is the subquery's, evaluated over its own rows: a query with no GROUP BY does not
       * own one even when it reads only the columns of this query (pt_find_aggregate_names ()) */
      *continue_walk = PT_LIST_WALK;
      return node;
    }

  if (node->node_type == PT_FUNCTION && pt_is_aggregate_function (parser, node))
    {
      agg_arg = node->info.function.arg_list;
      if (agg_arg != NULL
	  && (agg_arg->node_type != PT_NAME || agg_arg->next != NULL || agg_arg->info.name.spec_id != check->spec_id))
	{
	  check->plain = false;
	  *continue_walk = PT_STOP_WALK;
	  return node;
	}
      *continue_walk = PT_LIST_WALK;
    }
  return node;
}

/*
 * qo_is_iss_index () - check if we can use the Index Skip Scan optimization
 *   return: bool
 *   env(in): The environment
 *   nodep(in): The node
 *   index_entry(in): The index entry
 *
 *   Notes: The Index Skip Scan optimization applies when there is no term
 *          involving the first index column, but there are other terms that
 *          refer to the second, third etc columns, and the first column has
 *          few distinct values: in this case, multiple index scans (one for
 *          each value of the first column) can be faster than an index scan.
 */
static bool
qo_is_iss_index (QO_ENV * env, QO_NODE * nodep, QO_INDEX_ENTRY * index_entry)
{
  int i;
  PT_NODE *tree;
  bool first_col_present = false, second_col_present = false;

  if (env == NULL || nodep == NULL || index_entry == NULL)
    {
      return false;
    }

  /* Index skip scan (ISS) candidates: - have no range or key filter terms for the first column of the index; - DO have
   * range or key filter terms for at least the second column of the index (maybe even for further columns, but we are
   * only interested in the second column right now); - obviously are multi-column indexes - not a filter index - not
   * with HQ
   */

  /* ISS has no meaning on single column indexes */
  if (!QO_ENTRY_MULTI_COL (index_entry))
    {
      return false;
    }
  assert (index_entry->nsegs > 1);

  tree = env->pt_tree;
  QO_ASSERT (env, tree != NULL);

  if (tree->node_type != PT_SELECT)
    {
      return false;
    }

  /* CONNECT BY messes with the terms, so just refuse any index skip scan in this case */
  if (tree->info.query.q.select.connect_by)
    {
      return false;
    }

  /* check hint */
  if ((tree->info.query.q.select.hint & PT_HINT_NO_INDEX_SS)
      || !(tree->info.query.q.select.hint & PT_HINT_INDEX_SS_ANY) || !(QO_NODE_HINT (nodep) & PT_HINT_INDEX_SS_ANY))
    {
      return false;
    }

  assert (index_entry->constraints != NULL);

  /* do not allow filter ISS with filter index */
  if (index_entry->constraints->filter_predicate != NULL)
    {
      return false;
    }

  /* do not allow filter ISS with function index */
  for (i = 0; i < index_entry->nsegs; i++)
    {
      if ((index_entry->seg_idxs[i] != -1) && (QO_SEG_FUNC_INDEX (QO_ENV_SEG (env, index_entry->seg_idxs[i]))))
	{
	  return false;
	}
    }

  /* First segment index should be missing */
  first_col_present = false;
  if (index_entry->seg_idxs[0] != -1)
    {
      /* it's not enough to have a reference to a segment in seg_idxs[], we must make sure there is an indexable term
       * that uses it: this means either an equal term, or an "other" term that is real (i.e. it is not a full range
       * scan term "invented" by pt_check_orderby to help with generating index covering.
       */

      if (bitset_cardinality (&(index_entry->seg_equal_terms[0])) > 0
	  || bitset_cardinality (&(index_entry->seg_other_terms[0])) > 0)
	{
	  first_col_present = true;
	}
    }

  if (first_col_present)
    {
      return false;
    }

  second_col_present = false;
  if (index_entry->seg_idxs[1] != -1)
    {
      /* it's not enough to have a reference to a segment in seg_idxs[], we must make sure there is an indexable term
       * that uses it: this means either an equal term, or an "other" term that is real (i.e. it is not a full range
       * scan term "invented" by pt_check_orderby to help with generating index covering.
       */

      if (bitset_cardinality (&(index_entry->seg_equal_terms[1])) > 0
	  || bitset_cardinality (&(index_entry->seg_other_terms[1])) > 0)
	{
	  second_col_present = true;
	}
    }

  if (!second_col_present)
    {
      return false;
    }

  /* The first col is missing, and the second col is present and has terms that can be used in a range search. Go ahead
   * and approve the index as a candidate for index skip scanning. We still have a long way ahead of us (use statistics
   * to decide whether index skip scan is the best approach) but we've made the first step.
   */
  return true;
}

static bool
qo_is_usable_index (SM_CLASS_CONSTRAINT * constraint, QO_NODE * nodep)
{
  if (!SM_IS_CONSTRAINT_INDEX_FAMILY (constraint->type))
    {
      // not an index
      return false;
    }

  if (constraint->index_status != SM_NORMAL_INDEX)
    {
      // building or invisible
      return false;
    }

  if (constraint->filter_predicate != NULL && QO_NODE_USING_INDEX (nodep) == NULL)
    {
      return false;
    }

  return true;
}

/*
 * qo_find_node_indexes () -
 *   return:
 *   env(in): The environment to be updated
 *   nodep(in): The node to be updated
 *
 * Note: Scan the class constraints associated with the node.  If
 *              a match is found between a class constraint and the
 *              segments, then add an QO_INDEX to the node.  A match
 *              occurs when the class constraint attribute are a subset
 *              of the segments.  We currently consider SM_CONSTRAINT_INDEX
 *              and SM_CONSTRAINT_UNIQUE constraint types.
 */
static void
qo_find_node_indexes (QO_ENV * env, QO_NODE * nodep)
{
  int i, j, n, col_num;
  QO_CLASS_INFO *class_infop;
  QO_CLASS_INFO_ENTRY *class_entryp;
  QO_USING_INDEX *uip;
  QO_INDEX *indexp;
  QO_INDEX_ENTRY *index_entryp;
  QO_NODE_INDEX *node_indexp;
  QO_NODE_INDEX_ENTRY *ni_entryp;
  SM_CLASS_CONSTRAINT *constraints, *consp;
  int *seg_idx, seg_idx_arr[NELEMENTS], nseg_idx;
  bool found, is_hint_use, is_hint_ignore, is_hint_force, is_hint_all_except;
  BITSET index_segs, index_terms;
  bool special_index_scan = false;

  /* information of classes underlying this node */
  class_infop = QO_NODE_INFO (nodep);

  if (class_infop->n <= 0)
    {
      return;			/* no classes, nothing to do process */
    }

  if (PT_SPEC_SPECIAL_INDEX_SCAN (QO_NODE_ENTITY_SPEC (nodep)))
    {
      if (QO_NODE_USING_INDEX (nodep) == NULL)
	{
	  assert (0);
	  return;
	}
      special_index_scan = true;
    }

  /* for each class in the hierarchy, search the class constraint cache looking for applicable indexes(UNIQUE and INDEX
   * constraint)
   */
  for (i = 0; i < class_infop->n; i++)
    {

      /* class information entry */
      class_entryp = &(class_infop->info[i]);

      if (qo_is_non_mvcc_class_with_index (class_entryp))
	{
	  /* Do not use index of _db_serial/_db_ha_apply_info for scanning. Current index scanning is optimized for
	   * MVCC, while _db_serial and _db_ha_apply_info have MVCC disabled.
	   */
	  constraints = NULL;
	}
      else
	{
	  /* get constraints of the class */
	  constraints = sm_class_constraints (class_entryp->mop);
	}

      /* count the number of INDEX and UNIQUE constraints contained in this class */
      n = 0;
      for (consp = constraints; consp; consp = consp->next)
	{
	  if (qo_is_usable_index (consp, nodep))
	    {
	      n++;
	    }
	}

      /* allocate room for the constraint indexes */
      /* we don't have apriori knowledge about which constraints will be applied, so allocate room for all of them */
      /* qo_alloc_index(env, n) will allocate QO_INDEX structure and QO_INDEX_ENTRY structure array */
      indexp = class_entryp->index = qo_alloc_index (env, n);
      if (indexp == NULL)
	{
	  return;
	}

      indexp->n = 0;

      /* for each constraint of the class */
      for (consp = constraints; consp; consp = consp->next)
	{
	  if (!qo_is_usable_index (consp, nodep))
	    {
	      continue;		// skip it
	    }

	  uip = QO_NODE_USING_INDEX (nodep);
	  j = -1;
	  if (uip)
	    {
	      if (QO_UI_N (uip) == 0)
		{
		  /* USING INDEX NONE case, skip */
		  continue;
		}

	      /* search USING INDEX list */
	      found = false;
	      is_hint_use = is_hint_force = is_hint_ignore = false;
	      is_hint_all_except = false;

	      /* gather information */
	      for (j = 0; j < QO_UI_N (uip); j++)
		{
		  switch (QO_UI_FORCE (uip, j))
		    {
		    case PT_IDX_HINT_USE:
		      is_hint_use = true;
		      break;
		    case PT_IDX_HINT_FORCE:
		      is_hint_force = true;
		      break;
		    case PT_IDX_HINT_IGNORE:
		      is_hint_ignore = true;
		      break;
		    case PT_IDX_HINT_ALL_EXCEPT:
		      is_hint_all_except = true;
		      break;
		    }
		}

	      /* search for index in using_index clause */
	      for (j = 0; j < QO_UI_N (uip); j++)
		{
		  if (!intl_identifier_casecmp (consp->name, QO_UI_INDEX (uip, j)))
		    {
		      found = true;
		      break;
		    }
		}

	      if (QO_UI_FORCE (uip, 0) == PT_IDX_HINT_ALL_EXCEPT)
		{
		  /* USING INDEX ALL EXCEPT case */
		  if (found)
		    {
		      /* this constraint(index) is specified in USING INDEX ALL EXCEPT clause; do not use it */
		      continue;
		    }
		  if (consp->filter_predicate != NULL)
		    {
		      /* don't use filter indexes unless specified */
		      continue;
		    }
		  j = -1;
		}
	      else if (is_hint_force || is_hint_use)
		{
		  /* if any indexes are forced or used, use them */
		  if (!found || QO_UI_FORCE (uip, j) == PT_IDX_HINT_IGNORE)
		    {
		      continue;
		    }
		}
	      else
		{
		  /* no indexes are used or forced, only ignored */
		  if (found)
		    {
		      /* found as ignored; don't use */
		      continue;
		    }
		  if (consp->filter_predicate != NULL)
		    {
		      /* don't use filter indexes unless specified */
		      continue;
		    }
		  j = -1;
		}
	    }

	  bitset_init (&index_segs, env);
	  bitset_init (&index_terms, env);
	  nseg_idx = 0;

	  /* count the number of columns on this constraint */
	  if (consp->func_index_info)
	    {
	      col_num = consp->func_index_info->attr_index_start + 1;
	    }
	  else
	    {
	      for (col_num = 0; consp->attributes[col_num]; col_num++)
		{
		  ;
		}
	    }

	  if (col_num <= NELEMENTS)
	    {
	      seg_idx = seg_idx_arr;
	    }
	  else
	    {
	      /* allocate seg_idx */
	      seg_idx = (int *) malloc (sizeof (int) * col_num);
	      if (seg_idx == NULL)
		{
		  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (int) * col_num);
		  /* cannot allocate seg_idx, use seg_idx_arr instead. */
		  seg_idx = seg_idx_arr;
		  col_num = NELEMENTS;
		}
	    }

	  /* find indexed segments into 'seg_idx[]' */
	  found = qo_find_index_segs (env, consp, nodep, seg_idx, col_num, &nseg_idx, &index_segs);
	  /* 'seg_idx[nseg_idx]' array contains index no.(idx) of the segments which are found and applicable to this
	   * index(constraint) as search key in the order of the index key attribute. For example, if the index
	   * consists of attributes 'b' and 'a', and the given segments of the node are 'a(1)', 'b(2)' and 'c(3)', then
	   * the result of 'seg_idx[]' will be '{ 2, 1, -1 }'. The value -1 in 'seg_idx[] array means that no segment
	   * is specified.
	   */
	  /* If key information is required, no index segments will be found, but index scan has to be forced. */
	  if (found == true || special_index_scan == true)
	    {
	      /* if applicable index was found, add it to the node */

	      /* fill in QO_INDEX_ENTRY structure */
	      index_entryp = QO_INDEX_INDEX (indexp, indexp->n);
	      index_entryp->nsegs = nseg_idx;
	      index_entryp->seg_idxs = NULL;
	      index_entryp->rangelist_seg_idx = -1;
	      index_entryp->seg_equal_terms = NULL;
	      index_entryp->seg_other_terms = NULL;
	      if (index_entryp->nsegs > 0)
		{
		  size_t size;

		  size = sizeof (int) * index_entryp->nsegs;
		  index_entryp->seg_idxs = (int *) malloc (size);
		  if (index_entryp->seg_idxs == NULL)
		    {
		      if (seg_idx != seg_idx_arr)
			{
			  free_and_init (seg_idx);
			}
		      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, size);
		      return;
		    }

		  size = sizeof (BITSET) * index_entryp->nsegs;
		  index_entryp->seg_equal_terms = (BITSET *) malloc (size);
		  if (index_entryp->seg_equal_terms == NULL)
		    {
		      free_and_init (index_entryp->seg_idxs);
		      if (seg_idx != seg_idx_arr)
			{
			  free_and_init (seg_idx);
			}
		      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, size);
		      return;
		    }
		  index_entryp->seg_other_terms = (BITSET *) malloc (size);
		  if (index_entryp->seg_other_terms == NULL)
		    {
		      free_and_init (index_entryp->seg_equal_terms);
		      free_and_init (index_entryp->seg_idxs);
		      if (seg_idx != seg_idx_arr)
			{
			  free_and_init (seg_idx);
			}
		      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, size);
		      return;
		    }
		}
	      index_entryp->class_ = class_entryp;
	      /* j == -1 iff no USING INDEX or USING INDEX ALL EXCEPT */
	      index_entryp->force = (j == -1) ? 0 : QO_UI_FORCE (uip, j);
	      index_entryp->col_num = col_num;
	      index_entryp->key_type = NULL;
	      index_entryp->constraints = consp;

	      /* assign seg_idx[] and seg_terms[] */
	      for (j = 0; j < index_entryp->nsegs; j++)
		{
		  bitset_init (&(index_entryp->seg_equal_terms[j]), env);
		  bitset_init (&(index_entryp->seg_other_terms[j]), env);
		  index_entryp->seg_idxs[j] = seg_idx[j];
		  if (index_entryp->seg_idxs[j] != -1)
		    {
		      qo_find_index_seg_terms (env, index_entryp, j, &index_segs);
		    }
		}
	      qo_find_index_terms (env, &index_segs, index_entryp);

	      index_entryp->cover_segments = qo_is_coverage_index (env, nodep, index_entryp);

	      index_entryp->ils_prefix_len = qo_get_ils_prefix_length (env, nodep, index_entryp);

	      /* disable skip scan if loose scan is possible */
	      if (index_entryp->ils_prefix_len > 0)
		{
		  index_entryp->is_iss_candidate = false;
		}
	      else
		{
		  index_entryp->is_iss_candidate = qo_is_iss_index (env, nodep, index_entryp);
		}

	      index_entryp->statistics_attribute_name = NULL;
	      index_entryp->is_func_index = false;

	      if (index_entryp->col_num > 0)
		{
		  const char *temp_name = NULL;

		  if (consp->func_index_info && consp->func_index_info->col_id == 0)
		    {
		      index_entryp->is_func_index = true;
		    }
		  if (!index_entryp->is_func_index && consp->attributes && consp->attributes[0])
		    {
		      temp_name = consp->attributes[0]->header.name;
		      if (temp_name)
			{
			  index_entryp->statistics_attribute_name = strdup (temp_name);
			  if (index_entryp->statistics_attribute_name == NULL)
			    {
			      if (seg_idx != seg_idx_arr)
				{
				  free_and_init (seg_idx);
				}
			      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
				      sizeof (char) * (strlen (temp_name) + 1));
			      return;
			    }
			}
		    }
		}

	      (indexp->n)++;

	    }

	  bitset_delset (&(index_segs));
	  bitset_delset (&(index_terms));
	  if (seg_idx != seg_idx_arr)
	    {
	      free_and_init (seg_idx);
	    }

	}			/* for (consp = constraintp; consp; consp = consp->next) */

    }				/* for (i = 0; i < class_infop->n; i++) */
  /* class_infop->n >= 1 */

  /* find and mark indexes which are compatible across class hierarchy */

  indexp = class_infop->info[0].index;

  /* allocate room for the compatible heirarchical indexex */
  /* We'll go ahead and allocate room for each index in the top level class. This is the worst case situation and it
   * simplifies the code a bit.
   */
  /* Malloc and Init a QO_INDEX struct with n entries. */
  node_indexp = QO_NODE_INDEXES (nodep) = (QO_NODE_INDEX *) malloc (SIZEOF_NODE_INDEX (indexp->n));

  if (node_indexp == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, SIZEOF_NODE_INDEX (indexp->n));
      return;
    }

  memset (node_indexp, 0, SIZEOF_NODE_INDEX (indexp->n));

  QO_NI_N (node_indexp) = 0;

  /* if we don`t have any indexes to process, we're through if there is only one, then make sure that the head pointer
   * points to it if there are more than one, we also need to construct a linked list of compatible indexes by
   * recursively searching down the hierarchy
   */
  for (i = 0; i < indexp->n; i++)
    {
      index_entryp = QO_INDEX_INDEX (indexp, i);
      /* get compatible(equivalent) index of the next class 'index_entryp->next' points to it */
      index_entryp->next = is_index_compatible (class_infop, 1, index_entryp);

      if ((index_entryp->next != NULL) || (class_infop->n == 1))
	{
	  /* fill in QO_NODE_INDEX_ENTRY structure */
	  ni_entryp = QO_NI_ENTRY (node_indexp, QO_NI_N (node_indexp));
	  /* number of classes on the list */
	  (ni_entryp)->n = class_infop->n;
	  /* link QO_INDEX_ENTRY struture to QO_NODE_INDEX_ENTRY strucure */
	  (ni_entryp)->head = index_entryp;
	  QO_NI_N (node_indexp)++;
	}
    }				/* for (i = 0; i < indexp->n; i++) */

}

/*
 * qo_discover_indexes () -
 *   return: nothing
 *   env(in): The environment to be updated
 *
 * Note: Study each term to finish determination of whether it can use
 *	an index.  qo_analyze_term() already determined whether each
 *	term qualifies structurally, and qo_get_class_info() has
 *	determined all of the indexes that are available, so all we
 *	have to do here is combine those two pieces of information.
 */
static void
qo_discover_indexes (QO_ENV * env)
{
  int i, j, k, b, n, s;
  bool found;
  BITSET_ITERATOR bi;
  QO_NODE_INDEX *node_indexp;
  QO_NODE_INDEX_ENTRY *ni_entryp;
  QO_INDEX_ENTRY *index_entryp;
  QO_TERM *termp;
  QO_NODE *nodep;
  QO_SEGMENT *segp;

  /* iterate over all nodes and find indexes for each node */
  for (i = 0; i < env->nnodes; i++)
    {
      nodep = QO_ENV_NODE (env, i);
      if (nodep->info)
	{
	  /* find indexed segments that belong to this node and get indexes that apply to indexed segments. Note that a
	   * scan for record information or page informations should follow, there is no need to check for index (a
	   * sequential scan is needed).
	   */
	  if (!PT_IS_SPEC_FLAG_SET (QO_NODE_ENTITY_SPEC (nodep),
				    (PT_SPEC_FLAG_RECORD_INFO_SCAN | PT_SPEC_FLAG_PAGE_INFO_SCAN)))
	    {
	      qo_find_node_indexes (env, nodep);
	      if (0 < QO_NODE_INFO_N (nodep) && QO_NODE_INDEXES (nodep) != NULL)
		{
		  /* collect statistics if discovers an usable index */
		  qo_get_index_info (env, nodep);
		  continue;
		}
	      /* fall through */
	    }
	  /* fall through */
	}

      /* this node will not use an index */
      QO_NODE_INDEXES (nodep) = NULL;
    }

  /* for each terms, look indexed segements and filter out the segments which don't actually contain any indexes */
  for (i = 0; i < env->nterms; i++)
    {

      termp = QO_ENV_TERM (env, i);

      /* before, 'index_seg[]' has all possible indexed segments, that is assigned at 'qo_analyze_term()' */
      /* for all 'term.index_seg[]', examine if it really has index or not */
      k = 0;
      for (j = 0; j < termp->can_use_index; j++)
	{

	  segp = termp->index_seg[j];

	  found = false;	/* init */
	  /* for each nodes, do traverse */
	  for (b = bitset_iterate (&(QO_TERM_NODES (termp)), &bi); b != -1 && !found; b = bitset_next_member (&bi))
	    {

	      nodep = QO_ENV_NODE (env, b);

	      /* pointer to QO_NODE_INDEX structure of QO_NODE */
	      node_indexp = QO_NODE_INDEXES (nodep);
	      if (node_indexp == NULL)
		{
		  /* node has not any index skip and go ahead */
		  continue;
		}

	      /* for each index list rooted at the node */
	      for (n = 0, ni_entryp = QO_NI_ENTRY (node_indexp, 0); n < QO_NI_N (node_indexp) && !found;
		   n++, ni_entryp++)
		{

		  index_entryp = (ni_entryp)->head;

		  /* for each segments constrained by the index */
		  for (s = 0; s < index_entryp->nsegs && !found; s++)
		    {
		      if (QO_SEG_IDX (segp) == (index_entryp->seg_idxs[s]))
			{
			  /* found specified seg stop traverse */
			  found = true;

			  /* record term at segment structure */
			  bitset_add (&(QO_SEG_INDEX_TERMS (segp)), QO_TERM_IDX (termp));
			  /* indexed segment in 'index_seg[]' array */
			  termp->index_seg[k++] = termp->index_seg[j];
			}
		    }		/* for (s = 0 ... ) */

		}		/* for (n = 0 ... ) */

	    }			/* for (b = ... ) */

	}			/* for (j = 0 ... ) */

      termp->can_use_index = k;	/* dimension of 'index_seg[]' */
      /* clear unused, discarded 'index_seg[]' entries */
      while (k < j)
	{
	  termp->index_seg[k++] = NULL;
	}

    }				/* for (i = 0; i < env->nterms; i++) */

}

/*
 * qo_discover_partitions () - partition the join graph along its join edges, optionally merging multi-node key nodes
 *   return: when merge_multi_node_key is false, true iff at least one key-node merge is possible;
 *           when true, true iff the merged partitions were built within join_info capacity
 *   env(in): optimizer environment
 *   merge_multi_node_key(in): merge multi-node key nodes into the partition of their other nodes
 */
bool
qo_discover_partitions (QO_ENV * env, bool merge_multi_node_key)
{
  int N = env->nnodes;		/* The number of nodes in the join graph */
  int E = env->nedges;		/* The number of edges (in the strict sense) */
  int P = 0;			/* The number of partitions */
  int e, n, p;

  int *buddy;			/* buddy[i] is the index of another node in the same partition as i */
  int *partition;		/* partition[i] is the index of the partition to which node i belongs */
  BITSET_ITERATOR bi;
  int hi, ti, r;
  QO_TERM *term;
  QO_NODE *key_node;
  bool merged, any_merged;
  int size;
  QO_PARTITION *part;
  int M_offset, join_info_size;
  int rel_idx;

  for (p = 0; p < env->npartitions; ++p)
    {
      qo_partition_free (QO_ENV_PARTITION (env, p));
    }
  env->npartitions = 0;

  buddy = NULL;
  if (N > 0)
    {
      buddy = (int *) malloc (sizeof (int) * (2 * N));
      if (buddy == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (int) * (2 * N));
	  return false;
	}
    }
  else
    {
      return false;
    }

  partition = buddy + N;

  /*
   * This code assumes that there will be no ALLOCATE failures; if
   * there are, the buddy array will be lost.
   */

  for (n = 0; n < N; ++n)
    {
      buddy[n] = -1;
      partition[n] = -1;
    }

  for (e = 0; e < E; ++e)
    {
      term = QO_ENV_TERM (env, e);

      /*
       * Identify one of the nodes in this term, and run to the top of
       * the tree in which it resides.
       */
      hi = bitset_iterate (&(QO_TERM_NODES (term)), &bi);
      while (hi != -1 && buddy[hi] != -1)
	{
	  hi = buddy[hi];
	}

      /*
       * Now buddy up all of the other nodes encompassed by this term.
       */
      while ((ti = bitset_next_member (&bi)) != -1)
	{
	  /*
	   * Run to the top of the tree in which node[ti] resides.
	   */
	  while (buddy[ti] != -1)
	    {
	      ti = buddy[ti];
	    }
	  /*
	   * Join the two trees together.
	   */
	  if (hi != ti)
	    {
	      buddy[hi] = ti;
	    }
	}
    }

  /* A multi-node key term can merge its key node's partition into the partition of its other nodes when those share
   * one, so the planner can join the key node last by its index (planner_visit_node ()) instead of through a cross
   * join of the partitions. Other nodes in different partitions keep the partitions apart. When merge_multi_node_key
   * is false, leave buddy unchanged and only report whether a merge is possible; qo_planner_search () then plans both
   * partition shapes and keeps the cheaper one. */
  any_merged = false;
  do
    {
      merged = false;
      for (e = E; e < env->nterms; ++e)
	{
	  term = QO_ENV_TERM (env, e);
	  if (QO_TERM_CLASS (term) != QO_TC_OTHER || (key_node = qo_multi_node_key_node (term)) == NULL)
	    {
	      continue;
	    }

	  /* hi = the root of the other nodes' partition, -1 if they are in two */
	  hi = -2;
	  for (n = bitset_iterate (&(QO_TERM_NODES (term)), &bi); n != -1 && hi != -1; n = bitset_next_member (&bi))
	    {
	      if (n == QO_NODE_IDX (key_node))
		{
		  continue;
		}
	      for (r = n; buddy[r] != -1; r = buddy[r])
		{
		  ;
		}
	      hi = (hi == -2 || hi == r) ? r : -1;
	    }
	  if (hi < 0)
	    {
	      continue;
	    }

	  for (ti = QO_NODE_IDX (key_node); buddy[ti] != -1; ti = buddy[ti])
	    {
	      ;
	    }
	  if (ti == hi)
	    {
	      continue;
	    }

	  /* no merge that makes a partition too large for its join_info vector (the check after the partitions are
	   * assigned), which would skip cost-based optimization where the two partitions are planned apart */
	  size = 0;
	  for (n = 0; n < N; ++n)
	    {
	      for (r = n; buddy[r] != -1; r = buddy[r])
		{
		  ;
		}
	      size += (r == hi || r == ti) ? 1 : 0;
	    }
	  if (size > _WORDSIZE - 2 - LOG2_SIZEOF_POINTER)
	    {
	      continue;
	    }

	  any_merged = true;
	  if (!merge_multi_node_key)
	    {
	      break;
	    }

	  buddy[ti] = hi;
	  merged = true;
	}
    }
  while (merged);

  /*
   * Now assign the actual partitions.
   */
  for (n = 0; n < N; ++n)
    {
      if (partition[n] == -1)
	{
	  r = n;
	  /*
	   * Find the root of the tree to which node[n] belongs.
	   */
	  while (buddy[r] != -1)
	    {
	      r = buddy[r];
	    }
	  /*
	   * If a partition hasn't already been assigned for this tree,
	   * assign one now.
	   */
	  if (partition[r] == -1)
	    {
	      QO_PARTITION *part = QO_ENV_PARTITION (env, P);
	      QO_NODE *node = QO_ENV_NODE (env, r);
	      qo_partition_init (env, part, P);
	      bitset_add (&(QO_PARTITION_NODES (part)), r);
	      bitset_union (&(QO_PARTITION_DEPENDENCIES (part)), &(QO_NODE_DEP_SET (node)));
	      QO_NODE_PARTITION (node) = part;
	      partition[r] = P;
	      P++;
	    }
	  /*
	   * Now add node[n] to that partition.
	   */
	  if (n != r)
	    {
	      QO_PARTITION *part = QO_ENV_PARTITION (env, partition[r]);
	      QO_NODE *node = QO_ENV_NODE (env, n);
	      partition[n] = partition[r];
	      bitset_add (&(QO_PARTITION_NODES (part)), n);
	      bitset_union (&(QO_PARTITION_DEPENDENCIES (part)), &(QO_NODE_DEP_SET (node)));
	      QO_NODE_PARTITION (node) = part;
	    }
	}
    }

  env->npartitions = P;

  /*
   * Now go build the edge sets that correspond to each partition,
   * i.e., the set of edges that connect the nodes in each partition.
   */
  M_offset = 0;			/* init */
  for (p = 0; p < P; ++p)
    {
      part = QO_ENV_PARTITION (env, p);

      for (e = 0; e < E; ++e)
	{
	  QO_TERM *edge = QO_ENV_TERM (env, e);

	  if (bitset_subset (&(QO_PARTITION_NODES (part)), &(QO_TERM_NODES (edge)))
	      && !bitset_is_empty (&(QO_TERM_NODES (edge))))
	    {
	      bitset_add (&(QO_PARTITION_EDGES (part)), e);
	    }
	}
      /* alloc size check 2: for signed max int. 2**30 is positive, 2**31 is negative LOG2_SIZEOF_POINTER:
       * log2(sizeof(QO_INFO *))
       */
      if (bitset_cardinality (&(QO_PARTITION_NODES (part))) > _WORDSIZE - 2 - LOG2_SIZEOF_POINTER)
	{
	  /* The join_info vector is indexed by a subset bitmask of the partition's nodes, so it holds
	   * 2**nodes entries and its byte size stops fitting in a signed int past this many nodes.
	   * Optimization gives up on the whole query here and the statement runs with the syntactic
	   * join order, which is a legitimate fallback -- but it used to happen without a word to the
	   * user, so a 28-table query silently lost cost-based join ordering and index selection while
	   * a 27-table one kept it. Report it: the warning lands in the error log, and the plan dump
	   * (SET OPTIMIZATION LEVEL) says the plan was not generated instead of printing nothing. */
	  er_set (ER_NOTIFICATION_SEVERITY, ARG_FILE_LINE, ER_QO_SET_SIZE_EXCEEDED, 0);
	  er_log_debug (ARG_FILE_LINE,
			"cost-based optimization skipped: a join partition has %d tables, "
			"more than the %d the join_info vector can index\n",
			bitset_cardinality (&(QO_PARTITION_NODES (part))), _WORDSIZE - 2 - LOG2_SIZEOF_POINTER);

	  if (buddy)
	    {
	      free_and_init (buddy);
	    }
	  QO_ABORT (env);
	}

      /* set the starting point the join_info vector that correspond to each partition. */
      if (p > 0)
	{
	  QO_PARTITION_M_OFFSET (part) = M_offset;
	}
      join_info_size = QO_JOIN_INFO_SIZE (part);
      if (INT_MAX - M_offset * sizeof (QO_INFO *) < join_info_size * sizeof (QO_INFO *))
	{
	  if (buddy)
	    {
	      free_and_init (buddy);
	    }
	  if (merge_multi_node_key)
	    {
	      return false;
	    }
	  QO_ABORT (env);
	}
      M_offset += join_info_size;

      /* set the relative id of nodes in the partition */
      rel_idx = 0;		/* init */
      for (hi = bitset_iterate (&(QO_PARTITION_NODES (part)), &bi); hi != -1; hi = bitset_next_member (&bi))
	{
	  QO_NODE_REL_IDX (QO_ENV_NODE (env, hi)) = rel_idx;
	  rel_idx++;
	}
    }

  if (buddy)
    {
      free_and_init (buddy);
    }

  return any_merged;
}

/*
 * qo_assign_eq_classes () -
 *   return:
 *   env(in):
 */
static void
qo_assign_eq_classes (QO_ENV * env)
{
  int i;
  QO_EQCLASS **eq_map;
  BITSET segs;

  bitset_init (&segs, env);

  eq_map = NULL;
  if (env->nsegs > 0)
    {
      eq_map = (QO_EQCLASS **) malloc (sizeof (QO_EQCLASS *) * env->nsegs);
      if (eq_map == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (QO_EQCLASS *) * env->nsegs);
	  return;
	}
    }

  for (i = 0; i < env->nsegs; ++i)
    {
      eq_map[i] = NULL;
    }

  for (i = 0; i < env->nedges; i++)
    {
      QO_TERM *term;

      term = QO_ENV_TERM (env, i);
      if (QO_TERM_NOMINAL_SEG (term))
	{
	  bitset_union (&segs, &(QO_TERM_SEGS (term)));
	}
    }

  /*
   * Now examine each segment and see if it should be assigned to an
   * equivalence class.
   */
  for (i = 0; i < env->nsegs; ++i)
    {
      if (!BITSET_MEMBER (segs, i))
	{
	  continue;
	}

      if (eq_map[i] == NULL)
	{
	  QO_SEGMENT *root, *seg;
	  seg = QO_ENV_SEG (env, i);

	  /*
	   * Find the root of the tree in which this segment resides.
	   */
	  for (root = seg; QO_SEG_EQ_ROOT (root); root = QO_SEG_EQ_ROOT (root))
	    {
	      ;
	    }
	  /*
	   * Assign a new EqClass to that root if one hasn't already
	   * been assigned.
	   */
	  if (eq_map[QO_SEG_IDX (root)] == NULL)
	    {
	      qo_eqclass_add ((eq_map[QO_SEG_IDX (root)] = qo_eqclass_new (env)), root);
	    }
	  /*
	   * Now add the original segment to the same equivalence
	   * class.
	   */
	  if (root != seg)
	    {
	      qo_eqclass_add (eq_map[QO_SEG_IDX (root)], seg);
	    }
	  eq_map[i] = eq_map[QO_SEG_IDX (root)];
	}
    }

  bitset_delset (&segs);
  if (eq_map)
    {
      free_and_init (eq_map);
    }

  /*
   * Now squirrel away the eqclass info for each term so that we don't
   * have to keep recomputing it when searching the plan space.  Note
   * that this not really meaningful unless all of the segments in the
   * term are in the same equivalence class as the first one.  However,
   * since we're only supposed to use this information when examining
   * join or path terms, and since that condition holds for those
   * terms, this should be ok.
   */
  for (i = 0; i < env->nedges; i++)
    {
      QO_TERM *term = QO_ENV_TERM (env, i);
      QO_SEGMENT *seg = QO_TERM_NOMINAL_SEG (term);

      if (seg)
	{
	  QO_TERM_EQCLASS (term) = QO_SEG_EQCLASS (seg);
	}
      else if (QO_TERM_IS_FLAGED (term, QO_TERM_MERGEABLE_EDGE))
	{
	  QO_TERM_EQCLASS (term) = qo_eqclass_new (env);
	  QO_EQCLASS_TERM (QO_TERM_EQCLASS (term)) = term;
	}
      else
	{
	  QO_TERM_EQCLASS (term) = QO_UNORDERED;
	}
    }
}

/*
 * qo_row_snapshot_apply () - re-derive join selectivities from the rows filtered nodes select
 *   return: NO_ERROR, or the error of a read that aborted the transaction, lost the server or was cancelled
 *   env(in): optimizer environment, after qo_discover_edges ()
 *   repriced(out): true when a join term's selectivity was rewritten
 *
 * A code/dimension table filtered by a constant and joined to a large table on its key gets the
 * join estimated at 1/NDV, because the planner does not know WHICH key the constant selects:
 * histograms are kept per column, so the pair ('release dates', 16) is lost at collection time
 * (JOB 19c: 124x underestimate, 37x slower than the reference). For a node joined by an equality
 * this pass reads the rows its constant sargs select from the table, through an index
 * (row_snapshot_cl.hpp), and, for every equi-join term the node takes part in, replaces the term's
 * selectivity with the mean over those rows of the OTHER column's equality estimate for that row's
 * key:
 *
 *     sel = (1 / k) * SUM_i P (other.col = v_i)
 *
 * The node's own selectivity becomes k over the table's rows. Nothing else changes: no derived
 * term is injected, so the value reaches qo_iscan_cost () through the very join-term selectivity
 * the index scan cost already reads. Every failure along the way -- a node not joined by an
 * equality, a system class, a predicate the pass cannot evaluate, no index on a filter column (a
 * class of at most ROW_SNAPSHOT_HINT_SCAN_ROWS rows is scanned when the statement is hinted), no
 * row or more than row_snapshot_max_rows rows selected, a key the histogram cannot price, a join
 * between two snapshot nodes -- leaves that node or term exactly as the histogram pass estimated it.
 */
static int
qo_row_snapshot_apply (QO_ENV * env, bool * repriced)
{
  PARSER_CONTEXT *parser = QO_ENV_PARSER (env);
  int n, t, f, n_filters, column, other, max_rows, error = NO_ERROR;
  QO_NODE *node;
  QO_TERM *term;
  BITSET_ITERATOR iter;
  ROW_SNAPSHOT *columns;
  ROW_SNAPSHOT **snapshots;
  ROW_SNAPSHOT_FILTER *filters;
  PT_NODE *pt_expr, *lhs, *rhs, *my_name, *other_name;
  UINTPTR spec_id;
  PT_HINT_ENUM hint;
  double sel;
  bool ok;

  /* the rows only price joins: a single-table statement reads nothing. NO_ROW_SNAPSHOT turns the
   * reading off for the query block, ROW_SNAPSHOT turns it on even with the parameter at 0. */
  hint = (QO_ENV_PT_TREE (env) != NULL && QO_ENV_PT_TREE (env)->node_type == PT_SELECT)
    ? QO_ENV_PT_TREE (env)->info.query.q.select.hint : PT_HINT_NONE;
  max_rows = row_snapshot_max_rows ();
  if (max_rows <= 0 && (hint & PT_HINT_ROW_SNAPSHOT))
    {
      max_rows = ROW_SNAPSHOT_HINT_MAX_ROWS;
    }
  /* A statement compiled without the XASL cache -- a trigger action at every firing, a statement
   * that cannot be prepared (a stored function call), any statement with the cache off -- would
   * read again at every execution, with nothing to keep the plan for. */
  if (max_rows <= 0 || (hint & PT_HINT_NO_ROW_SNAPSHOT) || env->nnodes < 2 || parser->flag.compile_uncached)
    {
      return NO_ERROR;
    }

  /* scratch for this call only: parser memory would stay until the parser is freed, one array per
   * compilation of the statement */
  snapshots = (ROW_SNAPSHOT **) malloc (env->nnodes * sizeof (ROW_SNAPSHOT *));
  if (snapshots == NULL)
    {
      return NO_ERROR;
    }
  for (n = 0; n < env->nnodes; n++)
    {
      snapshots[n] = NULL;
    }

  /* (a) every filtered node joined by an equality: the rows its constant sargs select, k of them */
  for (n = 0; n < env->nnodes; n++)
    {
      node = QO_ENV_NODE (env, n);

      /* one real class (no hierarchy or partition set), filtered */
      if (QO_NODE_INFO (node) == NULL || QO_NODE_INFO_N (node) != 1 || QO_NODE_INFO (node)->info[0].mop == NULL
	  || QO_NODE_INFO (node)->info[0].smclass == NULL || PT_SPEC_IS_DERIVED (QO_NODE_ENTITY_SPEC (node))
	  || PT_SPEC_IS_CTE (QO_NODE_ENTITY_SPEC (node))
	  || QO_NODE_ENTITY_SPEC (node)->info.spec.meta_class == PT_META_CLASS
	  || bitset_is_empty (&(QO_NODE_SARGS (node))))
	{
	  continue;
	}

      /* joined to another node by an equality the pass can price, or reading buys nothing */
      ok = false;
      for (t = 0; t < env->nterms && !ok; t++)
	{
	  term = QO_ENV_TERM (env, t);
	  ok = qo_row_snapshot_join_term (term) && BITSET_MEMBER (QO_TERM_NODES (term), n);
	}
      if (!ok)
	{
	  continue;
	}

      /* every predicate on this node alone has to be a sarg this pass can evaluate, or the node
       * keeps its estimate: a filter left out would make k too large */
      ok = true;
      for (t = 0; t < env->nterms && ok; t++)
	{
	  term = QO_ENV_TERM (env, t);
	  if (QO_TERM_CLASS (term) != QO_TC_SARG && bitset_cardinality (&(QO_TERM_NODES (term))) == 1
	      && BITSET_MEMBER (QO_TERM_NODES (term), n))
	    {
	      ok = false;
	    }
	}
      if (!ok)
	{
	  continue;
	}

      columns = row_snapshot_columns (QO_NODE_INFO (node)->info[0].smclass);
      if (columns == NULL)
	{
	  continue;		/* a system class */
	}
      spec_id = QO_NODE_ENTITY_SPEC (node)->info.spec.id;
      n_filters = bitset_cardinality (&(QO_NODE_SARGS (node)));
      filters = (ROW_SNAPSHOT_FILTER *) calloc (n_filters, sizeof (ROW_SNAPSHOT_FILTER));
      if (filters == NULL)
	{
	  row_snapshot_free (columns);
	  break;
	}
      f = 0;
      for (t = bitset_iterate (&(QO_NODE_SARGS (node)), &iter); t != -1 && ok; t = bitset_next_member (&iter))
	{
	  term = QO_ENV_TERM (env, t);
	  /* the shapes it accepts, OR chains of one column's equalities included, are checked there */
	  if (QO_TERM_CLASS (term) != QO_TC_SARG
	      || !row_snapshot_filter_prepare (parser, columns, QO_NODE_INFO (node)->info[0].mop, spec_id,
					       QO_TERM_PT_EXPR (term), &filters[f++]))
	    {
	      ok = false;
	    }
	  else
	    {
	      /* how many rows the read goes through, when it goes through this filter's index */
	      filters[f - 1].selectivity = QO_TERM_SELECTIVITY (term);
	    }
	}
      if (ok)
	{
	  /* NULL without an index on a filter column, with an index range expected too large, past
	   * max_rows rows or with none: the histograms keep the estimate. Hinted ROW_SNAPSHOT, a class
	   * the statistics count as small is read without the index too. */
	  snapshots[n] = row_snapshot_read (QO_NODE_INFO (node)->info[0].mop, QO_NODE_INFO (node)->info[0].smclass,
					    columns, filters, f, max_rows, (hint & PT_HINT_ROW_SNAPSHOT)
					    && QO_NODE_NCARD (node) <= ROW_SNAPSHOT_HINT_SCAN_ROWS,
					    (double) QO_NODE_NCARD (node), &error);
	}
      for (t = 0; t < f; t++)
	{
	  row_snapshot_filter_clear (&filters[t]);
	}
      free_and_init (filters);
      row_snapshot_free (columns);
      if (error != NO_ERROR)
	{
	  /* the read lost the transaction (rolled back by the server), the server or the user's
	   * cancel: the statement fails with that error, as its own execution would have. Planning
	   * stops here -- a rolled-back transaction has given back the classes it held. */
	  PT_ERRORc (parser, QO_ENV_PT_TREE (env), er_msg ());
	  break;
	}
      if (snapshots[n] == NULL)
	{
	  continue;
	}

      /* the node's own output is the k rows read, of the rows the statistics counted */
      QO_NODE_SELECTIVITY (node) = MIN (1.0, (double) snapshots[n]->n_rows / (double) MAX (1, QO_NODE_NCARD (node)));
      QO_NODE_SNAPSHOT_CARD (node) = snapshots[n]->n_rows;
    }

  /* (b) every equi-join term a snapshot node takes part in */
  for (t = 0; t < env->nterms; t++)
    {
      term = QO_ENV_TERM (env, t);
      if (!qo_row_snapshot_join_term (term))
	{
	  continue;
	}
      pt_expr = QO_TERM_PT_EXPR (term);
      lhs = pt_expr->info.expr.arg1;
      rhs = pt_expr->info.expr.arg2;

      n = bitset_iterate (&(QO_TERM_NODES (term)), &iter);
      other = bitset_next_member (&iter);
      if (snapshots[n] == NULL)
	{
	  int swap = n;

	  n = other;
	  other = swap;
	}
      if (n < 0 || other < 0 || snapshots[n] == NULL)
	{
	  continue;
	}
      if (snapshots[other] != NULL)
	{
	  /* both sides were filtered on their rows: each side's estimate reads the other side's
	   * unfiltered histogram, so neither is the join's selectivity -- keep the histogram one */
	  continue;
	}

      spec_id = QO_NODE_ENTITY_SPEC (QO_ENV_NODE (env, n))->info.spec.id;
      if (lhs->info.name.spec_id == spec_id)
	{
	  my_name = lhs;
	  other_name = rhs;
	}
      else if (rhs->info.name.spec_id == spec_id)
	{
	  my_name = rhs;
	  other_name = lhs;
	}
      else
	{
	  continue;
	}

      node = QO_ENV_NODE (env, n);
      column = row_snapshot_column (snapshots[n], QO_NODE_INFO (node)->info[0].mop, my_name->info.name.original);
      if (!row_snapshot_join_selectivity (snapshots[n], column, other_name, other_name->info.name.null_frequency, &sel))
	{
	  continue;		/* this term keeps its histogram estimate; the next term is independent */
	}
      QO_TERM_SELECTIVITY (term) = sel;
      QO_TERM_SET_FLAG (term, QO_TERM_SEL_FROM_SNAPSHOT);
      *repriced = true;
    }

  for (n = 0; n < env->nnodes; n++)
    {
      row_snapshot_free (snapshots[n]);
    }
  free_and_init (snapshots);
  return error;
}

/* `a.col = b.col` between two nodes, the one join shape qo_row_snapshot_apply () prices */
static bool
qo_row_snapshot_join_term (QO_TERM * term)
{
  PT_NODE *pt_expr = QO_TERM_PT_EXPR (term);

  return (QO_TERM_CLASS (term) == QO_TC_JOIN && QO_TERM_IS_FLAGED (term, QO_TERM_EQUAL_OP)
	  && QO_TERM_IS_FLAGED (term, QO_TERM_SINGLE_PRED) && bitset_cardinality (&(QO_TERM_NODES (term))) == 2
	  && pt_expr != NULL && pt_expr->node_type == PT_EXPR && pt_expr->info.expr.op == PT_EQ
	  && pt_expr->info.expr.arg1 != NULL && pt_expr->info.expr.arg1->node_type == PT_NAME
	  && pt_expr->info.expr.arg2 != NULL && pt_expr->info.expr.arg2->node_type == PT_NAME);
}

/*
 * qo_generate_implied_join_terms () - Generate implied join terms from
 *   segment equivalence groups using transitive closure.
 *   env(in):
 *
 * Note: Builds a segment union-find from unconditional inner-join equi-join edge terms
 *   only, then appends join terms for every missing node pair of each group at the end
 *   of env->terms; qo_discover_edges() — called right after — folds them into the edge zone.
 */
static void
qo_generate_implied_join_terms (QO_ENV * env)
{
  int i;
  QO_IMPLIED_JOIN_PAIR *pairs = NULL;
  int pair_count = 0, pair_cap = 0;
  PARSER_CONTEXT *parser;
  int *root_arr = NULL;
  int *segs_arr = NULL;

  if (env->nsegs == 0)
    {
      return;
    }

  root_arr = (int *) malloc (sizeof (int) * env->nsegs);
  if (root_arr == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (int) * env->nsegs);
      return;
    }

  segs_arr = (int *) malloc (sizeof (int) * env->nsegs);
  if (segs_arr == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (int) * env->nsegs);
      free_and_init (root_arr);
      return;
    }

  qo_build_implied_seg_roots (env, root_arr);

  if (qo_collect_implied_join_pairs (env, root_arr, segs_arr, &pairs, &pair_count, &pair_cap) != 0 || pair_count == 0)
    {
      if (pairs)
	{
	  free_and_init (pairs);
	}
      free_and_init (root_arr);
      free_and_init (segs_arr);
      return;
    }

  /* No longer needed below; free before the qo_add_term() loop so that a longjmp
   * from qo_abort() cannot bypass their cleanup. */
  free_and_init (root_arr);
  free_and_init (segs_arr);

  /* Hand pairs to the env so qo_env_free() releases it should qo_add_term() longjmp below. */
  env->implied_pairs = pairs;

  parser = QO_ENV_PARSER (env);

  for (i = 0; i < pair_count; i++)
    {
      QO_SEGMENT *head_seg = pairs[i].head_seg;
      QO_SEGMENT *tail_seg = pairs[i].tail_seg;
      PT_NODE *pt_expr;
      QO_TERM *term;

      /* Pre-allocated capacity (C(nnodes,2)) may be exhausted when the same node pair
       * appears across multiple independent eqclasses.  Stop gracefully rather than overflow. */
      if (env->nterms >= env->Nterms)
	{
	  break;
	}

      if (parser == NULL)
	{
	  continue;
	}

      pt_expr = parser_new_node (parser, PT_EXPR);
      if (pt_expr == NULL)
	{
	  continue;
	}

      pt_expr->info.expr.op = PT_EQ;
      pt_expr->info.expr.arg1 = parser_copy_tree (parser, QO_SEG_PT_NODE (head_seg));
      pt_expr->info.expr.arg2 = parser_copy_tree (parser, QO_SEG_PT_NODE (tail_seg));

      if (pt_expr->info.expr.arg1 == NULL || pt_expr->info.expr.arg2 == NULL)
	{
	  parser_free_tree (parser, pt_expr);
	  continue;
	}
      pt_expr->type_enum = PT_TYPE_LOGICAL;

      term = qo_add_term (pt_expr, PREDICATE_TERM, env);
      QO_TERM_SET_FLAG (term, QO_TERM_IMPLIED);
      QO_TERM_SET_FLAG (term, QO_TERM_COPY_PT_EXPR);
    }

  env->implied_pairs = NULL;
  free_and_init (pairs);
}

/*
 * qo_build_implied_seg_roots () - Build the segment union-find used for
 *   implied join term generation.
 *   env(in):
 *   root_arr(out): caller-allocated array of env->nsegs entries; on return,
 *	  root_arr[i] is the canonical root of segment i.
 *
 * Note: Unions only unconditional inner-join equi-join edge terms.  Conditional
 *   equalities (outer-join edge, AFTER/DURING_JOIN; cf. the global eq_root) must not
 *   seed the closure: an inner term derived across an outer-join boundary changes results.
 */
static void
qo_build_implied_seg_roots (QO_ENV * env, int *root_arr)
{
  int ti, t;
  BITSET suppliers;

  for (ti = 0; ti < env->nsegs; ti++)
    {
      root_arr[ti] = ti;
    }

  bitset_init (&suppliers, env);

  for (t = 0; t < env->nterms; t++)
    {
      QO_TERM *jterm = QO_ENV_TERM (env, t);
      QO_SEGMENT *s1, *s2;
      PT_NODE *tpe;
      int r1, r2;

      /* only the terms that qo_analyze_term () let into an equivalence class */
      if (!QO_INNER_JOIN_TERM (jterm) || QO_TERM_NOMINAL_SEG (jterm) == NULL)
	{
	  continue;
	}
      if (QO_ON_COND_TERM (jterm))
	{
	  QO_NODE *jon = QO_ENV_NODE (env, QO_TERM_LOCATION (jterm));
	  if (QO_NODE_PT_JOIN_TYPE (jon) == PT_JOIN_INNER)
	    {
	      BITSET_CLEAR (suppliers);
	      qo_get_on_cond_null_suppliers (env, jon, &suppliers);
	      if (!bitset_is_empty (&suppliers))
		{
		  continue;	/* reads a null-supplied node; conditional, not an unconditional edge */
		}
	    }
	}
      /* Always-true transitive copies from qo_reduce_equality_terms would only yield terms
       * demoted to QO_TC_DUMMY_JOIN, so they do not seed the union-find either. */
      tpe = QO_TERM_PT_EXPR (jterm);
      if (tpe != NULL && PT_EXPR_INFO_IS_FLAGED (tpe, PT_EXPR_INFO_TRANSITIVE))
	{
	  continue;
	}
      s1 = QO_TERM_SEG (jterm);
      s2 = QO_TERM_OID_SEG (jterm);
      if (s1 == NULL || s2 == NULL)
	{
	  continue;
	}
      r1 = QO_SEG_IDX (s1);
      while (root_arr[r1] != r1)
	{
	  root_arr[r1] = root_arr[root_arr[r1]];
	  r1 = root_arr[r1];
	}
      r2 = QO_SEG_IDX (s2);
      while (root_arr[r2] != r2)
	{
	  root_arr[r2] = root_arr[root_arr[r2]];
	  r2 = root_arr[r2];
	}
      if (r1 != r2)
	{
	  root_arr[r1] = r2;
	}
    }

  /* Flatten so root_arr[i] is the canonical root of segment i. */
  for (ti = 0; ti < env->nsegs; ti++)
    {
      int r = ti;
      while (root_arr[r] != r)
	{
	  r = root_arr[r];
	}
      root_arr[ti] = r;
    }

  bitset_delset (&suppliers);
}

/*
 * qo_collect_implied_join_pairs () - Collect candidate implied join
 *   segment pairs using the caller-built segment union-find (root_arr).
 *   return: 0 on success, -1 on memory allocation failure
 *   env(in):
 *   root_arr(in): Pre-built segment-to-root mapping (size env->nsegs); caller owns allocation.
 *   segs_arr(in): Scratch buffer of size env->nsegs for collecting group segments; caller owns.
 *   pairs_p(in/out): Pointer to the dynamically growing pairs array
 *   count_p(in/out): Pointer to the current number of collected pairs
 *   cap_p(in/out): Pointer to the current capacity of the pairs array
 *
 * Note: env->nsegs must be > 0 and root_arr/segs_arr must be non-NULL.  Emits one pair per
 *   node pair that shares a 3+ segment group but has no direct (or after/during-join) term.
 */
static int
qo_collect_implied_join_pairs (QO_ENV * env, int *root_arr, int *segs_arr,
			       QO_IMPLIED_JOIN_PAIR ** pairs_p, int *count_p, int *cap_p)
{
  int i, j, k, t;
  int nsegs;
  QO_SEGMENT *seg1, *seg2, *head_seg, *tail_seg, *nom;
  QO_NODE *node1, *node2, *head_node, *tail_node;
  QO_TERM *term;
  bool already_has_term;

  /* Process each segment that is its own root (i.e., the canonical root of a group). */
  for (i = 0; i < env->nsegs; i++)
    {
      if (root_arr[i] != i)
	{
	  continue;
	}

      /* Collect all segments belonging to this group into the caller-provided scratch buffer. */
      nsegs = 0;
      for (j = 0; j < env->nsegs; j++)
	{
	  if (root_arr[j] != i)
	    {
	      continue;
	    }
	  segs_arr[nsegs++] = j;
	}

      /* A two-segment group is always united by the direct edge term that merged it,
       * so no new implied pair can come out of it; require at least three segments. */
      if (nsegs < 3)
	{
	  continue;
	}

      /* Emit one pair per (head_node, tail_node); also check already-collected pairs
       * to avoid duplicates when the same node has multiple segments in the eqclass. */
      int group_start_count = *count_p;
      for (j = 0; j < nsegs; j++)
	{
	  for (k = j + 1; k < nsegs; k++)
	    {
	      seg1 = QO_ENV_SEG (env, segs_arr[j]);
	      seg2 = QO_ENV_SEG (env, segs_arr[k]);
	      node1 = QO_SEG_HEAD (seg1);
	      node2 = QO_SEG_HEAD (seg2);

	      if (QO_NODE_IDX (node1) == QO_NODE_IDX (node2))
		{
		  continue;
		}

	      if (QO_NODE_IDX (node1) < QO_NODE_IDX (node2))
		{
		  head_seg = seg1;
		  tail_seg = seg2;
		  head_node = node1;
		  tail_node = node2;
		}
	      else
		{
		  head_seg = seg2;
		  tail_seg = seg1;
		  head_node = node2;
		  tail_node = node1;
		}

	      already_has_term = false;
	      for (t = 0; t < env->nterms; t++)
		{
		  term = QO_ENV_TERM (env, t);
		  /* Also check AFTER/DURING_JOIN: QO_TC_JOIN terms reclassified by
		   * qo_classify_outerjoin_terms retain NOMINAL_SEG/HEAD/TAIL. */
		  if (!QO_IS_EDGE_TERM (term)
		      && QO_TERM_CLASS (term) != QO_TC_AFTER_JOIN && QO_TERM_CLASS (term) != QO_TC_DURING_JOIN)
		    {
		      continue;
		    }
		  /* DUMMY_JOIN carries no column equality; skip it. */
		  if (QO_TERM_CLASS (term) == QO_TC_DUMMY_JOIN)
		    {
		      continue;
		    }
		  nom = QO_TERM_NOMINAL_SEG (term);
		  if (nom == NULL || root_arr[QO_SEG_IDX (nom)] != i)
		    {
		      continue;
		    }
		  if ((QO_TERM_HEAD (term) == head_node && QO_TERM_TAIL (term) == tail_node)
		      || (QO_TERM_HEAD (term) == tail_node && QO_TERM_TAIL (term) == head_node))
		    {
		      already_has_term = true;
		      break;
		    }
		}

	      if (!already_has_term)
		{
		  for (t = group_start_count; t < *count_p; t++)
		    {
		      if (QO_SEG_HEAD ((*pairs_p)[t].head_seg) == head_node
			  && QO_SEG_HEAD ((*pairs_p)[t].tail_seg) == tail_node)
			{
			  already_has_term = true;
			  break;
			}
		    }
		}

	      if (already_has_term)
		{
		  continue;
		}

	      if (*count_p >= *cap_p)
		{
		  int new_cap = (*cap_p == 0) ? 8 : (*cap_p * 2);
		  QO_IMPLIED_JOIN_PAIR *np =
		    (QO_IMPLIED_JOIN_PAIR *) realloc (*pairs_p, sizeof (QO_IMPLIED_JOIN_PAIR) * new_cap);
		  if (np == NULL)
		    {
		      return -1;
		    }
		  *pairs_p = np;
		  *cap_p = new_cap;
		}

	      (*pairs_p)[*count_p].head_seg = head_seg;
	      (*pairs_p)[*count_p].tail_seg = tail_seg;
	      (*count_p)++;
	    }
	}
    }

  return 0;
}

/*
 * qo_env_dump () -
 *   return:
 *   env(in):
 *   f(in):
 */
static void
qo_env_dump (QO_ENV * env, FILE * f)
{
  int i;

  if (env->pt_tree->node_type == PT_SELECT && env->pt_tree->info.query.is_subquery == PT_IS_CTE_NON_REC_SUBQUERY)
    {
      fprintf (f, "Non recursive part of CTE:\n");
    }
  else if (env->pt_tree->node_type == PT_SELECT && env->pt_tree->info.query.is_subquery == PT_IS_CTE_REC_SUBQUERY)
    {
      fprintf (f, "Recursive part of CTE:\n");
    }

  if (f == NULL)
    {
      f = stdout;
    }

  if (env->nsegs)
    {
      fprintf (f, "Join graph segments (f indicates final):\n");
      for (i = 0; i < env->nsegs; ++i)
	{
	  QO_SEGMENT *seg = QO_ENV_SEG (env, i);
	  int extra_info = 0;

	  fprintf (f, "seg[%d]: ", i);
	  qo_seg_fprint (seg, f);

	  PUT_FLAG (BITSET_MEMBER (env->final_segs, i), "f");
	  /*
	   * Put extra flags here.
	   */
	  fputs (extra_info ? ")\n" : "\n", f);
	}
    }

  if (env->nnodes)
    {
      fprintf (f, "Join graph nodes:\n");
      for (i = 0; i < env->nnodes; ++i)
	{
	  QO_NODE *node = QO_ENV_NODE (env, i);
	  fprintf (f, "node[%d]: ", i);
	  qo_node_dump (node, f);
	  fputs ("\n", f);
	}
    }

  if (env->neqclasses)
    {
      fprintf (f, "Join graph equivalence classes:\n");
      for (i = 0; i < env->neqclasses; ++i)
	{
	  fprintf (f, "eqclass[%d]: ", i);
	  qo_eqclass_dump (QO_ENV_EQCLASS (env, i), f);
	  fputs ("\n", f);
	}
    }

  /*
   * Notice that we blow off printing the edge structures themselves,
   * and just print the term that gives rise to the edge.  Also notice
   * the way edges and terms are separated: we don't reset the counter
   * for non-edge terms.
   */
  if (env->nedges)
    {
      fputs ("Join graph edges:\n", f);
      for (i = 0; i < env->nedges; ++i)
	{
	  fprintf (f, "term[%d]: ", i);
	  qo_term_dump (QO_ENV_TERM (env, i), f);
	  fputs ("\n", f);
	}
    }

  if (env->nterms - env->nedges)
    {
      fputs ("Join graph terms:\n", f);
      for (i = env->nedges; i < env->nterms; ++i)
	{
	  fprintf (f, "term[%d]: ", i);
	  qo_term_dump (QO_ENV_TERM (env, i), f);
	  fputs ("\n", f);
	}
    }

  if (env->nsubqueries)
    {
      fputs ("Join graph subqueries:\n", f);
      for (i = 0; i < env->nsubqueries; ++i)
	{
	  fprintf (f, "subquery[%d]: ", i);
	  qo_subquery_dump (env, &env->subqueries[i], f);
	  fputs ("\n", f);
	}
    }

  if (env->npartitions > 1)
    {
      fputs ("Join graph partitions:\n", f);
      for (i = 0; i < env->npartitions; ++i)
	{
	  fprintf (f, "partition[%d]: ", i);
	  qo_partition_dump (QO_ENV_PARTITION (env, i), f);
	  fputs ("\n", f);
	}
    }

  fflush (f);
}

/*
 * qo_node_clear () -
 *   return:
 *   env(in):
 *   idx(in):
 */
static void
qo_node_clear (QO_ENV * env, int idx)
{
  QO_NODE *node = QO_ENV_NODE (env, idx);

  QO_NODE_ENV (node) = env;
  QO_NODE_ENTITY_SPEC (node) = NULL;
  QO_NODE_PARTITION (node) = NULL;
  QO_NODE_OID_SEG (node) = NULL;
  QO_NODE_SELECTIVITY (node) = 1.0;
  QO_NODE_IDX (node) = idx;
  QO_NODE_INFO (node) = NULL;
  QO_NODE_NCARD (node) = 0;
  QO_NODE_TCARD (node) = 0;
  QO_NODE_ORDERED_LIST (node) = false;
  QO_NODE_NAME (node) = NULL;
  QO_NODE_INDEXES (node) = NULL;
  QO_NODE_USING_INDEX (node) = NULL;

  bitset_init (&(QO_NODE_EQCLASSES (node)), env);
  bitset_init (&(QO_NODE_SARGS (node)), env);
  bitset_init (&(QO_NODE_DEP_SET (node)), env);
  bitset_init (&(QO_NODE_SUBQUERIES (node)), env);
  bitset_init (&(QO_NODE_SEGS (node)), env);
  bitset_init (&(QO_NODE_OUTER_DEP_SET (node)), env);
  bitset_init (&(QO_NODE_SEMI_ANTI_DEP_SET (node)), env);

  QO_NODE_HINT (node) = PT_HINT_NONE;
}

/*
 * qo_node_free () -
 *   return:
 *   node(in):
 */
static void
qo_node_free (QO_NODE * node)
{
  bitset_delset (&(QO_NODE_EQCLASSES (node)));
  bitset_delset (&(QO_NODE_SARGS (node)));
  bitset_delset (&(QO_NODE_DEP_SET (node)));
  bitset_delset (&(QO_NODE_SEGS (node)));
  bitset_delset (&(QO_NODE_SUBQUERIES (node)));
  bitset_delset (&(QO_NODE_OUTER_DEP_SET (node)));
  bitset_delset (&(QO_NODE_SEMI_ANTI_DEP_SET (node)));
  qo_free_class_info (QO_NODE_ENV (node), QO_NODE_INFO (node));
  if (QO_NODE_INDEXES (node))
    {
      qo_free_node_index_info (QO_NODE_ENV (node), QO_NODE_INDEXES (node));
    }
  if (QO_NODE_USING_INDEX (node))
    {
      free_and_init (QO_NODE_USING_INDEX (node));
    }
}

/*
 * qo_derived_term_origin () - the predicate a derived restriction was extracted from
 *   return: the origin term, or NULL when no candidate exists at all
 *   env(in):
 *   derived(in): a term flagged QO_TERM_OR_DERIVED or QO_TERM_LIKE_DERIVED_RANGE
 *   idx(in): index of derived, so it cannot pair with itself
 *   taken(in/out): bitset of terms already paired, so several derived terms spread over the
 *		    origins available instead of piling onto the first one
 *
 * Note: the pairing is recovered structurally rather than carried on the parse nodes: the
 *	 rewrite passes that run between the extraction and this point rebuild predicates
 *	 without preserving annotations of their own.
 *
 *	 An OR-derived term comes from an OR factor kept whole, and its origin is a disjunction
 *	 whose nodes and segments cover the derived term's own.  The candidates depend on its kind
 *	 (qo_extract_or_restrictions ()):
 *	 - a restriction on one spec (QO_TERM_OR_DERIVED) comes from a user factor over several
 *	   specs, never from another derived term nor from a factor over its spec alone;
 *	 - a key range on one column (QO_TERM_OR_DERIVED_COLUMN) pairs on its own node first: with
 *	   the restriction derived for its whole spec, which implies it, then with a factor over its
 *	   spec alone that pt_cnf_where () kept whole (a PT_OR tree); only without either, with the
 *	   factor over several specs it was derived from.  A key range is no one's origin.
 *	 Keeping the kinds apart keeps a restriction from pairing with a factor over one spec that
 *	 merely covers its column, which moved its share from the join to the scan and made the
 *	 scan estimate depend on the FROM order.  Segments, not just nodes, because a query can hold
 *	 more than one such factor over the same tables and only the columns tell them apart.
 *	 A LIKE-derived range comes from
 *	 the prefix of a LIKE on the same segment, which carries the paired
 *	 QO_TERM_LIKE_HAS_DERIVED_RANGE flag; segments rather than identity because
 *	 qo_apply_range_intersection () may fold several derived ranges into one term.
 *
 *	 Candidates can still tie -- two LIKEs on one column leave a single merged range that
 *	 either could have produced.  Any of them may be taken: the compensation divides the
 *	 derived selectivity out of exactly one origin, and since every consumer multiplies the
 *	 terms, the product is the same whichever origin absorbs it.  Only the split across join
 *	 levels differs, so the choice just has to be deterministic; preferring an origin no
 *	 other derived term has taken keeps the division off a single term, where repeated
 *	 divisions could reach the clamp and stop cancelling.
 */
static QO_TERM *
qo_derived_term_origin (QO_ENV * env, QO_TERM * derived, int idx, BITSET * taken)
{
  int j;
  QO_TERM *candidate, *origin = NULL;
  PT_NODE *pt;
  bool same_node;
  int rank, origin_rank = -1;

  for (j = 0; j < env->nterms; j++)
    {
      candidate = QO_ENV_TERM (env, j);
      if (j == idx)
	{
	  continue;
	}

      if (QO_TERM_IS_FLAGED (derived, QO_TERM_LIKE_DERIVED_RANGE))
	{
	  if (!QO_TERM_IS_FLAGED (candidate, QO_TERM_LIKE_HAS_DERIVED_RANGE)
	      || !bitset_intersects (&(QO_TERM_SEGS (candidate)), &(QO_TERM_SEGS (derived))))
	    {
	      continue;
	    }
	}
      else
	{
	  pt = QO_TERM_PT_EXPR (candidate);
	  if (pt == NULL || pt->node_type != PT_EXPR || (pt->info.expr.op != PT_OR && pt->or_next == NULL)
	      || QO_TERM_IS_FLAGED (candidate, QO_TERM_OR_DERIVED_COLUMN)
	      || !bitset_subset (&(QO_TERM_NODES (candidate)), &(QO_TERM_NODES (derived)))
	      || !bitset_subset (&(QO_TERM_SEGS (candidate)), &(QO_TERM_SEGS (derived))))
	    {
	      /* the origin is a disjunction covering the derived term, and a key range on one column is
	       * no one's origin */
	      continue;
	    }

	  if (QO_TERM_IS_FLAGED (derived, QO_TERM_OR_DERIVED_COLUMN))
	    {
	      /* a key range on one column: closest is the restriction derived for its whole spec, which
	       * implies it; then a factor over its spec alone that pt_cnf () kept whole (a PT_OR tree);
	       * last the factor over several specs it was derived from directly */
	      same_node = bitset_is_equivalent (&(QO_TERM_NODES (candidate)), &(QO_TERM_NODES (derived)));
	      if (QO_TERM_IS_FLAGED (candidate, QO_TERM_OR_DERIVED))
		{
		  if (!same_node || pt->info.expr.op != PT_OR)
		    {
		      continue;
		    }
		  rank = 2;
		}
	      else if (same_node)
		{
		  if (pt->info.expr.op != PT_OR)
		    {
		      continue;
		    }
		  rank = 1;
		}
	      else
		{
		  rank = 0;
		}
	    }
	  else
	    {
	      /* a restriction on one spec comes from a user factor over several, as before the key
	       * ranges: never from another derived term, nor from a factor on the spec alone */
	      if (QO_TERM_IS_FLAGED (candidate, QO_TERM_OR_DERIVED)
		  || bitset_cardinality (&(QO_TERM_NODES (candidate))) < 2)
		{
		  continue;
		}
	      rank = 0;
	    }

	  if (origin != NULL && rank < origin_rank)
	    {
	      continue;		/* a closer origin is already found */
	    }
	  if (origin == NULL || rank > origin_rank)
	    {
	      origin = candidate;
	      origin_rank = rank;
	      continue;
	    }
	}

      if (origin == NULL || (BITSET_MEMBER (*taken, QO_TERM_IDX (origin)) && !BITSET_MEMBER (*taken, j)))
	{
	  origin = candidate;	/* first match, or one no other derived term has taken */
	}
    }

  return origin;
}

/*
 * qo_derived_term_compensate () - reconcile each derived duplicate with the predicate that
 *				   implies it, so one constraint is counted once
 *   env(in):
 *
 * Note: two rewrites add a term that is implied by a predicate already in the tree -- a
 *	 single-spec restriction extracted from a multi-spec OR factor
 *	 (qo_extract_or_restrictions ()) and the prefix range derived from a LIKE
 *	 (qo_rewrite_like_for_index_scan ()).  Both are counted in their node's cardinality by
 *	 qo_node_add_sarg (), which is what lets the plan react to the filtering; the origin
 *	 predicate must then contribute only what it rejects ON TOP of the derived term, or the
 *	 same constraint is charged twice.  That share is the conditional selectivity
 *	 sel (origin) / sel (derived).
 *
 *	 Containment also bounds the estimates: the origin implies the derived term, so
 *	 sel (origin) <= sel (derived) must hold.  A violation is an inconsistency between two
 *	 estimates of the same rows, and the derived side is the one to correct -- it is a
 *	 widened stand-in the estimator probes indirectly, whereas the origin is the predicate
 *	 as written.  Measured: for `a LIKE 'aaa%9'` over 100k rows the LIKE was sized at 10
 *	 rows (exact) while its prefix range collapsed to 1, so lowering the LIKE to the range
 *	 would have thrown away the better estimate.
 *
 *	 Where a derived term is counted, and so whether its origin pays it back:
 *
 *	   derived term                 class            counted at            paid back
 *	   ---------------------------  ---------------  --------------------  ---------
 *	   OR-derived, WHERE factor     sarg             its node              yes
 *	   OR-derived, WHERE factor     after-join       nowhere (*)           no
 *	   OR-derived, ON factor        sarg (inner)     its node              yes
 *	   OR-derived, ON factor        during-join      nowhere (*)           no
 *	   LIKE-derived range           sarg             its node              yes
 *
 *	 (*) only a sarg is counted at its node (qo_node_add_sarg ()), and the join product skips
 *	 every OR-derived term (planner_visit_node () in query_planner.c), whatever its
 *	 class.  A derived kind or class added later has to find its row here.
 */
static void
qo_derived_term_compensate (QO_ENV * env)
{
  int i, j, n = env->nterms;
  int *pair;			/* origin of each derived term, -1 when it has none */
  double *implied;		/* per origin: product of the terms it implies, -1 when none */
  double *before;		/* per origin: its selectivity before any division */
  QO_TERM *derived, *origin;
  BITSET taken;
  double sel;

  if (n <= 0)
    {
      return;
    }

  pair = (int *) malloc (n * sizeof (int));
  implied = (double *) malloc (n * sizeof (double));
  before = (double *) malloc (n * sizeof (double));
  if (pair == NULL || implied == NULL || before == NULL)
    {
      /* Out of memory: leave every duplicate inert rather than half-compensated.  A selectivity
       * of 1 costs the plan the filter's benefit but can never charge it twice. */
      for (i = 0; i < n; i++)
	{
	  derived = QO_ENV_TERM (env, i);
	  if (QO_TERM_IS_FLAGED (derived, QO_TERM_OR_DERIVED | QO_TERM_LIKE_DERIVED_RANGE))
	    {
	      QO_TERM_SELECTIVITY (derived) = 1.0;
	    }
	}
      free (pair);
      free (implied);
      free (before);
      return;
    }

  for (i = 0; i < n; i++)
    {
      pair[i] = -1;
      implied[i] = -1.0;
      before[i] = QO_TERM_SELECTIVITY (QO_ENV_TERM (env, i));
    }

  bitset_init (&taken, env);

  /* pass 1: pair each derived term with the predicate that implies it, and collect what each
   * origin is left accounting for */
  for (i = 0; i < n; i++)
    {
      derived = QO_ENV_TERM (env, i);
      if (!QO_TERM_IS_FLAGED (derived, QO_TERM_OR_DERIVED | QO_TERM_LIKE_DERIVED_RANGE)
	  || QO_TERM_SELECTIVITY (derived) <= 0.0)
	{
	  continue;		/* an empty derived range leaves nothing to divide by */
	}
      if (QO_TERM_IS_FLAGED (derived, QO_TERM_OR_DERIVED) && QO_TERM_CLASS (derived) != QO_TC_SARG)
	{
	  /* not counted anywhere, so the origin has no share of it to pay back: only a sarg is
	   * counted at its node, and the join product skips every OR-derived term -- a during-join
	   * one (an outer join's ON condition, preserved side) as well as an after-join one (a WHERE
	   * factor's restriction on the null-supplying side) */
	  continue;
	}

      origin = qo_derived_term_origin (env, derived, i, &taken);
      if (origin == NULL || QO_TERM_SELECTIVITY (origin) < 0.0)
	{
	  /* No predicate to charge this duplicate against -- its origin was reshaped or folded
	   * away by a later rewrite.  Every consumer multiplies the terms it holds, so leaving a
	   * real selectivity here would charge the constraint a second time wherever both are
	   * counted.  A selectivity of 1 makes the term inert in each of those products; keep it
	   * out of key ranges too, the same treatment an OR-derived duplicate gets when it
	   * rejects too few rows to pay for itself. */
	  QO_TERM_SELECTIVITY (derived) = 1.0;
	  QO_TERM_SET_FLAG (derived, QO_TERM_NON_IDX_SARG_COLL);
	  QO_TERM_CAN_USE_INDEX (derived) = 0;
	  continue;
	}

      j = QO_TERM_IDX (origin);
      pair[i] = j;
      bitset_add (&taken, j);
      if (QO_TERM_IS_FLAGED (derived, QO_TERM_OR_DERIVED) && !QO_TERM_IS_FLAGED (derived, QO_TERM_OR_DERIVED_COLUMN)
	  && QO_TERM_CLASS (origin) != QO_TC_SARG)
	{
	  /* the factor is evaluated at a join, not at this scan: a row the restriction rejects is not
	   * joined at all, which pays for a costly conjunct as much as the clauses the factor used to
	   * be distributed into, evaluated at the scan whatever their cost, did.  Keep it as a filter */
	  QO_TERM_CLEAR_FLAG (derived, QO_TERM_OR_DERIVED_EXPENSIVE);
	}
      if (QO_TERM_IS_FLAGED (derived, QO_TERM_OR_DERIVED_COLUMN) && QO_TERM_IS_FLAGED (origin, QO_TERM_OR_DERIVED))
	{
	  /* the division below leaves the restriction only what it rejects on top of the key range,
	   * and make_pred_from_plan () would judge it by that share alone; the range itself is dropped
	   * unless an index takes it, so the restriction has to stay as the scan's filter */
	  QO_TERM_SET_FLAG (origin, QO_TERM_OR_DERIVED_ORIGIN);
	}
      implied[j] = (implied[j] < 0.0) ? QO_TERM_SELECTIVITY (derived) : implied[j] * QO_TERM_SELECTIVITY (derived);
    }

  /* pass 2: one division per origin, against everything it implies at once.  Per-derived
   * division would compare the next derived term against a selectivity already divided down,
   * and correct a deficit that is not there -- the containment bound holds between each derived
   * term and the origin as it was, not as it is left mid-way. */
  for (j = 0; j < n; j++)
    {
      if (implied[j] < 0.0 || before[j] <= 0.0)
	{
	  continue;
	}

      if (implied[j] < before[j])
	{
	  /* Containment says the origin's rows are a subset of what its derived terms match, so
	   * together they cannot come out more selective than it.  An estimate that says
	   * otherwise is wrong on the derived side -- the origin is the predicate as written,
	   * while a derived term is a widened stand-in the estimator probes indirectly (a prefix
	   * range collapsing to one row is the case seen in practice).  Correct the deficit on
	   * the first term paired here, which also keeps the division below at or under 1. */
	  for (i = 0; i < n; i++)
	    {
	      if (pair[i] == j)
		{
		  derived = QO_ENV_TERM (env, i);
		  sel = QO_TERM_SELECTIVITY (derived) * before[j] / implied[j];
		  if (sel > 1.0)
		    {
		      /* a selectivity is a fraction: the part of the deficit the clamp leaves stays with
		       * the origin, whose division below is clamped the same way */
		      sel = 1.0;
		    }
		  implied[j] = implied[j] / QO_TERM_SELECTIVITY (derived) * sel;
		  QO_TERM_SELECTIVITY (derived) = sel;
		  break;
		}
	    }
	}

      QO_TERM_SELECTIVITY (QO_ENV_TERM (env, j)) = before[j] / implied[j];
      if (QO_TERM_SELECTIVITY (QO_ENV_TERM (env, j)) > 1.0)
	{
	  QO_TERM_SELECTIVITY (QO_ENV_TERM (env, j)) = 1.0;
	}
    }

  bitset_delset (&taken);
  free (pair);
  free (implied);
  free (before);
}

/*
 * qo_node_add_sarg () -
 *   return:
 *   node(in):
 *   sarg(in):
 */
static void
qo_node_add_sarg (QO_NODE * node, QO_TERM * sarg)
{
  double sel_limit;

  bitset_add (&(QO_NODE_SARGS (node)), QO_TERM_IDX (sarg));
  /* Every sarg counts here, derived duplicates included: this node's cardinality is where the
   * filtering informs the join order and the access path.  qo_derived_term_compensate () has
   * already reduced each origin predicate to what it rejects on top of the term it implies, so
   * counting both sides charges the constraint exactly once. */
  QO_NODE_SELECTIVITY (node) *= QO_TERM_SELECTIVITY (sarg);
  sel_limit = (QO_NODE_NCARD (node) == 0) ? 0 : (1.0 / (double) QO_NODE_NCARD (node));
  if (QO_NODE_SELECTIVITY (node) < sel_limit)
    {
      QO_NODE_SELECTIVITY (node) = sel_limit;
    }
}

/*
 * qo_node_fprint () -
 *   return:
 *   node(in):
 *   f(in):
 */
void
qo_node_fprint (QO_NODE * node, FILE * f)
{
  if (QO_NODE_NAME (node))
    {
      fprintf (f, "%s", pt_get_name_without_current_user_name (QO_NODE_NAME (node)));
    }
  fprintf (f, " node[%d]", QO_NODE_IDX (node));
}

/*
 * qo_node_dump () -
 *   return:
 *   node(in):
 *   f(in):
 */
static void
qo_node_dump (QO_NODE * node, FILE * f)
{
  int i, n = 1;
  const char *name;
  PT_NODE *entity;

  entity = QO_NODE_ENTITY_SPEC (node);

  if (QO_NODE_INFO (node))
    {
      n = QO_NODE_INFO_N (node);
      if (n > 1)
	{
	  fprintf (f, "(");	/* left paren */
	}
      for (i = 0; i < n; i++)
	{
	  name = QO_NODE_INFO (node)->info[i].name;
	  /* check for class OID reference spec for example: 'class x' SELECT class_meth(class x, x.i) FROM x, class x */
	  if (i == 0)
	    {			/* the first entity */
	      fprintf (f, (entity->info.spec.meta_class == PT_META_CLASS ? "class %s" : "%s"),
		       (name ? name : "(anon)"));
	    }
	  else
	    {
	      fprintf (f, (entity->info.spec.meta_class == PT_META_CLASS ? ", class %s" : ", %s"),
		       (name ? name : "(anon)"));
	    }
	}
      fprintf (f, "%s ", (n > 1 ? ")" : ""));	/* right paren */
    }
  name = QO_NODE_NAME (node);
  if (n == 1)
    {
      fprintf (f, "%s", (name ? name : "(unknown)"));
    }
  else
    {
      fprintf (f, "as %s", (name ? name : "(unknown)"));
    }

  if (entity->info.spec.range_var->alias_print)
    {
      fprintf (f, "(%s)", entity->info.spec.range_var->alias_print);
    }

  fprintf (f, "(%lu/%lu)", QO_NODE_NCARD (node), QO_NODE_TCARD (node));
  if (QO_NODE_SNAPSHOT_CARD (node) >= 0)
    {
      /* the constant sargs read this many rows from the table (CBRD-27478) */
      fprintf (f, " (snapshot %d)", QO_NODE_SNAPSHOT_CARD (node));
    }
  if (!bitset_is_empty (&(QO_NODE_SARGS (node))))
    {
      fputs (" (sargs ", f);
      bitset_print (&(QO_NODE_SARGS (node)), f);
      fputs (")", f);
    }
  if (!bitset_is_empty (&(QO_NODE_OUTER_DEP_SET (node))))
    {
      fputs (" (outer-dep-set ", f);
      bitset_print (&(QO_NODE_OUTER_DEP_SET (node)), f);
      fputs (")", f);
    }
  if (!bitset_is_empty (&(QO_NODE_SEMI_ANTI_DEP_SET (node))))
    {
      fputs (" (semi-anti-dep-set ", f);
      bitset_print (&(QO_NODE_SEMI_ANTI_DEP_SET (node)), f);
      fputs (")", f);
    }
  if (!bitset_is_empty (&(QO_NODE_DEP_SET (node))))
    {
      fputs (" (dep-set ", f);
      bitset_print (&(QO_NODE_DEP_SET (node)), f);
      fputs (")", f);
    }

  fprintf (f, " (loc %d)", entity->info.spec.location);
}

/*
 * qo_seg_clear () -
 *   return:
 *   env(in):
 *   idx(in):
 */
static void
qo_seg_clear (QO_ENV * env, int idx)
{
  QO_SEGMENT *seg = QO_ENV_SEG (env, idx);

  QO_SEG_ENV (seg) = env;
  QO_SEG_HEAD (seg) = NULL;
  QO_SEG_TAIL (seg) = NULL;
  QO_SEG_EQ_ROOT (seg) = NULL;
  QO_SEG_EQCLASS (seg) = NULL;
  QO_SEG_NAME (seg) = NULL;
  QO_SEG_INFO (seg) = NULL;
  QO_SEG_SET_VALUED (seg) = false;
  QO_SEG_CLASS_ATTR (seg) = false;
  QO_SEG_SHARED_ATTR (seg) = false;
  QO_SEG_IDX (seg) = idx;
  QO_SEG_FUNC_INDEX (seg) = false;
  QO_SEG_IS_NOT_NULL (seg) = false;
  QO_SEG_OWN_PT_NODE (seg) = false;
  bitset_init (&(QO_SEG_INDEX_TERMS (seg)), env);
}

/*
 * qo_seg_free () -
 *   return:
 *   seg(in):
 */
static void
qo_seg_free (QO_SEGMENT * seg)
{
  if (QO_SEG_INFO (seg) != NULL)
    {
      qo_free_attr_info (QO_SEG_ENV (seg), QO_SEG_INFO (seg));
      if (QO_SEG_FUNC_INDEX (seg) == true)
	{
	  if (QO_SEG_NAME (seg))
	    {
	      free_and_init (QO_SEG_NAME (seg));
	    }
	}
    }
  if (QO_SEG_OWN_PT_NODE (seg) && QO_SEG_PT_NODE (seg) != NULL)
    {
      parser_free_node (QO_ENV_PARSER (QO_SEG_ENV (seg)), QO_SEG_PT_NODE (seg));
      QO_SEG_PT_NODE (seg) = NULL;
      QO_SEG_OWN_PT_NODE (seg) = false;
    }
  bitset_delset (&(QO_SEG_INDEX_TERMS (seg)));
}

/*
 * qo_seg_width () -
 *   return: size_t
 *   seg(in): A pointer to a QO_SEGMENT
 *
 * Note: Return the estimated width (in size_t units) of the indicated
 *	attribute.  This estimate will be required to estimate the
 *	size of intermediate results should they need to be
 *	materialized for e.g. sorting.
 */
int
qo_seg_width (QO_SEGMENT * seg)
{
  /*
   * This needs to consult the schema manager (or somebody) to
   * determine the type of the underlying attribute.  For set-valued
   * attributes, this is truly an estimate, since the size of the
   * attribute in any result tuple will be the product of the
   * cardinality of that particular set and the size of the underlying
   * element type.
   */
  int size;
  DB_DOMAIN *domain;
  double ratio;

  domain = pt_node_to_db_domain (QO_ENV_PARSER (QO_SEG_ENV (seg)), QO_SEG_PT_NODE (seg), NULL);
  if (domain)
    {
      domain = tp_domain_cache (domain);
    }
  else
    {
      /* guessing */
      return sizeof (int);
    }

  switch (TP_DOMAIN_TYPE (domain))
    {
    case DB_TYPE_VARBIT:
    case DB_TYPE_VARCHAR:
      /* guessing for variable character type */
      ratio = (domain->precision <= 32) ? 0.8 :
	(domain->precision <= 128) ? 0.5 : (domain->precision <= 512) ? 0.3 : (domain->precision <= 4000) ? 0.2 : 0.1;
      /* to avoid the issue of the variable character type precision being too large. */
      size = MIN (domain->precision * ratio, 4000);
      break;
    default:
      size = tp_domain_disk_size (domain);
      break;
    }

  return MAX ((int) sizeof (int), size);
  /* for backward compatibility, at least sizeof(long) */
}

/*
 * qo_seg_fprint () -
 *   return:
 *   seg(in):
 *   f(in):
 */
void
qo_seg_fprint (QO_SEGMENT * seg, FILE * f)
{
  fprintf (f, "%s[%d]", QO_SEG_NAME (seg), QO_NODE_IDX (QO_SEG_HEAD (seg)));
}

/*
 * qo_eqclass_new () -
 *   return:
 *   env(in):
 */
static QO_EQCLASS *
qo_eqclass_new (QO_ENV * env)
{
  QO_EQCLASS *eqclass;

  QO_ASSERT (env, env->neqclasses < env->Neqclasses);
  eqclass = QO_ENV_EQCLASS (env, env->neqclasses);

  QO_EQCLASS_ENV (eqclass) = env;
  QO_EQCLASS_IDX (eqclass) = env->neqclasses;
  QO_EQCLASS_TERM (eqclass) = NULL;

  bitset_init (&(QO_EQCLASS_SEGS (eqclass)), env);

  env->neqclasses++;

  return eqclass;
}

/*
 * qo_eqclass_free () -
 *   return:
 *   eqclass(in):
 */
static void
qo_eqclass_free (QO_EQCLASS * eqclass)
{
  bitset_delset (&(QO_EQCLASS_SEGS (eqclass)));
}

/*
 * qo_eqclass_add () -
 *   return:
 *   eqclass(in):
 *   seg(in):
 */
static void
qo_eqclass_add (QO_EQCLASS * eqclass, QO_SEGMENT * seg)
{
  bitset_add (&(QO_EQCLASS_SEGS (eqclass)), QO_SEG_IDX (seg));
  bitset_add (&(QO_NODE_EQCLASSES (QO_SEG_HEAD (seg))), QO_EQCLASS_IDX (eqclass));
  QO_SEG_EQCLASS (seg) = eqclass;
}

/*
 * qo_eqclass_dump () -
 *   return:
 *   eqclass(in):
 *   f(in):
 */
static void
qo_eqclass_dump (QO_EQCLASS * eqclass, FILE * f)
{
  const char *prefix = "";
  int member;
  QO_ENV *env = QO_EQCLASS_ENV (eqclass);
  BITSET_ITERATOR bi;

  if (QO_EQCLASS_TERM (eqclass))
    {
      qo_term_fprint (QO_EQCLASS_TERM (eqclass), f);
    }
  else
    {
      for (member = bitset_iterate (&(QO_EQCLASS_SEGS (eqclass)), &bi); member != -1; member = bitset_next_member (&bi))
	{
	  fputs (prefix, f);
	  qo_seg_fprint (QO_ENV_SEG (env, member), f);
	  prefix = " ";
	}
    }
}

/*
 * qo_term_clear () -
 *   return:
 *   env(in):
 *   idx(in):
 */
static void
qo_term_clear (QO_ENV * env, int idx)
{
  QO_TERM *term = QO_ENV_TERM (env, idx);

  QO_TERM_ENV (term) = env;
  QO_TERM_CLASS (term) = QO_TC_OTHER;
  QO_TERM_SELECTIVITY (term) = 1.0;
  QO_TERM_RANK (term) = 0;
  QO_TERM_PT_EXPR (term) = NULL;
  QO_TERM_LOCATION (term) = 0;
  QO_TERM_SEG (term) = NULL;
  QO_TERM_OID_SEG (term) = NULL;
  QO_TERM_HEAD (term) = NULL;
  QO_TERM_TAIL (term) = NULL;
  QO_TERM_EQCLASS (term) = QO_UNORDERED;
  QO_TERM_NOMINAL_SEG (term) = NULL;
  QO_TERM_IDX (term) = idx;

  QO_TERM_CAN_USE_INDEX (term) = 0;
  QO_TERM_INDEX_SEG (term, 0) = NULL;
  QO_TERM_INDEX_SEG (term, 1) = NULL;
  QO_TERM_JOIN_TYPE (term) = NO_JOIN;
  QO_TERM_MULTI_COL_SEGS (term) = NULL;
  QO_TERM_MULTI_COL_CNT (term) = 0;
  QO_TERM_PRED_ORDER (term) = 0;

  bitset_init (&(QO_TERM_NODES (term)), env);
  bitset_init (&(QO_TERM_SEGS (term)), env);
  bitset_init (&(QO_TERM_SUBQUERIES (term)), env);

  QO_TERM_FLAG (term) = 0;
}

/*
 * qo_discover_sort_limit_nodes () - discover the subset of nodes on which
 *				     a SORT_LIMIT plan can be applied.
 * return   : void
 * env (in) : env
 *
 * Note: This function discovers a subset of nodes on which a SORT_LIMIT plan
 *  can be applied without altering the result of the query.
 */
static void
qo_discover_sort_limit_nodes (QO_ENV * env)
{
  PT_NODE *query, *orderby, *sort_col, *select_list, *col;
  QO_DETACHED_LINK col_link;
  int i, pos_spec, limit_max_count;
  QO_NODE *node;
  QO_SORT_LIMIT_ANALYTIC_CHECK analytic_check;
  BITSET order_nodes, dep_nodes, expr_segs, tmp_bitset;
  BITSET_ITERATOR bi;

  bitset_init (&order_nodes, env);
  bitset_init (&QO_ENV_SORT_LIMIT_NODES (env), env);

  if (pt_has_error (QO_ENV_PARSER (env)))
    {
      goto error;
    }

  query = QO_ENV_PT_TREE (env);
  if (!PT_IS_SELECT (query))
    {
      goto abandon_stop_limit;
    }
  if (query->info.query.all_distinct != PT_ALL || query->info.query.q.select.group_by != NULL
      || query->info.query.q.select.connect_by != NULL)
    {
      goto abandon_stop_limit;
    }
  if (query->info.query.q.select.hint & PT_HINT_NO_SORT_LIMIT)
    {
      goto abandon_stop_limit;
    }

  if (pt_get_query_limit_value (QO_ENV_PARSER (env), QO_ENV_PT_TREE (env), &QO_ENV_LIMIT_VALUE (env), true) != NO_ERROR)
    {
      /* unusable limit */
      goto abandon_stop_limit;
    }

  if (env->npartitions > 1)
    {
      /* not applicable when dealing with more than one partition */
      goto abandon_stop_limit;
    }

  if (bitset_cardinality (&QO_PARTITION_NODES (QO_ENV_PARTITION (env, 0))) <= 1)
    {
      /* No need to apply this optimization on a single node */
      goto abandon_stop_limit;
    }

  orderby = query->info.query.order_by;
  if (orderby == NULL)
    {
      goto abandon_stop_limit;
    }

  env->use_sort_limit = QO_SL_INVALID;

  /* Verify that we don't have terms qualified as after join. These terms will be evaluated after the SORT-LIMIT plan
   * and might invalidate tuples the plan returned.
   */
  for (i = 0; i < env->nterms; i++)
    {
      if (QO_TERM_CLASS (&env->terms[i]) == QO_TC_AFTER_JOIN || QO_TERM_CLASS (&env->terms[i]) == QO_TC_OTHER
	  || QO_TERM_CLASS (&env->terms[i]) == QO_TC_TOTALLY_AFTER_JOIN)
	{
	  goto abandon_stop_limit;
	}
    }

  /* Start by assuming that evaluation of the limit clause depends on all nodes in the query. Since we only have one
   * partition, we can get the bitset of nodes from there.
   */
  bitset_union (&env->sort_limit_nodes, &QO_PARTITION_NODES (QO_ENV_PARTITION (env, 0)));

  select_list = pt_get_select_list (QO_ENV_PARSER (env), query);
  assert_release (select_list != NULL);

  /* The select list is evaluated on the rows the SORT-LIMIT plan keeps: ROWNUM and most analytic functions need the
   * dropped ones too.
   */
  analytic_check.select_list = select_list;
  analytic_check.order_by = orderby;
  analytic_check.needs_all_rows = false;
  (void) parser_walk_tree (QO_ENV_PARSER (env), select_list, qo_check_sort_limit_analytic_pre, &analytic_check, NULL,
			   NULL);
  if (analytic_check.needs_all_rows || pt_has_inst_num (QO_ENV_PARSER (env), select_list))
    {
      goto abandon_stop_limit;
    }

  /* Only consider ORDER BY expression which is evaluable during a scan. This means any expression except analytic and
   * aggregate functions.
   */
  for (sort_col = orderby; sort_col != NULL; sort_col = sort_col->next)
    {
      if (sort_col->node_type != PT_SORT_SPEC)
	{
	  goto abandon_stop_limit;
	}

      bitset_init (&expr_segs, env);
      bitset_init (&tmp_bitset, env);

      pos_spec = sort_col->info.sort_spec.pos_descr.pos_no;

      /* sort_col is a position specifier in select list. Have to walk the select list to find the actual node */
      for (i = 1, col = select_list; col != NULL && i != pos_spec; col = col->next, i++);

      if (col == NULL)
	{
	  assert_release (col != NULL);
	  goto abandon_stop_limit;
	}

      qo_detach_link (env, &col_link, &col->next);
      if (pt_has_analytic (QO_ENV_PARSER (env), col) || pt_has_aggregate (QO_ENV_PARSER (env), col))
	{
	  /* abandon search because these expressions cannot be evaluated during SORT_LIMIT evaluation */
	  qo_reattach_link (env, &col_link);
	  goto abandon_stop_limit;
	}

      /* get segments from col */
      qo_expr_segs (env, col, &expr_segs);
      /* get nodes for segments */
      qo_seg_nodes (env, &expr_segs, &tmp_bitset);

      /* accumulate nodes to order_nodes */
      bitset_union (&order_nodes, &tmp_bitset);

      bitset_delset (&expr_segs);
      bitset_delset (&tmp_bitset);

      qo_reattach_link (env, &col_link);
    }

  for (i = bitset_iterate (&order_nodes, &bi); i != -1; i = bitset_next_member (&bi))
    {
      bitset_init (&dep_nodes, env);
      node = QO_ENV_NODE (env, i);

      /* For each orderby node, gather nodes which are SORT_LIMIT independent on this node and remove them from
       * sort_limit_nodes.
       */
      qo_discover_sort_limit_join_nodes (env, node, &order_nodes, &dep_nodes);
      bitset_difference (&env->sort_limit_nodes, &dep_nodes);

      bitset_delset (&dep_nodes);
    }

  if (bitset_cardinality (&env->sort_limit_nodes) == env->Nnodes)
    {
      /* There is no subset of nodes on which we can apply SORT_LIMIT so abandon this optimization */
      goto abandon_stop_limit;
    }

  /* In order to create a SORT-LIMIT plan, the query must have a valid limit. All other conditions for creating the
   * plan have been met.
   */
  if (DB_IS_NULL (&QO_ENV_LIMIT_VALUE (env)))
    {
      /* Cannot make a decision at this point. Go ahead with query compilation as if this optimization does not apply.
       * The query will be recompiled once a valid limit is supplied. */
      goto sort_limit_possible;
    }

  limit_max_count = prm_get_integer_value (PRM_ID_SORT_LIMIT_MAX_COUNT);
  if (limit_max_count == 0)
    {
      /* SORT-LIMIT plans are disabled */
      goto abandon_stop_limit;
    }

  if ((DB_BIGINT) limit_max_count < db_get_bigint (&QO_ENV_LIMIT_VALUE (env)))
    {
      /* Limit too large to apply this optimization. Mark it as candidate but do not generate SORT-LIMIT plans at this
       * time.
       */
      goto sort_limit_possible;
    }

  if (bitset_cardinality (&env->sort_limit_nodes) == 1)
    {
      /* Mark this node as a sort stop candidate. We will generate a SORT-LIMIT plan over this node. */
      int n = bitset_first_member (&order_nodes);
      node = QO_ENV_NODE (env, n);
      QO_NODE_SORT_LIMIT_CANDIDATE (node) = true;
    }

  env->use_sort_limit = QO_SL_USE;
  bitset_delset (&order_nodes);
  return;

sort_limit_possible:
  env->use_sort_limit = QO_SL_POSSIBLE;
  bitset_delset (&order_nodes);
  bitset_delset (&QO_ENV_SORT_LIMIT_NODES (env));
  return;

abandon_stop_limit:
  /* remove error which is occured in this function */
  if (pt_has_error (QO_ENV_PARSER (env)))
    {
      pt_reset_error (QO_ENV_PARSER (env));
      (QO_ENV_PARSER (env))->flag.has_internal_error = 0;
    }

error:
  bitset_delset (&order_nodes);
  bitset_delset (&QO_ENV_SORT_LIMIT_NODES (env));
  env->use_sort_limit = QO_SL_INVALID;
}

/*
 * qo_equivalence () -
 *   return:
 *   sega(in):
 *   segb(in):
 */
static void
qo_equivalence (QO_SEGMENT * sega, QO_SEGMENT * segb)
{

  while (QO_SEG_EQ_ROOT (sega))
    {
      sega = QO_SEG_EQ_ROOT (sega);
    }
  while (QO_SEG_EQ_ROOT (segb))
    {
      segb = QO_SEG_EQ_ROOT (segb);
    }

  if (sega != segb)
    {
      QO_SEG_EQ_ROOT (sega) = segb;
    }
}

/*
 * qo_eqclass_wrt () -
 *   return:
 *   eqclass(in):
 *   nodeset(in):
 */
static QO_SEGMENT *
qo_eqclass_wrt (QO_EQCLASS * eqclass, BITSET * nodeset)
{
  int member;
  BITSET_ITERATOR si;
  QO_SEGMENT *result = NULL;

  for (member = bitset_iterate (&(QO_EQCLASS_SEGS (eqclass)), &si); member != -1; member = bitset_next_member (&si))
    {
      QO_SEGMENT *seg = QO_ENV_SEG (QO_EQCLASS_ENV (eqclass), member);
      if (BITSET_MEMBER (*nodeset, QO_NODE_IDX (QO_SEG_HEAD (seg))))
	{
	  result = seg;
	  break;
	}
    }

  QO_ASSERT (eqclass->env, result != NULL);
  return result;
}

/*
 * qo_eqclass_fprint_wrt () -
 *   return:
 *   eqclass(in):
 *   nodeset(in):
 *   f(in):
 */
void
qo_eqclass_fprint_wrt (QO_EQCLASS * eqclass, BITSET * nodeset, FILE * f)
{
  if (eqclass == QO_UNORDERED)
    {
      fputs ("UNORDERED", f);
    }
  else if (bitset_is_empty (&(QO_EQCLASS_SEGS (eqclass))))
    {
      /*
       * This is a phony eqclass created for a complex merge join.
       * Just fabricate some text that will let us know where it came
       * from...
       */
      fprintf (f, "phony (term[%d])", QO_TERM_IDX (QO_EQCLASS_TERM (eqclass)));
    }
  else
    {
      qo_seg_fprint (qo_eqclass_wrt (eqclass, nodeset), f);
    }
}

/*
 * qo_term_free () -
 *   return:
 *   term(in):
 */
static void
qo_term_free (QO_TERM * term)
{
  /*
   * Free the expr alloced by this term
   */
  if (QO_TERM_IS_FLAGED (term, QO_TERM_COPY_PT_EXPR))
    {
      parser_free_tree (QO_ENV_PARSER (QO_TERM_ENV (term)), QO_TERM_PT_EXPR (term));
    }
  bitset_delset (&(QO_TERM_NODES (term)));
  bitset_delset (&(QO_TERM_SEGS (term)));
  bitset_delset (&(QO_TERM_SUBQUERIES (term)));
  if (QO_TERM_MULTI_COL_SEGS (term))
    {
      free_and_init (QO_TERM_MULTI_COL_SEGS (term));
    }
}

/*
 * qo_term_fprint () -
 *   return:
 *   term(in):
 *   f(in):
 */
void
qo_term_fprint (QO_TERM * term, FILE * f)
{
  QO_TERMCLASS tc;

  if (term)
    {
      switch (tc = QO_TERM_CLASS (term))
	{
	case QO_TC_PATH:
	  qo_node_fprint (QO_TERM_HEAD (term), f);
	  if (!QO_TERM_SEG (term) || !QO_SEG_NAME (QO_TERM_SEG (term)))
	    {
	      fprintf (f, " () -> ");
	    }
	  else
	    {
	      fprintf (f, " %s -> ", QO_SEG_NAME (QO_TERM_SEG (term)));
	    }
	  qo_node_fprint (QO_TERM_TAIL (term), f);
	  break;

	case QO_TC_DEP_LINK:
	  fprintf (f, "table(");
	  bitset_print (&(QO_NODE_DEP_SET (QO_TERM_TAIL (term))), f);
	  fprintf (f, ") -> ");
	  qo_node_fprint (QO_TERM_TAIL (term), f);
	  break;

	case QO_TC_DEP_JOIN:
	  qo_node_fprint (QO_TERM_HEAD (term), f);
	  fprintf (f, " <dj> ");
	  qo_node_fprint (QO_TERM_TAIL (term), f);
	  break;

	default:
	  fprintf (f, "term[%d]", QO_TERM_IDX (term));
	  break;
	}
    }
  else
    {
      fprintf (f, "none");
    }
}

/*
 * qo_termset_fprint () -
 *   return:
 *   env(in):
 *   terms(in):
 *   f(in):
 */
void
qo_termset_fprint (QO_ENV * env, BITSET * terms, FILE * f)
{
  int tx;
  BITSET_ITERATOR si;
  const char *prefix = "";

  for (tx = bitset_iterate (terms, &si); tx != -1; tx = bitset_next_member (&si))
    {
      fputs (prefix, f);
      qo_term_fprint (QO_ENV_TERM (env, tx), f);
      prefix = " AND ";
    }
}

/*
 * qo_term_dump () -
 *   return:
 *   term(in):
 *   f(in):
 */
static void
qo_term_dump (QO_TERM * term, FILE * f)
{
  PT_NODE *conj, *saved_next = NULL;
  QO_TERMCLASS tc;

  conj = QO_TERM_PT_EXPR (term);
  if (conj)
    {
      saved_next = conj->next;
      conj->next = NULL;
    }

  tc = QO_TERM_CLASS (term);
  switch (tc)
    {
    case QO_TC_PATH:
      qo_node_fprint (QO_TERM_HEAD (term), f);
      if (!QO_TERM_SEG (term) || !QO_SEG_NAME (QO_TERM_SEG (term)))
	{
	  fprintf (f, " () -> ");
	}
      else
	{
	  fprintf (f, " %s -> ", QO_SEG_NAME (QO_TERM_SEG (term)));
	}
      qo_node_fprint (QO_TERM_TAIL (term), f);
      break;

    case QO_TC_DEP_LINK:
      fprintf (f, "table(");
      bitset_print (&(QO_NODE_DEP_SET (QO_TERM_TAIL (term))), f);
      fprintf (f, ") -> ");
      qo_node_fprint (QO_TERM_TAIL (term), f);
      break;

    case QO_TC_DEP_JOIN:
      qo_node_fprint (QO_TERM_HEAD (term), f);
      fprintf (f, " <dj> ");
      qo_node_fprint (QO_TERM_TAIL (term), f);
      break;

    case QO_TC_DUMMY_JOIN:
      if (conj)
	{			/* may be transitive dummy join term */
	  fprintf (f, "%s", parser_print_tree (QO_ENV_PARSER (QO_TERM_ENV (term)), conj));
	}
      else
	{
	  qo_node_fprint (QO_TERM_HEAD (term), f);
	  fprintf (f, ", ");
	  qo_node_fprint (QO_TERM_TAIL (term), f);
	}
      break;

    default:
      assert_release (conj != NULL);
      if (conj)
	{
	  PARSER_CONTEXT *parser = QO_ENV_PARSER (QO_TERM_ENV (term));
	  PT_PRINT_VALUE_FUNC saved_func = parser->print_db_value;

	  /* in order to print auto parameterized values */
	  parser->print_db_value = pt_print_node_value;
	  fprintf (f, "%s", parser_print_tree (parser, conj));
	  parser->print_db_value = saved_func;
	}
      break;
    }

  if (QO_TERM_PRED_ORDER (term) > 0)
    {
      fprintf (f, " (ord %d)", QO_TERM_PRED_ORDER (term));
    }
  fprintf (f, " (sel %G)", QO_TERM_SELECTIVITY (term));
  if (QO_TERM_IS_FLAGED (term, QO_TERM_SEL_FROM_SNAPSHOT))
    {
      fputs (" (snapshot)", f);
    }

  if (QO_TERM_RANK (term) > 1)
    {
      fprintf (f, " (rank %d)", QO_TERM_RANK (term));
    }

  switch (QO_TERM_CLASS (term))
    {
    case QO_TC_PATH:
      fprintf (f, " (path term)");
      break;
    case QO_TC_JOIN:
      fprintf (f, " (join term)");
      break;
    case QO_TC_SARG:
      fprintf (f, " (sarg term)");
      break;
    case QO_TC_OTHER:
      {
	if (conj && conj->node_type == PT_VALUE && conj->info.value.location == 0)
	  {
	    /* is an always-false or always-true WHERE condition */
	    fprintf (f, " (dummy sarg term)");
	  }
	else
	  {
	    fprintf (f, " (other term)");
	  }
      }
      break;
    case QO_TC_DEP_LINK:
      fprintf (f, " (dep term)");
      break;
    case QO_TC_DEP_JOIN:
      fprintf (f, " (dep-join term)");
      break;
    case QO_TC_DURING_JOIN:
      fprintf (f, " (during join term)");
      break;
    case QO_TC_AFTER_JOIN:
      fprintf (f, " (after join term)");
      break;
    case QO_TC_TOTALLY_AFTER_JOIN:
      fprintf (f, " (instnum term)");
      break;
    case QO_TC_DUMMY_JOIN:
      fprintf (f, " (dummy join term)");
      break;
    default:
      break;
    }

  /* The term was shipped into the DBLink remote SQL. It stays in the join graph for its selectivity, but is not
   * evaluated locally. */
  if (conj != NULL && conj->node_type == PT_EXPR && PT_EXPR_INFO_IS_FLAGED (conj, PT_EXPR_INFO_DBLINK_PUSHED))
    {
      fputs (" (dblink pushed)", f);
    }

  if (QO_TERM_IS_FLAGED (term, QO_TERM_MERGEABLE_EDGE))
    {
      fputs (" (mergeable)", f);
    }

  switch (QO_TERM_JOIN_TYPE (term))
    {
    case NO_JOIN:
      fputs (" (not-join eligible)", f);
      break;

    case JOIN_INNER:
      fputs (" (inner-join)", f);
      break;

    case JOIN_LEFT:
      fputs (" (left-join)", f);
      break;

    case JOIN_RIGHT:
      fputs (" (right-join)", f);
      break;

    case JOIN_OUTER:		/* not used */
      fputs (" (outer-join)", f);
      break;

    default:
      break;
    }

  if (QO_TERM_CAN_USE_INDEX (term))
    {
      int i;
      fputs (" (indexable", f);
      for (i = 0; i < QO_TERM_CAN_USE_INDEX (term); i++)
	{
	  fputs (" ", f);
	  qo_seg_fprint (QO_TERM_INDEX_SEG (term, i), f);
	}
      fputs (")", f);
    }

  fprintf (f, " (loc %d)", QO_TERM_LOCATION (term));

  /* restore link */
  if (conj)
    {
      conj->next = saved_next;
    }
}

/*
 * qo_subquery_dump () -
 *   return:
 *   env(in):
 *   subq(in):
 *   f(in):
 */
static void
qo_subquery_dump (QO_ENV * env, QO_SUBQUERY * subq, FILE * f)
{
  int i;
  BITSET_ITERATOR bi;
  const char *separator;

  fprintf (f, "%p", (void *) subq->node);

  separator = NULL;
  fputs (" {", f);
  for (i = bitset_iterate (&(subq->segs), &bi); i != -1; i = bitset_next_member (&bi))
    {
      if (separator)
	{
	  fputs (separator, f);
	}
      qo_seg_fprint (QO_ENV_SEG (env, i), f);
      separator = " ";
    }
  fputs ("}", f);

  separator = "";
  fputs (" {", f);
  for (i = bitset_iterate (&(subq->nodes), &bi); i != -1; i = bitset_next_member (&bi))
    {
      fprintf (f, "%snode[%d]", separator, i);
      separator = " ";
    }
  fputs ("}", f);

  fputs (" (from term(s)", f);
  for (i = bitset_iterate (&(subq->terms), &bi); i != -1; i = bitset_next_member (&bi))
    {
      fprintf (f, " %d", i);
    }
  fputs (")", f);
}

/*
 * qo_subquery_free () -
 *   return:
 *   subq(in):
 */
static void
qo_subquery_free (QO_SUBQUERY * subq)
{
  bitset_delset (&(subq->segs));
  bitset_delset (&(subq->nodes));
  bitset_delset (&(subq->terms));
}

/*
 * qo_partition_init () -
 *   return:
 *   env(in):
 *   part(in):
 *   n(in):
 */
static void
qo_partition_init (QO_ENV * env, QO_PARTITION * part, int n)
{
  bitset_init (&(QO_PARTITION_NODES (part)), env);
  bitset_init (&(QO_PARTITION_EDGES (part)), env);
  bitset_init (&(QO_PARTITION_DEPENDENCIES (part)), env);
  QO_PARTITION_M_OFFSET (part) = 0;
  QO_PARTITION_PLAN (part) = NULL;
  QO_PARTITION_GROUPBY_SKIP_PLAN (part) = NULL;
  QO_PARTITION_IDX (part) = n;
}

/*
 * qo_partition_free () -
 *   return:
 *   part(in):
 */
static void
qo_partition_free (QO_PARTITION * part)
{
  bitset_delset (&(QO_PARTITION_NODES (part)));
  bitset_delset (&(QO_PARTITION_EDGES (part)));
  bitset_delset (&(QO_PARTITION_DEPENDENCIES (part)));

#if 0
  /*
   * Do *not* free the plan here; it already had its ref count bumped
   * down during combine_partitions(), and it will be (has been)
   * collected by the call to qo_plan_discard() that freed the
   * top-level plan.  What we have here is a dangling pointer.
   */
  qo_plan_del_ref (QO_PARTITION_PLAN (part));
#else
  QO_PARTITION_PLAN (part) = NULL;
  QO_PARTITION_GROUPBY_SKIP_PLAN (part) = NULL;
#endif
}


/*
 * qo_partition_dump () -
 *   return:
 *   part(in):
 *   f(in):
 */
static void
qo_partition_dump (QO_PARTITION * part, FILE * f)
{
  fputs ("(nodes ", f);
  bitset_print (&(QO_PARTITION_NODES (part)), f);
  fputs (") (edges ", f);
  bitset_print (&(QO_PARTITION_EDGES (part)), f);
  fputs (") (dependencies ", f);
  bitset_print (&(QO_PARTITION_DEPENDENCIES (part)), f);
  fputs (")", f);
}

/*
 * qo_print_stats () -
 *   return:
 *   f(in):
 */
void
qo_print_stats (FILE * f)
{
  fputs ("\n", f);
  qo_info_stats (f);
  qo_plans_stats (f);
#if defined (CUBRID_DEBUG)
  set_stats (f);
#endif
}

/*
 * qo_seg_nodes () - Return a bitset of node ids produced from the heads
 *		     of all of the segments in segset
 *   return:
 *   env(in): The environment in which these segment and node ids make sense
 *   segset(in): A bitset of segment ids
 *   result(out): A bitset of node ids (OUTPUT PARAMETER)
 */
static void
qo_seg_nodes (QO_ENV * env, BITSET * segset, BITSET * result)
{
  BITSET_ITERATOR si;
  int i;

  BITSET_CLEAR (*result);
  for (i = bitset_iterate (segset, &si); i != -1; i = bitset_next_member (&si))
    {
      bitset_add (result, QO_NODE_IDX (QO_SEG_HEAD (QO_ENV_SEG (env, i))));
    }
}

/*
 * qo_is_prefix_index () - Find out if this is a prefix index
 *   return:
 *   ent(in): index entry
 */
bool
qo_is_prefix_index (QO_INDEX_ENTRY * ent)
{
  if (ent && ent->class_ && ent->class_->smclass)
    {
      SM_CLASS_CONSTRAINT *cons;

      cons = classobj_find_class_index (ent->class_->smclass, ent->constraints->name);
      if (cons)
	{
	  if (cons->attrs_prefix_length && cons->attrs_prefix_length[0] != -1)
	    {
	      return true;
	    }
	}
    }

  return false;
}

/*
 * qo_is_filter_index () - Find out if this is a filter index
 *   return: true/false
 *   ent(in): index entry
 */
bool
qo_is_filter_index (QO_INDEX_ENTRY * ent)
{
  if (ent && ent->constraints)
    {
      if (ent->constraints->filter_predicate && ent->force > 0)
	{
	  return true;
	}
    }

  return false;
}

/*
 * qo_check_coll_optimization () - Checks for attributes with collation in
 *				   index and fills the optimization structure
 *
 *   return:
 *   ent(in): index entry
 *   collation_opt(out):
 *
 *  Note : this only checks for index covering optimization.
 *	   If at least one attribute of index does not support index covering,
 *	   this option will be disabled for the entire index.
 */
void
qo_check_coll_optimization (QO_INDEX_ENTRY * ent, COLL_OPT * collation_opt)
{
  assert (collation_opt != NULL);

  collation_opt->allow_index_opt = true;

  if (ent && ent->class_ && ent->class_->smclass)
    {
      SM_CLASS_CONSTRAINT *cons;
      SM_ATTRIBUTE **attr;
      cons = classobj_find_class_index (ent->class_->smclass, ent->constraints->name);
      if (cons == NULL || cons->attributes == NULL)
	{
	  return;
	}

      for (attr = cons->attributes; *attr != NULL; attr++)
	{
	  if ((*attr)->domain != NULL && TP_TYPE_HAS_COLLATION (TP_DOMAIN_TYPE ((*attr)->domain)))
	    {
	      LANG_COLLATION *lang_coll = lang_get_collation (TP_DOMAIN_COLLATION ((*attr)->domain));

	      assert (lang_coll != NULL);

	      if (!(lang_coll->options.allow_index_opt))
		{
		  collation_opt->allow_index_opt = false;
		  return;
		}
	    }
	}
    }
}


/*
 * qo_check_type_index_covering () - Checks for attributes with types not able
 *				     to support index covering
 *
 *   return:
 *   ent(in): index entry
 *   collation_opt(out):
 *
 *  Note : this only checks for index covering optimization.
 *	   If at least one attribute of index does not support index covering,
 *	   this option will be disabled for the entire index.
 */
bool
qo_check_type_index_covering (QO_INDEX_ENTRY * ent)
{
  if (ent && ent->class_ && ent->class_->smclass)
    {
      SM_CLASS_CONSTRAINT *cons;
      SM_ATTRIBUTE **attr;

      cons = classobj_find_class_index (ent->class_->smclass, ent->constraints->name);
      if (cons == NULL || cons->attributes == NULL)
	{
	  return true;
	}

      for (attr = cons->attributes; *attr != NULL; attr++)
	{
	  if ((*attr)->domain != NULL && TP_TYPE_NOT_SUPPORT_COVERING (TP_DOMAIN_TYPE ((*attr)->domain)))
	    {
	      return false;
	    }
	}
    }

  return true;
}

/*
 * qo_is_window_col_of_order_by () - check if a column of a window sorts as a column of the ORDER BY of the query
 * return : true if both are the same select list item or the same table column
 * parser (in) : parser context
 * select_list (in) : select list of the query
 * window_col (in) : sort spec of a PARTITION BY or ORDER BY of a window
 * query_col (in) : sort spec of the ORDER BY of the query
 */
static bool
qo_is_window_col_of_order_by (PARSER_CONTEXT * parser, PT_NODE * select_list, PT_NODE * window_col, PT_NODE * query_col)
{
  PT_NODE *window_expr, *query_expr;
  int pos_no;

  /* a window column that is not in the select list has no position */
  pos_no = window_col->info.sort_spec.pos_descr.pos_no;
  window_expr = pos_no > 0 ? pt_get_node_from_list (select_list, pos_no - 1) : window_col->info.sort_spec.expr;
  query_expr = pt_get_node_from_list (select_list, query_col->info.sort_spec.pos_descr.pos_no - 1);

  /* two copies of an expression may differ in value (RAND ()), two copies of a column do not */
  return (window_expr == query_expr
	  || (PT_IS_NAME_NODE (window_expr) && pt_compare_sort_spec_expr (parser, window_expr, query_expr)));
}

/*
 * qo_is_analytic_of_preceding_rows () - check if an analytic function reads no row that sorts after the current one
 * return : true if it reads only the current row of the partition and the rows before it
 * func (in) : analytic function
 */
static bool
qo_is_analytic_of_preceding_rows (const PT_NODE * func)
{
  const PT_NODE *offset;

  switch (func->info.function.function_type)
    {
    case PT_ROW_NUMBER:
    case PT_RANK:
    case PT_DENSE_RANK:
      return true;

    case PT_FIRST_VALUE:
      /* IGNORE NULLS can go on to a row which sorts equal to the current one */
      return !func->info.function.analytic.ignore_nulls;

    case PT_LAG:
      /* a negative offset reads the rows after the current one */
      offset = func->info.function.analytic.offset;
      return (offset->node_type == PT_VALUE && offset->type_enum == PT_TYPE_INTEGER
	      && offset->info.value.data_value.i >= 0);

    default:
      return false;
    }
}

/*
 * qo_check_sort_limit_analytic_pre () - check if an analytic function needs rows that a SORT-LIMIT plan drops
 * return : node
 * parser (in) : parser context
 * node (in)   : node of the select list
 * arg (in/out) : QO_SORT_LIMIT_ANALYTIC_CHECK
 * continue_walk (in/out) :
 *
 * Note: A SORT-LIMIT plan keeps every row which sorts before the last row it keeps. The functions of
 *  qo_is_analytic_of_preceding_rows () need no dropped row if the ORDER BY of the query sorts a partition as their own
 *  ORDER BY does.
 */
static PT_NODE *
qo_check_sort_limit_analytic_pre (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  QO_SORT_LIMIT_ANALYTIC_CHECK *check = (QO_SORT_LIMIT_ANALYTIC_CHECK *) arg;
  PT_NODE *window_col, *query_col, *partition_col;

  if (PT_IS_QUERY_NODE_TYPE (node->node_type))
    {
      *continue_walk = PT_LIST_WALK;
      return node;
    }
  if (!PT_IS_ANALYTIC_NODE (node))
    {
      return node;
    }

  window_col = node->info.function.analytic.order_by;
  if (qo_is_analytic_of_preceding_rows (node) && window_col != NULL)
    {
      for (query_col = check->order_by; window_col != NULL && query_col != NULL; query_col = query_col->next)
	{
	  if (qo_is_window_col_of_order_by (parser, check->select_list, window_col, query_col)
	      && window_col->info.sort_spec.asc_or_desc == query_col->info.sort_spec.asc_or_desc
	      && pt_to_null_ordering (window_col) == pt_to_null_ordering (query_col))
	    {
	      window_col = window_col->next;
	      continue;
	    }

	  /* a PARTITION BY column has one value in a partition: it does not change the order there */
	  for (partition_col = node->info.function.analytic.partition_by; partition_col != NULL;
	       partition_col = partition_col->next)
	    {
	      if (qo_is_window_col_of_order_by (parser, check->select_list, partition_col, query_col))
		{
		  break;
		}
	    }
	  if (partition_col == NULL)
	    {
	      break;
	    }
	}
      if (window_col == NULL)
	{
	  return node;
	}
    }

  check->needs_all_rows = true;
  *continue_walk = PT_STOP_WALK;

  return node;
}

/*
 * qo_discover_sort_limit_join_nodes () - discover nodes which are joined to
 *					  this node and do not need to be
 *					  taken into consideration when
 *					  evaluating sort and limit operators
 * return : void
 * env (in)	      : environment
 * node (in)	      : node to process
 * order_nodes (in)   : nodes on which the query will be ordered
 * dep_nodes (in/out) : nodes which are dependent on this one for sort and
 *			limit evaluation
 *
 * Note: A node joined to this node is independent of the sort and limit
 *  operator evaluation if we are not ordering results based on it and
 *  one of the following conditions is true:
 *  1. Is left outer joined to to node
 *  2. Is inner joined to this node through a primary key->foreign key
 *     relationship (see qo_is_pk_fk_full_join)
 */
static void
qo_discover_sort_limit_join_nodes (QO_ENV * env, QO_NODE * node, BITSET * order_nodes, BITSET * dep_nodes)
{
  BITSET join_nodes;
  BITSET_ITERATOR bi;
  QO_TERM *term;
  int i;

  bitset_init (dep_nodes, env);
  bitset_init (&join_nodes, env);

  for (i = 0; i < env->nedges; i++)
    {
      term = QO_ENV_TERM (env, i);
      if (BITSET_MEMBER (QO_TERM_NODES (term), QO_NODE_IDX (node)))
	{
	  if (QO_TERM_CLASS (term) == QO_TC_JOIN
	      && ((QO_TERM_JOIN_TYPE (term) == JOIN_LEFT && QO_TERM_HEAD (term) == node)
		  || (QO_TERM_JOIN_TYPE (term) == JOIN_RIGHT && QO_TERM_TAIL (term) == node)))
	    {
	      /* Other nodes in this term are outer joined with our node. We can safely add them to dep_nodes if we're
	       * not ordering on them */
	      bitset_union (dep_nodes, &QO_TERM_NODES (term));

	      /* remove nodes on which we're ordering */
	      bitset_difference (dep_nodes, order_nodes);
	    }
	  else if (QO_TERM_CLASS (term) == QO_TC_PATH)
	    {
	      /* path edges are always independent */
	      bitset_difference (dep_nodes, &QO_TERM_NODES (term));
	    }
	  else
	    {
	      bitset_union (&join_nodes, &QO_TERM_NODES (term));
	    }
	}
    }

  /* remove nodes on which we're ordering from the list */
  bitset_difference (&join_nodes, order_nodes);

  /* process inner joins */
  for (i = bitset_iterate (&join_nodes, &bi); i != -1; i = bitset_next_member (&bi))
    {
      if (qo_is_pk_fk_full_join (env, node, QO_ENV_NODE (env, i)))
	{
	  bitset_add (dep_nodes, i);
	}
    }
}

/*
 * qo_is_pk_fk_full_join () - verify if the join between two nodes can be
 *			      fully expressed through a foreign key->primary
 *			      key join
 * return : true if there is a pk->fk relationship, false otherwise
 * env (in) :
 * fk_node (in) : node which should have a foreign key
 * pk_node (in) : node which should have a primary key
 *
 * Note: Full PK->FK relationships guarantee that any tuple from the FK node
 *  generates a single tuple in the PK node. This relationship allows us to
 *  apply some optimizations (like SORT-LIMIT). This relationship exists if
 *  the following conditions are met:
 *  1. PK node has only EQ predicates.
 *  2. All terms from PK node are join edges
 *  3. The segments involved in terms are a prefix of the primary key index
 *  4. There is a foreign key in the fk_node which references the pk_node's
 *     primary key and the join uses the same prefix of the foreign key as
 *     that the of the primary key.
 *  5. pk_node is not joined by an anti join, which drops the fk_node rows
 *     that find a pk_node row.
 *  6. All columns of the foreign key are NOT NULL. A row with a NULL in any of
 *     them, joined or not, is not checked against the primary key.
 *  7. No outer join fills fk_node with NULLs.
 */
static bool
qo_is_pk_fk_full_join (QO_ENV * env, QO_NODE * fk_node, QO_NODE * pk_node)
{
  int i, j;
  QO_NODE_INDEX *node_indexp;
  QO_INDEX_ENTRY *pk_idx = NULL, *fk_idx = NULL;
  QO_TERM *term;
  QO_SEGMENT *fk_seg, *pk_seg;
  BITSET fk_nodes, null_suppliers;
  bool is_null_supplied;

  if (QO_NODE_PT_JOIN_TYPE (pk_node) == PT_JOIN_ANTI)
    {
      /* the join terms of an anti join are marked JOIN_INNER, so the check of the join type below lets them pass */
      return false;
    }

  node_indexp = QO_NODE_INDEXES (pk_node);
  if (node_indexp == NULL)
    {
      return false;
    }

  pk_idx = NULL;
  for (i = 0; i < QO_NI_N (node_indexp); i++)
    {
      pk_idx = QO_NI_ENTRY (node_indexp, i)->head;
      if (pk_idx->constraints->type == SM_CONSTRAINT_PRIMARY_KEY)
	{
	  break;
	}
      pk_idx = NULL;
    }

  if (pk_idx == NULL)
    {
      /* node either does not have a primary key or it is not referenced in any way in this statement */
      return false;
    }

  /* find the foreign key on fk_node which references pk_node */
  node_indexp = QO_NODE_INDEXES (fk_node);
  if (node_indexp == NULL)
    {
      return false;
    }

  fk_idx = NULL;
  for (i = 0; i < QO_NI_N (node_indexp); i++)
    {
      fk_idx = QO_NI_ENTRY (node_indexp, i)->head;
      if (fk_idx->constraints->type != SM_CONSTRAINT_FOREIGN_KEY)
	{
	  fk_idx = NULL;
	  continue;
	}
      if (BTID_IS_EQUAL (&fk_idx->constraints->fk_info->ref_class_pk_btid, &pk_idx->constraints->index_btid))
	{
	  /* These are the droids we're looking for */
	  break;
	}
      fk_idx = NULL;
    }

  if (fk_idx == NULL)
    {
      /* No matching foreign key */
      return false;
    }

  for (i = 0; fk_idx->constraints->attributes[i] != NULL; i++)
    {
      if (!(fk_idx->constraints->attributes[i]->flags & SM_ATTFLAG_NON_NULL))
	{
	  return false;
	}
    }

  bitset_init (&fk_nodes, env);
  bitset_init (&null_suppliers, env);
  bitset_add (&fk_nodes, QO_NODE_IDX (fk_node));
  qo_get_null_suppliers_of_nodes (env, NULL, &fk_nodes, &null_suppliers);
  is_null_supplied = !bitset_is_empty (&null_suppliers);
  bitset_delset (&fk_nodes);
  bitset_delset (&null_suppliers);
  if (is_null_supplied)
    {
      return false;
    }

  /* Make sure we don't have gaps in the primary key columns */
  for (i = 0; i < pk_idx->nsegs; i++)
    {
      if (pk_idx->seg_idxs[i] == -1)
	{
	  if (i == 0)
	    {
	      /* first col must be present */
	      return false;
	    }
	  /* this has to be the last one */
	  for (j = i + 1; j < pk_idx->nsegs; j++)
	    {
	      if (pk_idx->seg_idxs[j] != -1)
		{
		  return false;
		}
	    }
	  break;
	}
    }

  if (pk_idx->nsegs > fk_idx->nsegs)
    {
      /* The number of segments from primary key should be less than those referenced in the foreign key. We can have
       * more segments referenced from the foreign key because we don't care about other terms from the fk node
       */
      return false;
    }

  /* Verify that all terms from pk_node reference terms from fk_node. If we find a term which only references pk_node,
   * we can abandon the search.
   */
  for (i = 0; i < env->nterms; i++)
    {
      term = QO_ENV_TERM (env, i);

      if (QO_TERM_CLASS (term) == QO_TC_DUMMY_JOIN)
	{
	  if (BITSET_MEMBER (QO_TERM_NODES (term), QO_NODE_IDX (pk_node))
	      && ((QO_TERM_JOIN_TYPE (term) == JOIN_LEFT && QO_TERM_TAIL (term) == fk_node)
		  || (QO_TERM_JOIN_TYPE (term) == JOIN_RIGHT && QO_TERM_HEAD (term) == fk_node)))
	    {
	      /* fk_node is the null-supplying side of an outer join whose ON clause does not read both nodes, so a row of
	       * fk_node can be left out of the join. The preserved side keeps all its rows and is not refused */
	      return false;
	    }

	  /* skip always true dummy join terms */
	  continue;
	}

      if (QO_TERM_IS_FLAGED (term, QO_TERM_IMPLIED))
	{
	  /* skip implied join terms; they add no independent constraints and must not
	   * falsely invalidate the PK-FK full-join */
	  continue;
	}

      if (!BITSET_MEMBER (QO_TERM_NODES (term), QO_NODE_IDX (pk_node)))
	{
	  continue;
	}

      if (!BITSET_MEMBER (pk_idx->terms, QO_TERM_IDX (term)))
	{
	  /* Term does not use pk_idx. This means that there is a predicate on pk_node outside of the primary key */
	  return false;
	}

      if (QO_TERM_JOIN_TYPE (term) != JOIN_INNER)
	{
	  /* we're only interested in inner joins */
	  return false;
	}

      if (!BITSET_MEMBER (QO_TERM_NODES (term), QO_NODE_IDX (fk_node)))
	{
	  /* found a term belonging to pk_node which does not reference the fk_node. This means pk_node is not full
	   * joined with fk_node
	   */
	  return false;
	}

      if (QO_TERM_CLASS (term) != QO_TC_JOIN || !QO_TERM_IS_FLAGED (term, QO_TERM_EQUAL_OP))
	{
	  /* Not a join term, bail out */
	  return false;
	}

      /* Iterate through segments and make sure we're joining same columns. E.g.: For PK(Pa, Pb) and FK (Fa, Fb), make
       * sure the terms are not Pa = Fb or Pb = Fa
       */
      if (term->can_use_index != 2)
	{
	  return false;
	}
      if (QO_SEG_HEAD (QO_TERM_INDEX_SEG (term, 0)) == fk_node)
	{
	  fk_seg = QO_TERM_INDEX_SEG (term, 0);
	  pk_seg = QO_TERM_INDEX_SEG (term, 1);
	}
      else
	{
	  pk_seg = QO_TERM_INDEX_SEG (term, 0);
	  fk_seg = QO_TERM_INDEX_SEG (term, 1);
	}

      /* make sure pk_seg and fk_seg reference the same position in the two indexes */
      for (j = 0; j < pk_idx->nsegs; j++)
	{
	  if (pk_idx->seg_idxs[j] == QO_SEG_IDX (pk_seg))
	    {
	      assert (j < fk_idx->nsegs);
	      if (fk_idx->seg_idxs[j] != QO_SEG_IDX (fk_seg))
		{
		  /* not joining the same column */
		  return false;
		}
	      break;
	    }
	}
    }

  return true;
}

/*
 * qo_match_fk_prefix () - match composite FK columns with the referenced PK
 * return : number of leading columns matched
 * env (in)              : environment
 * fk_idx (in)           : FK index entry
 * pk_idx (in)           : referenced PK index entry
 * fk_col_segs_out (out) : matched FK-side segments
 * col_eqclasses_out (out): matched equivalence classes, NULL where the column is matched by its term
 * col_terms_out (out)   : matched SEMI/ANTI equalities, NULL where the column is matched by its equivalence class
 *
 * Note: matching is based on equivalence classes so that it remains valid
 *  when redundant FK-PK join terms are removed by qo_check_skip_term().
 *  A SEMI/ANTI equality is kept out of them (qo_analyze_term ()), so it is matched by the term itself.
 *
 * Note: a nullable FK column is matched the same as a NOT NULL one, with no separate NULL-ratio
 *  correction applied to the floor. A correction would double-count against an explicit IS NOT
 *  NULL (or similar) predicate elsewhere, since nothing here sees every predicate that may already
 *  be pricing the same NULL rows out; leaving it out is a bounded overestimate instead.
 */
static int
qo_match_fk_prefix (QO_ENV * env, QO_INDEX_ENTRY * fk_idx, QO_INDEX_ENTRY * pk_idx, QO_SEGMENT ** fk_col_segs_out,
		    QO_EQCLASS ** col_eqclasses_out, QO_TERM ** col_terms_out)
{
  int i, max_cols;
  QO_SEGMENT *fk_seg, *pk_seg;
  QO_EQCLASS *eqc;
  QO_TERM *term;

  max_cols = MIN (pk_idx->nsegs, fk_idx->nsegs);

  for (i = 0; i < max_cols; i++)
    {
      if (fk_idx->seg_idxs[i] == -1 || pk_idx->seg_idxs[i] == -1)
	{
	  /* this constraint column is not referenced by the current query */
	  break;
	}

      fk_seg = QO_ENV_SEG (env, fk_idx->seg_idxs[i]);
      pk_seg = QO_ENV_SEG (env, pk_idx->seg_idxs[i]);

      eqc = QO_SEG_EQCLASS (fk_seg);
      term = NULL;
      if (eqc == NULL || eqc == QO_UNORDERED || eqc != QO_SEG_EQCLASS (pk_seg))
	{
	  term = qo_find_equi_join_term (env, fk_seg, pk_seg);
	  if (term == NULL)
	    {
	      break;
	    }
	  eqc = NULL;
	}

      fk_col_segs_out[i] = fk_seg;
      col_eqclasses_out[i] = eqc;
      col_terms_out[i] = term;
    }

  return i;
}

/*
 * qo_find_equi_join_term () - find the equi-join term between two segments
 * return : the term, NULL if there is none
 * env (in)  : environment
 * seg1 (in) : one segment
 * seg2 (in) : the other segment
 */
static QO_TERM *
qo_find_equi_join_term (QO_ENV * env, QO_SEGMENT * seg1, QO_SEGMENT * seg2)
{
  QO_TERM *term;
  int t;

  for (t = 0; t < env->nterms; t++)
    {
      term = QO_ENV_TERM (env, t);
      if (QO_TERM_CLASS (term) == QO_TC_JOIN && qo_is_equi_join_term (term)
	  && BITSET_MEMBER (QO_TERM_SEGS (term), QO_SEG_IDX (seg1))
	  && BITSET_MEMBER (QO_TERM_SEGS (term), QO_SEG_IDX (seg2)))
	{
	  return term;
	}
    }

  return NULL;
}

/*
 * qo_mark_fk_join_selectivity_floor () - record composite FK constraints
 *					   whose join selectivity should be
 *					   floored to 1 / (parent cardinality)
 * return : void
 * env (in) : environment
 *
 * Note: for a 2+ column PK-FK join, per-term selectivities are still
 *  multiplied independently in planner_visit_node(), underestimating the
 *  join by ignoring the correlation guaranteed by the constraint. This finds
 *  every composite FK-PK column prefix (see qo_match_fk_prefix()) and
 *  records it in env->fk_join_info, one entry per FK constraint - fk_node
 *  and pk_node can be linked by more than one FK constraint (e.g. two
 *  different FK's on fk_node both referencing pk_node's primary key), and
 *  each is recorded separately rather than only the first one found.
 *
 *  Each entry's fk_col_segs and col_eqclasses are used to look up which
 *  terms stand for its columns at the step that actually connects fk_node
 *  and pk_node; the terms themselves are not tagged here. This is
 *  necessary because qo_check_skip_term() may judge a literal edge
 *  redundant and leave an eqclass-equivalent term on some other node pair
 *  in its place (e.g. supplier-lineitem standing in for partsupp-lineitem),
 *  so a fixed term set recorded here would miss that substitute. Single-
 *  column FK joins are left as-is.
 */
static void
qo_mark_fk_join_selectivity_floor (QO_ENV * env)
{
  int i, j, k, m, n_matched;
  size_t n_pairs, cap, fi;
  QO_NODE *node_i, *node_j, *fk_node, *pk_node;
  QO_NODE_INDEX *fk_node_indexp, *pk_node_indexp;
  QO_INDEX_ENTRY *fk_idx, *pk_idx;
  QO_FK_JOIN_INFO *info_arr;
  QO_SEGMENT **fk_col_segs;
  QO_EQCLASS **col_eqclasses;
  QO_TERM **col_terms;

  info_arr = NULL;
  cap = 0;
  n_pairs = 0;

  /* iterate every ordered pair, not just every unordered pair once: we don't know a priori which of the two
   * nodes is the FK side, so (node_i, node_j) and (node_j, node_i) are both tried as separate iterations below */
  for (i = 0; i < env->nnodes; i++)
    {
      node_i = QO_ENV_NODE (env, i);

      for (j = 0; j < env->nnodes; j++)
	{
	  if (i == j)
	    {
	      continue;
	    }
	  node_j = QO_ENV_NODE (env, j);

	  fk_node = node_i;
	  pk_node = node_j;

	  pk_node_indexp = QO_NODE_INDEXES (pk_node);
	  if (pk_node_indexp == NULL)
	    {
	      continue;
	    }

	  fk_node_indexp = QO_NODE_INDEXES (fk_node);
	  if (fk_node_indexp == NULL)
	    {
	      continue;
	    }

	  /* every FK constraint on fk_node that references pk_node's primary key gets its own entry - two
	   * different constraints referencing the same parent PK must not be conflated into one, even if
	   * qo_assign_eq_classes() ends up merging their columns into the same equivalence classes */
	  for (k = 0; k < QO_NI_N (fk_node_indexp); k++)
	    {
	      fk_idx = QO_NI_ENTRY (fk_node_indexp, k)->head;
	      if (fk_idx->constraints->type != SM_CONSTRAINT_FOREIGN_KEY)
		{
		  continue;
		}

	      pk_idx = NULL;
	      for (m = 0; m < QO_NI_N (pk_node_indexp); m++)
		{
		  if (BTID_IS_EQUAL (&QO_NI_ENTRY (pk_node_indexp, m)->head->constraints->index_btid,
				     &fk_idx->constraints->fk_info->ref_class_pk_btid))
		    {
		      pk_idx = QO_NI_ENTRY (pk_node_indexp, m)->head;
		      break;
		    }
		}

	      if (pk_idx == NULL || pk_idx->nsegs < 2 || QO_NODE_NCARD (pk_node) <= 0)
		{
		  continue;
		}
	      /* Only PRIMARY KEY reaches here. UNIQUE is considered for future FK support,
	       * while REVERSE_UNIQUE does not reach this path. */
	      assert (SM_IS_CONSTRAINT_UNIQUE_FAMILY (pk_idx->constraints->type));

	      /* Secure room for one more entry before any per-candidate allocation below, so that a capacity
	       * failure here never has to unwind a not-yet-owned temporary allocation - only already-registered
	       * entries and info_arr itself (see the fk_join_info_fail cleanup). This also enforces that the
	       * count never grows past what env->n_fk_join_info (an int) can hold. */
	      if (n_pairs >= (size_t) INT_MAX)
		{
		  goto fk_join_info_fail;
		}
	      if (n_pairs >= cap)
		{
		  size_t new_cap;
		  QO_FK_JOIN_INFO *new_info_arr;

		  if (cap > SIZE_MAX / 2)
		    {
		      goto fk_join_info_fail;
		    }
		  new_cap = (cap == 0) ? 8 : cap * 2;

		  if (new_cap > SIZE_MAX / sizeof (QO_FK_JOIN_INFO))
		    {
		      goto fk_join_info_fail;
		    }
		  new_info_arr = (QO_FK_JOIN_INFO *) realloc (info_arr, sizeof (QO_FK_JOIN_INFO) * new_cap);
		  if (new_info_arr == NULL)
		    {
		      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
			      sizeof (QO_FK_JOIN_INFO) * new_cap);
		      goto fk_join_info_fail;
		    }
		  info_arr = new_info_arr;
		  cap = new_cap;
		}

	      fk_col_segs = (QO_SEGMENT **) malloc (sizeof (QO_SEGMENT *) * pk_idx->nsegs);
	      col_eqclasses = (QO_EQCLASS **) malloc (sizeof (QO_EQCLASS *) * pk_idx->nsegs);
	      col_terms = (QO_TERM **) malloc (sizeof (QO_TERM *) * pk_idx->nsegs);
	      if (fk_col_segs == NULL || col_eqclasses == NULL || col_terms == NULL)
		{
		  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
			  sizeof (QO_SEGMENT *) * pk_idx->nsegs);
		  free_and_init (fk_col_segs);
		  free_and_init (col_eqclasses);
		  free_and_init (col_terms);
		  goto fk_join_info_fail;
		}

	      n_matched = qo_match_fk_prefix (env, fk_idx, pk_idx, fk_col_segs, col_eqclasses, col_terms);
	      if (n_matched < 2 || n_matched < MIN (pk_idx->nsegs, fk_idx->nsegs))
		{
		  /* single-column FK-PK join, or only a leading prefix of a composite FK/PK matched: a partial
		   * key match does not guarantee each FK row matches exactly one parent row, so the floor must not
		   * be applied; leave the ordinary per-term selectivity alone */
		  free_and_init (fk_col_segs);
		  free_and_init (col_eqclasses);
		  free_and_init (col_terms);
		  continue;
		}

	      /* room for this entry was already secured above */
	      info_arr[n_pairs].fk_node = fk_node;
	      info_arr[n_pairs].pk_node = pk_node;
	      info_arr[n_pairs].floor_selectivity = 1.0 / QO_NODE_NCARD (pk_node);
	      info_arr[n_pairs].fk_col_segs = fk_col_segs;
	      info_arr[n_pairs].col_eqclasses = col_eqclasses;
	      info_arr[n_pairs].col_terms = col_terms;
	      info_arr[n_pairs].n_cols = n_matched;
	      n_pairs++;
	    }
	}
    }

  if (n_pairs == 0)
    {
      free_and_init (info_arr);
      return;
    }

  env->fk_join_info = info_arr;
  env->n_fk_join_info = (int) n_pairs;
  return;

fk_join_info_fail:
  /* overflow, count-limit, or realloc failure while growing info_arr: abandon the whole FK-floor
   * optimization for this query rather than keep a partial, iteration-order-dependent subset. Nothing has
   * been assigned to env->fk_join_info/env->n_fk_join_info yet, so the caller sees exactly the same "no FK
   * floor info" state as if this function had found nothing to register at all. */
  for (fi = 0; fi < n_pairs; fi++)
    {
      free_and_init (info_arr[fi].fk_col_segs);
      free_and_init (info_arr[fi].col_eqclasses);
      free_and_init (info_arr[fi].col_terms);
    }
  free_and_init (info_arr);
}

/*
 * qo_is_non_mvcc_class_with_index () - Is disabled-MVCC class with index.
 *
 * return	      : True/false.
 * class_entry_p (in) : QO class entry.
 */
static bool
qo_is_non_mvcc_class_with_index (QO_CLASS_INFO_ENTRY * class_entry_p)
{
  /* Index scan is currently optimized for MVCC and doesn't work properly for non-MVCC classes. Disable index scan for
   * MVCC-disabled classes that have indexes. Index is still used to find unique object by key.
   */
  return (oid_check_cached_class_oid (OID_CACHE_SERIAL_CLASS_ID, &class_entry_p->oid)
	  || oid_check_cached_class_oid (OID_CACHE_HA_APPLY_INFO_CLASS_ID, &class_entry_p->oid));
}
