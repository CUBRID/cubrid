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
 * query_planner.h - Query plan
 */

#ifndef _QUERY_PLANNER_H_
#define _QUERY_PLANNER_H_

#ident "$Id$"

#if defined (SERVER_MODE)
#error Does not belong to server module
#endif /* SERVER_MODE */

#include "optimizer.h"

// forward definitions
struct xasl_node;
namespace cubxasl
{
  struct analytic_eval_type;
}

typedef enum
{
  QO_PLANTYPE_SCAN,
  QO_PLANTYPE_SORT,
  QO_PLANTYPE_JOIN,
  QO_PLANTYPE_FOLLOW,
  QO_PLANTYPE_WORST
} QO_PLANTYPE;

typedef enum
{
  QO_SCANMETHOD_SEQ_SCAN,
  QO_SCANMETHOD_INDEX_SCAN,
  QO_SCANMETHOD_INDEX_ORDERBY_SCAN,
  QO_SCANMETHOD_INDEX_GROUPBY_SCAN,
  QO_SCANMETHOD_INDEX_SCAN_INSPECT,
  QO_SCANMETHOD_INDEX_ANALYTIC_SCAN
} QO_SCANMETHOD;

typedef enum
{
  QO_JOINMETHOD_NL_JOIN,
  QO_JOINMETHOD_IDX_JOIN,
  QO_JOINMETHOD_MERGE_JOIN,
  QO_JOINMETHOD_HASH_JOIN
} QO_JOINMETHOD;

typedef struct qo_plan_vtbl QO_PLAN_VTBL;
struct qo_plan_vtbl
{
  const char *plan_string;
  void (*fprint_fn) (QO_PLAN *, FILE *, int);
  void (*walk_fn) (QO_PLAN *, void (*)(QO_PLAN *, void *), void *, void (*)(QO_PLAN *, void *), void *);
  void (*free_fn) (QO_PLAN *);
  void (*cost_fn) (QO_PLAN *);
  void (*default_cost) (QO_PLAN *);
  void (*info_fn) (QO_PLAN *, FILE *, int);
  const char *info_string;
};

typedef enum
{
  PLAN_COMP_UNK = -2,
  PLAN_COMP_LT = -1,
  PLAN_COMP_EQ = 0,
  PLAN_COMP_GT = 1
} QO_PLAN_COMPARE_RESULT;

typedef enum
{
  PLAN_PARALLEL_OPT_USE = 1,
  PLAN_PARALLEL_OPT_NO = 0,
  PLAN_PARALLEL_OPT_CANNOT_USE = -1,
  PLAN_PARALLEL_OPT_CAN_USE = -2,
} QO_PLAN_PARALLEL_OPT_USE;

typedef enum
{
  PLAN_MULTI_RANGE_OPT_USE = 1,
  PLAN_MULTI_RANGE_OPT_NO = 0,
  PLAN_MULTI_RANGE_OPT_CANNOT_USE = -1,
  PLAN_MULTI_RANGE_OPT_CAN_USE = -2
} QO_PLAN_MULTI_RANGE_OPT_USE;

typedef enum
{
  QO_PLAN_SKIP_ORDERBY_USE = 1,
  QO_PLAN_SKIP_ORDERBY_NO = 0,
  QO_PLAN_SKIP_ORDERBY_CANNOT_USE = -1,
  QO_PLAN_SKIP_ORDERBY_CAN_USE = -2,
} QO_PLAN_SKIP_ORDERBY_OPT;

#define DEFAULT_NULL_SELECTIVITY (double) 0.01
#define DEFAULT_EXISTS_SELECTIVITY (double) 0.1
#define DEFAULT_SELECTIVITY (double) 0.1
#define DEFAULT_EQUAL_SELECTIVITY (double) 0.001
#define DEFAULT_EQUIJOIN_SELECTIVITY (double) 0.001
#define DEFAULT_COMP_SELECTIVITY (double) 0.1
#define DEFAULT_BETWEEN_SELECTIVITY (double) 0.01
#define DEFAULT_IN_SELECTIVITY (double) 0.01
#define DEFAULT_RANGE_SELECTIVITY (double) 0.1

#define QO_MJOIN_MAX_SORT_TERMS	16	/* m-join terms considered for following an index key order */

typedef enum PRED_CLASS
{
  PC_ATTR,
  PC_CONST,
  PC_HOST_VAR,
  PC_SUBQUERY,
  PC_SET,
  PC_OTHER,
  PC_MULTI_ATTR
} PRED_CLASS;

struct qo_plan
{
  QO_INFO *info;

  int refcount;

  /*
   * A plan is "top-rooted" if it is a top level plan
   */
  bool top_rooted;

  /*
   * A plan is "well-rooted" if it is a scan plan, or if it is a follow
   * plan whose subplan is itself well-rooted.  These are plans that
   * won't require the construction of any temporary files during
   * execution.  The current generation of XASL can't cope with
   * temporary files for some kinds of queries (in particular, those
   * with subqueries in the select list), so we have to be sure to
   * avoid generating plans that require that kind of implementation.
   */
  bool well_rooted;

  /* CPU and IO cost which are fixed against join position(inner or outer) */
  double fixed_cpu_cost, fixed_io_cost;
  /* CPU and IO cost which are variable according to join position */
  double variable_cpu_cost, variable_io_cost;
  BITSET sarged_terms;
  QO_EQCLASS *order;
  PT_NODE *iscan_sort_list;	/* sorting fields */

  /*
   * The set of correlated subqueries that are "covered" by this plan.
   * These are the subqueries that must be reevaluated every time a new
   * candidate row is produced by this plan.
   */
  BITSET subqueries;

  QO_PLANTYPE plan_type;
  QO_PLAN_VTBL *vtbl;

  union
  {
    struct
    {
      QO_PLAN *link;
    } free;

    struct
    {
      QO_SCANMETHOD scan_method;	/* SEQ_SCAN, INDEX_SCAN */
      QO_NODE *node;
      BITSET terms;
      BITSET kf_terms;
      bool index_equi;
      bool index_cover;		/* covered index scan flag */
      bool index_iss;		/* index skip scan flag */
      int iss_ncols;		/* leading index columns an index skip scan skips */
      int iss_lead_term;	/* the range term on the skipped column its searches stay in, -1 if none */
      bool index_loose;		/* loose index scan flag */
      bool bitmap_heap;		/* the heap rows are read in file order, through a bitmap of the rows the index found */
      QO_NODE_INDEX_ENTRY *index;
      BITSET multi_col_range_segs;	/* range condition segs for multi_col_term */
      BITSET hash_terms;	/* hash_terms for hash list scan */
    } scan;

    /*
     * Sort nodes are now really "build a temp file" nodes; the
     * created temp file may be sorted or unsorted.  If sorted, the
     * `order' field indicates the sorting order; if unsorted, the
     * `order' field is NULL.  The `tmpnum' field is assigned during
     * plan finalization; it is the logical number of the temporary
     * file to be created at runtime.
     */
    struct
    {
      SORT_TYPE sort_type;
#if 0				/* DO NOT DELETE ME - need future work */
      SORT_LIST *sort_list;
#endif
      QO_PLAN *subplan;
      xasl_node *xasl;
    } sort;

    struct
    {
      JOIN_TYPE join_type;	/* JOIN_INNER, _LEFT, _RIGHT, _OUTER, _SEMI, _ANTI */
      QO_JOINMETHOD join_method;	/* NL_JOIN, MERGE_JOIN */
      QO_PLAN *outer;
      QO_PLAN *inner;
      BITSET join_terms;	/* all join edges */
      BITSET during_join_terms;	/* during join terms */
      BITSET other_outer_join_terms;	/* for merge outer join only */
      BITSET after_join_terms;	/* after join terms */
      BITSET hash_terms;	/* hash_terms for hash list scan */
      bool outer_sorted;	/* m-join: outer index scan already yields the merge order */
      bool inner_sorted;
      bool outer_sort_uncharged;	/* m-join: input re-sorted although qo_sort_cost () charged nothing for it */
      bool inner_sort_uncharged;
      int nordered_terms;	/* m-join: 0 compares join_terms in bitset order, else ordered_terms */
      int ordered_terms[QO_MJOIN_MAX_SORT_TERMS];	/* join term indexes in the sorted input's key order */
    } join;

    struct
    {
      QO_PLAN *head;
      QO_TERM *path;
    } follow;

  } plan_un;

  QO_PLAN_PARALLEL_OPT_USE parallel_opt_use;	/* used to determine if this plan uses parallel opt */
  QO_PLAN_MULTI_RANGE_OPT_USE multi_range_opt_use;	/* used to determine if this plan uses multi range opt */
  QO_PLAN_SKIP_ORDERBY_OPT skip_orderby_opt;	/* used to determine if this plan uses skip orderby opt */
  // *INDENT-OFF*
  cubxasl::analytic_eval_type *analytic_eval_list;	/* analytic evaluation list */
  // *INDENT-ON*
  bool has_sort_limit;		/* true if this plan or one if its subplans is a SORT-LIMIT plan */
  bool parallel_driven;		/* costed as run in parallel (CBRD-27474): a nested loop whose driving scan the
				   executor splits among workers, inherited along the chain (qo_nljoin_cost ()),
				   or a hash join whose build/probe runs in parallel (qo_hjoin_cost ()) */
  bool use_iscan_descending;
  bool need_final_sort;
  bool groupby_skip_join;	/* a join that skips the GROUP BY in its driving scan's order (CBRD-27685); the scan's
				   index is marked only when this plan is chosen (qo_planner_search ()) */
  bool groupby_skip_scan;	/* a scan that skips the GROUP BY; the index entry it shares with the other plans of the
				 * index is marked when it is chosen */

  /* Rows this NL join is expected to emit under LIMIT: the LIMIT itself, or fewer when the outer runs out
   * first. Used as the next join level's driving row count and for the plan dump. */
  double limit_nljoin_guessed_card;
  double limit_scan_fraction;	/* the share of its rows an index scan that stops at the LIMIT of the query was charged
				 * for (qo_scan_limit_fraction ()); 1 when charged whole */
  double limit_whole_cpu_cost;	/* the variable cost of such a scan read whole; set when limit_scan_fraction < 1 */
  double limit_whole_io_cost;
  double iscan_index_rows;	/* index-condition-only rows per probe (before non-index filters); set by
				   qo_iscan_cost, consumed by qo_nljoin_cost for the repeated-probe N */
  double iscan_range_rows;	/* rows in the key range per probe, covering scans included; set by
				   qo_iscan_cost, consumed by qo_nljoin_cost for a SEMI / ANTI idx-join inner,
				   which stops on the first row of the range */
  double iscan_heap_io;		/* heap-page share of variable_io_cost per probe (0 for covering scans);
				   set by qo_iscan_cost. qo_nljoin_cost saturates only this share with the
				   repeated-probe (Mackert-Lohman) correction -- the correction models heap
				   re-fetches, so the per-probe leaf/ISS charges must survive it */
  double iscan_descent_cpu;	/* per-probe root-to-leaf descent cpu (key compares + page steps);
				   set by qo_iscan_cost, consumed only by qo_nljoin_cost on the inner side.
				   Kept out of variable_cpu_cost: the driving side of a join and a standalone
				   scan descend once per execution, and charging them per row taxed index
				   scans with no qo_sscan_cost counterpart (broke exact plan ties on tiny
				   and statistics-less tables) */
  double iscan_uncover_io;	/* heap fetch cost of a covered scan that qo_is_func_index_cover_routed () holds,
				   paid only where its output goes through a list file */
  double iscan_uncover_cpu;
};

#define qo_plan_add_ref(p)	((p->refcount)++, (p))
#define qo_plan_del_ref(p)	do {					      \
					QO_PLAN *__p = (p);		      \
					if ((__p) && --(__p->refcount) == 0) \
					    qo_plan_free(__p);		      \
				    } while(0)
#define qo_plan_release(p)	do {					      \
					QO_PLAN *__p = (p);		      \
					if ((__p) && (__p->refcount) == 0) \
					    qo_plan_free(__p);		      \
				    } while(0)

#define NPLANS		4	/* Maximum number of plans to keep in a PlanVec */
#define QO_PLAN_HAS_LIMIT(plan) (plan && plan->info && plan->info->env && \
        PT_IS_SELECT (plan->info->env->pt_tree) && \
        ( plan->info->env->pt_tree->info.query.limit != NULL || plan->info->env->pt_tree->info.query.orderby_for != NULL))
#define QO_PLAN_HAS_CONSTANT_LIMIT(plan) (plan && plan->info && plan->info->env && \
				  !DB_IS_NULL (&QO_ENV_LIMIT_VALUE (plan->info->env)) && \
                                  db_get_bigint (&QO_ENV_LIMIT_VALUE (plan->info->env)) > 0)

typedef struct qo_planvec QO_PLANVEC;
struct qo_planvec
{
  QO_PLAN *plan[NPLANS];
  int nplans;
  bool overflow;
};

struct qo_info
{
  struct qo_info *next;

  /*
   * The environment relative to which all of the following sets, etc.
   * make sense.
   */
  QO_ENV *env;

  /*
   * The Planner instance to which this Info node belongs.  I wish
   * we didn't have to do this, but there are just enough occassions
   * where we need the back pointer that it is easier just to include
   * it and be done with it.  This pointer is NULL if this info node
   * has been "detached" from the planner; this happens when the
   * winning plan is "finalized".
   */
  QO_PLANNER *planner;

  /*
   * The lowest-cost plan without regard to ordering.
   */
  QO_PLANVEC best_no_order;

  /*
   * The plans that read a heap through a bitmap. They are kept apart: a position that cannot run one (the inner
   * of a nested loop or merge join, an ordered input) reads best_no_order and planvec as it did.
   */
  QO_PLANVEC best_bitmap;

  /*
   * The cheapest plan of a part of a join that drives it up to a LIMIT without ORDER BY, or NULL. It is kept apart
   * as well: its cost holds only as the outer of a nested loop (qo_plan_drives_limit_only ()).
   */
  QO_PLAN *limit_drive_plan;

  /*
   * The set of nodes joined by the plans at this node.
   */
  BITSET nodes;

  /*
   * All of the terms accounted for by the plans in this node and their
   * descendents, i.e., the complement of the terms remaining to be
   * dealt with.
   */
  BITSET terms;

  /*
   * The equivalence classes represented by all of the attributes
   * (segments) joined together in this node.
   */
  BITSET eqclasses;

  /*
   * 'projected_segs' is the set of segments (attributes) that need to
   * be projected from this plan produced by this node in order to
   * satisfy the needs of upper level plans.  'projected_size' is the
   * number of bytes per record required by 'projected_segs'.
   * 'cardinality' is the estimated cardinality of the results produced
   * by plans at this node.
   */
  BITSET projected_segs;
  double cardinality;		/* Number of rows expected after scanning */
  double scan_rows;		/* Number of rows required for scanning */
  double total_rows;		/* Number of rows excluding search conditions */
  double group_rows;		/* Number of rows expected after grouping */
  double hit_prob;		/* Hit probability for NL join: B's hit_prob = NDV(B.key)/NDV(A.key); used like fanout in cost;
				 * for semi/anti, the share of outer rows the join emits,
				 * so the LIMIT estimate can tell how many outer rows to read for LIMIT rows */
  bool is_distinct;		/* true only on an info built by qo_prepare_distinct_info (): the node read once
				 * with the duplicates removed, so a join over it is an ordinary join */

  /*
   * One plan for each equivalence class, in each case the best we have
   * seen so far.  This vector is NULL after a node is detached.
   */
  QO_PLANVEC *planvec;

  int projected_size;

  /*
   * The last join level.
   */
  int join_unit;

  /*
   * `detached' is true iff the node has been detached; we can no
   * longer just use the value of `plans' as the indicator because
   * dependent derived tables can give rise to join graphs that couple
   * nodes together without creating an equivalence class, and thus
   * without the need to populate the `plans' vector.
   */
  int detached;
};

struct qo_planner
{
  /*
   * The struct that encapsulates the information involved in searching
   * for an optimal query plan.
   */

  /*
   * The environment that supplies the various nodes, edges, segments, etc.
   */
  QO_ENV *env;

  /*
   * The relations being considered in this join; there are N of them.
   */
  QO_NODE *node;

  /*
   * The join terms (e.g., employee.dno = dept.dno); there are T of
   * them, E of which are actual edges in the join graph.  node_mask is
   * a bit mask used to mask out non-node terms from node bitsets.
   * M is simply 2^N, and is the size of the join_info vector that will
   * be allocated.
   */
  QO_TERM *term;
  unsigned int N;
  unsigned int E, M, T;
  unsigned long node_mask;

  /*
   * The path segments involved in the various join terms, and the
   * equivalence classes implied by those joins (e.g., if we have join
   * terms c1 = c2 and c2 = c3, (c1,c2,c3) is an equivalence class for
   * the purposes of determining sort orderings).
   */
  QO_SEGMENT *segment;

  QO_EQCLASS *eqclass;

  /*
   * The partitions (strong components) of the join graph.
   */
  QO_PARTITION *partition;

  /*
   * The last join level.
   */
  int join_unit;
  unsigned int S;
  unsigned int EQ;
  unsigned int P;

  /*
   * The (level-1 correlated) subqueries used in this query.
   */
  QO_SUBQUERY *subqueries;
  BITSET all_subqueries;
  unsigned int Q;

  /*
   * The final set of segments to be projected out of the top-level
   * plan produced by this planner.
   */
  BITSET final_segs;


  QO_INFO **node_info;
  QO_INFO **distinct_info;	/* per node: the plans that read it once with the duplicates removed, set for a
				   SEMI JOIN inner that may be joined the other way round.  Kept apart from
				   node_info because the two hold different numbers of rows; the join order
				   search takes it in place of node_info only where it puts the node ahead of
				   the side it depends on (qo_get_distinct_info_ahead ()) */
  QO_INFO **join_info;
  QO_INFO **cp_info;
  QO_INFO *best_info;

  QO_PLAN *worst_plan;
  QO_INFO *worst_info;

  /* alloced info list */
  QO_INFO *info_list;

  /*
   * true iff qo_planner_cleanup() needs to be called before freeing
   * this planner.  This is needed to help clean up after aborts, when
   * control flow takes an unexpected longjmp.
   */
  int cleanup_needed;

  /* Cached result of qo_can_apply_limit_card(env); set once in qo_alloc_planner */
  bool can_apply_limit_card;

  /* Cached result of qo_groupby_limit_groups(env): the groups a GROUP BY stops at, or 0 */
  double groupby_limit_groups;

  /* whether a scan of the statement may read its heap through a bitmap: 0 not asked yet, 1 yes, -1 no */
  int bitmap_heap_allowed;
  /* the index scan being made reads its heap through a bitmap (qo_generate_bitmap_heap_scan ()) */
  bool bitmap_heap_twin;
  /* the joins are examined over the plans of best_bitmap too (planner_visit_node ()) */
  bool bitmap_heap_pass;

  /* the share of its rows a scan in the ORDER BY order reads before the LIMIT (qo_orderby_limit_fraction ()), or 1 */
  double orderby_limit_fraction;

  /* the share of its rows an index scan that drives the query reads before a LIMIT without ORDER BY
   * (qo_unordered_limit_fraction ()), or 1 */
  double unordered_limit_fraction;

  /* the index scan being generated is charged for that share in a join (qo_generate_limit_drive_scan ()) */
  bool limit_drive_costing;

  /* a SORT-LIMIT plan is pricing its scan as one of LIMIT rows (qo_sort_cost ()): no share on top */
  bool sort_limit_costing;
};

/* the variable cost of a plan read whole: an index scan charged for the share of its rows it reads before the LIMIT
 * (limit_scan_fraction) is read whole by a nested loop inner, a hash or merge join input and a sort input */
#define QO_PLAN_VARIABLE_CPU_COST_WHOLE(plan) \
  ((plan)->limit_scan_fraction < 1.0 ? (plan)->limit_whole_cpu_cost : (plan)->variable_cpu_cost)
#define QO_PLAN_VARIABLE_IO_COST_WHOLE(plan) \
  ((plan)->limit_scan_fraction < 1.0 ? (plan)->limit_whole_io_cost : (plan)->variable_io_cost)

extern QO_PLAN *qo_planner_search (QO_ENV * env, bool try_merged_partitions);
extern void qo_planner_free (QO_PLANNER *);
extern void qo_planner_discard_candidate (QO_PLAN * plan, QO_PLANNER * planner);
extern void qo_plans_stats (FILE *);
extern void qo_info_stats (FILE *);

extern bool qo_is_seq_scan (QO_PLAN *);
extern bool qo_is_func_index_cover_routed (QO_PLAN * plan);
extern void qo_plan_mark_bitmap_heap (QO_PLAN * planp);
extern bool qo_is_iscan (QO_PLAN *);
extern bool qo_is_iscan_from_groupby (QO_PLAN *);
extern bool qo_is_iscan_from_orderby (QO_PLAN *);
extern bool qo_is_iscan_from_analytic (QO_PLAN *);
extern bool qo_is_interesting_order_scan (QO_PLAN *);
extern bool qo_is_all_unique_index_columns_are_equi_terms (QO_PLAN * plan);
extern bool qo_has_sort_limit_subplan (QO_PLAN * plan);
extern int qo_has_like_recompile_candidate (QO_PLAN * plan, void *arg);
extern PT_NODE *qo_plan_compute_iscan_sort_list (QO_PLAN * root, PT_NODE * group_by, bool * is_index_w_prefix,
						 bool for_min_max_optimize);

extern PRED_CLASS qo_classify (PT_NODE * node);
/* the value of a predicate operand -- a constant, a host variable, or a cast of a constant to the type of the column
 * it is compared with -- for the selectivity estimates; shared with the bind-value plan watch (histogram_cl.cpp) */
extern DB_VALUE *qo_operand_value (PARSER_CONTEXT * parser, PT_NODE * node, PT_NODE * column, DB_VALUE * buf);
extern bool qo_is_hashable_expr (PARSER_CONTEXT * parser, PT_NODE * expr);

extern QO_PLAN_PARALLEL_OPT_USE qo_check_hjoin_for_parallel_opt (QO_PLAN * plan);
extern PT_NODE *qo_check_method_call_parallel_eligibility (PARSER_CONTEXT * parser, PT_NODE * tree, void *arg,
							   int *continue_walk);

extern PT_JOIN_TYPE qo_plan_semi_anti_join_type (QO_PLAN * plan);
extern bool qo_nl_inner_memoize_is_useless (QO_PLAN * outer, QO_PLAN * inner, BITSET * key_segs);
extern void qo_collect_inner_scan_terms (QO_PLAN * plan, BITSET * terms);
extern bool qo_nl_inner_partitions_walk_per_row (QO_NODE * node);
extern bool qo_nl_inner_prunes_per_row (QO_NODE * node, BITSET * outer_nodes, BITSET * terms);
extern bool qo_index_holds_all_rows (QO_ENV * env, QO_INDEX_ENTRY * index_entryp);
extern bool qo_index_forbids_key_filter (QO_ENV * env, QO_NODE * node, QO_INDEX_ENTRY * index_entryp);

/* selectivity of one between-range operator straight from the column histogram, with no
 * QO_ENV around it. Shared with the bind-value plan watch (histogram_cl.cpp), which prices the
 * same range terms outside the optimizer and must not drift from what the optimizer charged. */
extern bool qo_between_range_histogram_selectivity (PT_NODE * lhs, PT_OP_TYPE op_type, DB_VALUE * arg1_val,
						    DB_VALUE * arg2_val, double *out_sel);

/* fold the shape of a plan (types, join order and methods, scans and their indexes; no costs)
 * into a running signature: equal for two compiles that chose the same plan */
extern UINT64 qo_plan_signature (QO_PLAN * plan, UINT64 sig);

#endif /* _QUERY_PLANNER_H_ */
