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
 * query_planner.c - Plan descriptors
 */

#ident "$Id$"

#include "config.h"

#include "query_planner.h"

#include <assert.h>
#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

#if !defined(WINDOWS)
#include <values.h>
#endif /* !WINDOWS */

#include "dbtype.h"
#include "domain_rules.h"	/* domain_hashable_resolve (), domain_key_value_domain () */
#include "environment_variable.h"
#include "histogram_cl.hpp"
#include "intl_support.h"
#include "json_builder.h"
#include "jsp_cl.h"		/* jsp_is_sp_parallel_eligible () */
#include "memory_hash.h"	/* MHT_HLS_ENTRY for hash-join spill cost */
#include "misc_string.h"
#include "network_interface_cl.h"
#include "object_domain.h"	/* tp_value_compare (), to tell an empty range from an out-of-range one */
#include "object_primitive.h"
#include "optimizer.h"
#include "parser.h"
#include "parser_message.h"
#include "query_graph.h"
#include "regu_var.hpp"
#include "schema_manager.h"
#include "set_object.h"
#include "storage_common.h"
#include "system_parameter.h"
#include "xasl_analytic.hpp"
#include "xasl_generation.h"

#define TEST_DUMP_PLAN_SCAN_COST 0
#define TEST_DUMP_PLAN_SORT_COST 0
#define TEST_DUMP_PLAN_JOIN_COST 0
#define TEST_DUMP_PLAN_FOLLOW_COST 0

#define TEST_HASH_JOIN_FORCE_ENABLE 0

#define INDENT_INCR		4
#define INDENT_FMT		"%*c"
#define TITLE_WIDTH		7
#define TITLE_FMT		"%-" __STR(TITLE_WIDTH) "s"
#define INDENTED_TITLE_FMT	INDENT_FMT TITLE_FMT

#define __STR(n)		__VAL(n)
#define __VAL(n)		#n
#define SORT_SPEC_FMT(spec) \
  "%d %s %s", (spec)->pos_descr.pos_no + 1, \
  ((spec)->s_order == S_ASC ? "asc" : "desc"), \
  ((spec)->s_nulls == S_NULLS_FIRST ? "nulls first" : "nulls last")

#define VALID_INNER(plan)	(plan->well_rooted || \
				 (plan->plan_type == QO_PLANTYPE_SORT))

#define TEMP_SETUP_COST 5.0
/* Unit prices of the cost model, read from the cost_* system parameters (PRM_ID_COST_*,
 * CBRD-27126). One unit is one sequential page read (cost_seq_page, the anchor, 1.0); the
 * other prices are ratios to it, as in PostgreSQL's seq_page_cost / random_page_cost /
 * cpu_tuple_cost. They are PRM_FOR_CLIENT because the optimizer runs client-side, and every
 * default reproduces the literal this file used to hard-code bit for bit, so an untouched
 * configuration prices each plan exactly as before.
 *
 * Read at every use, not cached: on the client prm_get_*_value () is an inlined array index,
 * which is how qo_sort_cost (), qo_follow_cost () and qo_hjoin_cost () already read
 * PRM_ID_SR_NBUFFERS, PRM_ID_PB_NBUFFERS and PRM_ID_MAX_HASH_LIST_SCAN_SIZE; a file-static
 * cache would add mutable global state for a saving nobody has measured. Conversion to
 * double happens here, once, so no cost expression mixes float and double. */
#define QO_COST_SEQ_PAGE ((double) prm_get_float_value (PRM_ID_COST_SEQ_PAGE))
#define QO_COST_RANDOM_PAGE ((double) prm_get_float_value (PRM_ID_COST_RANDOM_PAGE))
/* Per-tuple CPU price, from the integer reciprocal cost_cpu_tuples_per_page (default 400):
 * the historical literal 0.0025 has no exact float, and IEEE division of two exact values
 * is correctly rounded, so 1.0 / 400 is that double bit for bit -- a float parameter would
 * have moved every CPU term by 2e-8 and flipped .5 roundings in plan dumps. Costs in this
 * model are integer multiples of this price, so exact ties are common, not rare. */
#define QO_CPU_WEIGHT (1.0 / (double) prm_get_integer_value (PRM_ID_COST_CPU_TUPLES_PER_PAGE))
/* Per-OID heap-access CPU penalty for NON-covering index scans (covering scans: 0), in tuple
 * units (the use site multiplies by QO_CPU_WEIGHT): cost_heap_fetch_per_oid.
 * Lowered 20 -> 5 to favor index scan when low/stale leading-column NDV inflates sel via 1/pkeys[0]. TODO: per-index clustering factor.
 * Until that factor exists this value also stands in for the missing correlation, so a tuned
 * value absorbs both roles. */
#define ISCAN_OID_ACCESS_OVERHEAD (prm_get_integer_value (PRM_ID_COST_HEAP_FETCH_PER_OID))
/* Per-extra-row iscan heap-fetch cost: charges (heap_rows - 1) * ratio, so a single-row
 * (fanout=1 / unique / pk) probe adds ZERO and keeps exactly the original cost (blast-radius
 * safe). Added to object_IO on top of the existing page-based cost, so a high-fanout inner
 * index scan of a nested loop is no longer priced like a single-row probe. */
/* Per page-boundary step of a root-to-leaf b+tree descent: pgbuf_fix + header/slot parsing on
 * an already buffer-resident page (the read itself is charged once, in fixed_io_cost). A
 * calibration value, not a derived one -- chosen so that on the JOB/TPC-H validation set a
 * multi-million-probe nested loop keeps a nonzero per-probe charge after the repeated-probe
 * saturation, without overturning genuinely cheap unique-key probes. Revisit together with
 * ISCAN_OID_ACCESS_OVERHEAD if either is recalibrated. */
#define BTREE_DESCENT_PAGE_OVERHEAD 50
/* CPU of a bitmap heap scan's steps in tuple units, the unit a row of a sequential scan costs 1 of (the use site
 * multiplies by QO_CPU_WEIGHT): a row recorded in the index step, a row written to and read from the temp records
 * when the workers' tables are full, a page (its entry merged and put in order, its fix), a row looked up on the
 * page held. Measured on a release build as instructions of the server a row or a page, against the 1,328 a row of
 * a parallel sequential scan of the same table takes (TPC-H SF10 lineitem by l_partkey, 12,038 to 5,996,296 rows on
 * 11,936 to 716,271 pages; CBRD-28032). The start is what a serial scan of one row takes more than its lookup in
 * key order (450 thousand instructions). */
#define BITMAP_HEAP_MARK_OVERHEAD 0.24
#define BITMAP_HEAP_RECORD_OVERHEAD 0.12
#define BITMAP_HEAP_PAGE_OVERHEAD 1.39
#define BITMAP_HEAP_LOOKUP_OVERHEAD 1.92
/* a worker's table and temp files, made once a scan */
#define BITMAP_HEAP_START_OVERHEAD 340.0
/* the heap's sectors, listed and put in file order once a scan: what 200 runs of a 2,000-row range take more on a
 * heap of 38 thousand pages than on one of 9.5 thousand (0.3 million instructions a run, 446 sectors) */
#define BITMAP_HEAP_SECTOR_OVERHEAD 0.5
/* Switching the index scan of a nested-loop inner walked per outer row to another partition
 * (scan_switch_index_partition ()), as a share of the B+tree descent that follows it: about a quarter on the
 * release build (CBRD-27866) */
#define PARTITION_SWITCH_DESCENT_RATIO 0.25
#define MJ_CPU_OVERHEAD_FACTOR 20
#define HJ_BUILD_CPU_OVERHEAD_FACTOR 40
#define HJ_PROBE_CPU_OVERHEAD_FACTOR 20
/* Fixed set-up cost of one hash join (hash table allocation, partition bookkeeping), in the
 * same unit as the per-row terms above.  Calibrated on the release build against a
 * buffer-resident 10,000-row table (cbrd_25060 data): a hash join of 1,000 x 1,000 rows took
 * 3 ms of which ~0.6 ms was not explained by the two scans and the per-row build/probe
 * work, and one unit of this model is ~6 us (a pk probe = 0.29 units = 2.1 us, a hash
 * build+probe row pair = 0.15 units = 0.95 us), so the set-up is ~100 units.
 *
 * The previous value, 1500 ("~1500 cost observed for NL with ~3000 rows, preventing hash
 * join selection for small inputs"), was a policy offset rather than a cost: it made a
 * hash join look like 15,000 extra probe-rows.  It was harmless while a nested-loop probe
 * was priced at ~0.5 per row, but once the repeated-probe saturation priced the probe at
 * its real ~0.29 the offset alone decided 10,000-row joins for nested loop: cbrd_25060
 * NL 3040 vs hash 3298 with the offset, 1796 without, measured 32 ms vs 13 ms.
 *
 * The value is NOT the measured 100: on JOB the offset also stands in for the risk that a
 * nested loop's probe count is under-estimated (1a: NL estimated 23,032, hash chain 22,415
 * at 100 -- hash ran 303 ms against NL's 14 ms; 15d +18%), so a margin over the set-up
 * cost is kept.  800 is the largest value that still lets the measured 10,000-row join pick
 * hash (hash 1796 + C < NL 3040 needs C < 1244) while 1a's two hash joins stay above its
 * nested loop (22,415 + 2 * (C - 100) > 23,032 needs C > 408).  Re-measure JOB when either
 * bound moves. */
#define HJ_MEM_ALLOC_CONSTANT 800
/* Per-row CPU of splitting both inputs into partition files when the hash join partitions:
 * each row is read, hashed and copied once. Measured on the release build as the extra time of
 * a partitioned over an in-memory join of the same probe, 0.12 to 0.2 us per row: ~10 at the
 * scale of the two factors above (a build+probe row pair, 40 + 20, is 0.95 us). Replaces the former
 * HJ_FILE_IO_WEIGHT (0.5 page per input row), which charged rows at a page price. */
#define HJ_SPLIT_CPU_OVERHEAD_FACTOR 10
#define HJ_PARTITION_FILL_FACTOR 0.8	/* the costed join partitions once the build entries exceed
					   mem_limit * fill-factor, not the raw mem_limit */
#define HJ_HASH_ENTRY_POS_SIZE 12	/* sizeof (QFILE_TUPLE_SIMPLE_POS): the per-entry tuple-position size
					   added to sizeof (MHT_HLS_ENTRY) for the spill threshold. The struct is
					   SERVER/SA-only (query_hash_scan.h) so it cannot be sizeof'd in the
					   client-side optimizer; a static_assert there guards against drift. */
#define ISCAN_IO_HIT_RATIO 0.5
/* Pages assumed cachable: the repeated-probe (Mackert-Lohman) correction in qo_iscan_cost () and
 * qo_nljoin_cost (), the pointer-follow fetches in qo_follow_cost () and the hash-join partition
 * files in qo_hjoin_cost () all read through the same page buffer. The larger of
 * cost_effective_cache_pages (default 32768 = the data_buffer_pages default, 512M / 16K) and the
 * server's data_buffer_pages, which carries PRM_FORCE_SERVER so the client-side optimizer receives
 * it at connect (CBRD-27474). The parameter is a floor the buffer size cannot lower: with its
 * default, buffers up to 512MB keep the previous costs. */
#define QO_EFFECTIVE_CACHE_PAGES \
  MAX ((double) prm_get_integer_value (PRM_ID_COST_EFFECTIVE_CACHE_PAGES), \
       (double) prm_get_integer_value (PRM_ID_PB_NBUFFERS))
/* Divisor applied to the variable cost of the work the executor runs in parallel: a nested-loop
 * chain whose driving scan is split among workers, a parallel hash join's build/probe, a parallel
 * input scan of a hash join (qo_parallel_cost_divisor ()). Deliberately a constant, not the degree: the
 * degree the optimizer could predict is not what runs -- a scan may still be run serially
 * (system operation, worker shortage) -- so the realized speed-up lies anywhere between 1x and
 * the degree; 2 is the geometric middle of 1x..4x, wrong by at most 2x either way. */
#define QO_PARALLEL_COST_DIVISOR 2.0
/* Rows a heap scan must be estimated to return to drive a parallel nested-loop chain (CBRD-28121): the
 * workers share the chain by the rows the scan returns, each row's joins running whole in the worker that
 * read it, and a few rows -- which also tend to sit together on one or a few pages -- leave the chain in
 * one worker whatever the size of the table. */
#define QO_PARALLEL_DRIVE_MIN_ROWS 256.0
/* qo_query_serial_level (): what the executor runs serially in a query block whatever the plan */
enum
{
  QO_SERIAL_NONE = 0,		/* nothing: scans, nested-loop blocks and hash joins may run in parallel */
  QO_SERIAL_SCANS = 1,		/* the scans, so the nested-loop blocks they drive; a hash join decides itself */
  QO_SERIAL_ALL = 2		/* everything */
};
#define SORT_MERGE_FAN_IN 4.0	/* the executor merges at most SORT_MAX_HALF_FILES (4) runs per pass
				   (external_sort.c); that file is server-only, so the value cannot be
				   included here -- keep in sync manually. */
#define SSCAN_DEFAULT_CARD 50
/* The rows a LIMIT whose value the compilation does not see is assumed to stop at. Paging, the common use of a
 * host-variable LIMIT, takes 10 to 100 rows a page (CBRD-28454). A LIMIT priced by this guess is planned again under
 * its value at the first execution (qo_plan_priced_limit_guess ()), so a larger LIMIT is costed by its actual value. */
#define GUESSED_BIND_LIMIT_CARD 200

/* a subquery over several tables is left nested when building and joining the derived table it would be unnested into
 * costs more than this many times the subquery run for each outer row (CBRD-27929).  Calibrated on the release build
 * with inner tables of 200,000 rows: the join gets faster between 10 and 100 outer rows without an index on the
 * correlated column and between 20,000 and 50,000 with it, where the costs cross with 1.0 at about 78 and 12,000 outer
 * rows.  Below 0.78 the former is left nested at 100 outer rows, where the join is 5.4 times faster */
#define SEMI_ANTI_SUBQUERY_COST_RATIO 1.0

#define RBO_CHECK_COST 50
#define RBO_CHECK_RATIO 1.2

/* NL inner memoize decision (qo_nl_inner_memoize_is_useless) */
#define MEMOIZE_UNIQUE_KEY_RATIO 0.95	/* without a unique index, NDV >= 95% of the rows counts as near-unique */
#define MEMOIZE_MIN_HIT_RATIO 0.1	/* skip memoize when less than 10% of the inner calls are expected to hit */

/* Cost tie detection for the plan comparison steps: exact floating-point equality
 * virtually never fires after any nontrivial cost arithmetic, so ties fell through
 * to an ordering decided by the argument order instead of the tie-break rules. */
#define QO_COST_EQ(x, y) (fabs ((x) - (y)) <= 1e-6 * MAX (1.0, MAX (fabs (x), fabs (y))))

#define	qo_scan_walk	qo_generic_walk
#define	qo_worst_walk	qo_generic_walk

#define	qo_generic_free	NULL
#define	qo_sort_free	qo_generic_free
#define	qo_follow_free	qo_generic_free
#define	qo_worst_free	qo_generic_free

#define QO_INFO_INDEX(_M_offset, _bitset)  \
    (_M_offset + (unsigned int)(BITPATTERN(_bitset) & planner->node_mask))

#define QO_IS_LIMIT_NODE(env, node) \
  (BITSET_MEMBER (QO_ENV_SORT_LIMIT_NODES ((env)), QO_NODE_IDX ((node))))

typedef enum
{ JOIN_RIGHT_ORDER, JOIN_OPPOSITE_ORDER } JOIN_ORDER_TRY;

struct ndv_info
{
  QO_ENV *env;
  double total_ndv;		/* product of the NDVs seen so far, never above max_ndv */
  double max_ndv;		/* the product saturates here: the caller takes no more than this */
  bool has_ndv;			/* true once a column with a known NDV is seen */
  bool has_unknown;		/* true once a column without a known NDV is seen */
  BITSET seg_bitset;
};
typedef struct ndv_info NDV_INFO;

typedef int (*QO_WALK_FUNCTION) (QO_PLAN *, void *);

static int infos_allocated = 0;
static int infos_deallocated = 0;

static int qo_plans_allocated;
static int qo_plans_deallocated;
static int qo_plans_malloced;
static int qo_plans_demalloced;
static int qo_accumulating_plans;
static int qo_next_tmpfile;

static QO_PLAN *qo_plan_free_list;

static QO_PLAN *qo_scan_new (QO_INFO *, QO_NODE *, QO_SCANMETHOD);
static void qo_scan_free (QO_PLAN *);
static void qo_join_free (QO_PLAN *);

static void qo_scan_fprint (QO_PLAN *, FILE *, int);
static void qo_sort_fprint (QO_PLAN *, FILE *, int);
static void qo_join_fprint (QO_PLAN *, FILE *, int);
static void qo_hjoin_fprint (QO_PLAN *, FILE *, int);
static void qo_follow_fprint (QO_PLAN *, FILE *, int);
static void qo_worst_fprint (QO_PLAN *, FILE *, int);

static void qo_scan_info (QO_PLAN *, FILE *, int);
/* how a parent join wants a child printed (CBRD-27474): a parallel nested-loop block is shown once,
 * at its top nested loop, so the joins and the driving scan inside it are not marked again */
typedef enum
{
  QO_PARALLEL_MARK_NONE,	/* the child decides for itself */
  QO_PARALLEL_MARK_SCAN,	/* a scan read in parallel outside a nested-loop block: a hash join input or a driving scan */
  QO_PARALLEL_MARK_IN_BLOCK	/* inside a parallel nested-loop block: not marked */
} QO_PARALLEL_MARK;

static void qo_scan_info_internal (QO_PLAN *, FILE *, int, bool);
static void qo_join_info_internal (QO_PLAN *, FILE *, int, bool);
static void qo_plan_lite_print_child (QO_PLAN *, QO_PLAN *, FILE *, int);
static void qo_sort_info (QO_PLAN *, FILE *, int);
static void qo_join_info (QO_PLAN *, FILE *, int);
static void qo_follow_info (QO_PLAN *, FILE *, int);
static void qo_worst_info (QO_PLAN *, FILE *, int);

void qo_plan_lite_print (QO_PLAN *, FILE *, int);
static void qo_plan_del_ref_func (QO_PLAN * plan, void *ignore);

static void qo_generic_walk (QO_PLAN *, void (*)(QO_PLAN *, void *), void *, void (*)(QO_PLAN *, void *), void *);
static void qo_plan_print_sort_spec_helper (PT_NODE *, bool, FILE *, int);
static void qo_plan_print_sort_spec (QO_PLAN *, FILE *, int);
static void qo_plan_print_costs (QO_PLAN *, FILE *, int, bool);
static void qo_plan_print_projected_segs (QO_PLAN *, FILE *, int);
static void qo_plan_print_sarged_terms (QO_PLAN *, FILE *, int);
static void qo_plan_print_outer_join_terms (QO_PLAN *, FILE *, int);
static void qo_plan_print_subqueries (QO_PLAN *, FILE *, int);
static void qo_plan_print_analytic_eval (QO_PLAN *, FILE *, int);
static void qo_sort_walk (QO_PLAN *, void (*)(QO_PLAN *, void *), void *, void (*)(QO_PLAN *, void *), void *);
static void qo_join_walk (QO_PLAN *, void (*)(QO_PLAN *, void *), void *, void (*)(QO_PLAN *, void *), void *);
static void qo_follow_walk (QO_PLAN *, void (*)(QO_PLAN *, void *), void *, void (*)(QO_PLAN *, void *), void *);

static void qo_plan_compute_cost (QO_PLAN *);
static void qo_plan_compute_subquery_cost (PT_NODE *, double *, double *);
static double qo_plan_compute_derived_join_cost (double outer_cardinality, double derived_cardinality,
						 int projected_size);
static bool qo_get_query_cost (PARSER_CONTEXT * parser, PT_NODE * select_node, double *cost, double *cardinality,
			       int *projected_size);
static bool qo_term_is_evaluated_before (QO_TERM * term1, QO_TERM * term2);
static double qo_plan_subquery_eval_rows (QO_PLAN * plan, int subq_idx);
static void qo_sscan_cost (QO_PLAN *);
static void qo_iscan_cost (QO_PLAN *);
static void qo_plan_uncover_cost (QO_PLAN * plan, bool nl_outer, double *io, double *cpu);
static double qo_plan_list_input_cost (QO_PLAN * plan);
static void qo_sort_cost (QO_PLAN *);
static void qo_mjoin_cost (QO_PLAN *);
static double qo_sort_io_cost (double objects, double pages);
static double qo_mjoin_input_sort_io_cost (QO_PLAN * sortp);
static void qo_nljoin_cost (QO_PLAN *);
static void qo_hjoin_cost (QO_PLAN *);
static double qo_groupby_limit_groups (QO_ENV * env);
static bool qo_is_groupby_limit_term (PT_NODE * term);
static QO_PLAN *qo_groupby_skip_driving_scan (QO_PLAN * plan);
static bool qo_plan_is_groupby_skip_candidate (QO_PLAN * plan);
static bool qo_plan_is_groupby_limit_join (QO_PLAN * plan, double *rows_per_group);
static double qo_mackert_lohman_pages (double T, double N);
static void qo_follow_cost (QO_PLAN *);
static void qo_worst_cost (QO_PLAN *);
static void qo_zero_cost (QO_PLAN *);

static bool qo_node_is_multi_class (QO_NODE * node);
static bool qo_nl_inner_scans_per_class (QO_PLAN * inner);
static bool qo_nl_inner_reruns_outer (QO_PLAN * inner);
static QO_PLAN *qo_outer_join_wrap_inner_scan (QO_PLAN * inner);
static double qo_seg_ndv (QO_SEGMENT * seg);
static bool qo_seg_has_unique_index (QO_SEGMENT * seg);
static double qo_node_filtered_rows (QO_NODE * node);
static QO_SEGMENT *qo_term_seg_of_node (QO_TERM * term, QO_NODE * node, QO_SEGMENT ** other);
static bool qo_node_matches_at_most_once (QO_ENV * env, QO_NODE * node, BITSET * from);
static double qo_node_rows_in_join (QO_ENV * env, QO_NODE * node, BITSET * outer_nodes, double calls);
static void qo_estimate_ngroups (QO_PLAN *, SORT_TYPE);
static double qo_get_group_ndv (QO_PLAN *, SORT_TYPE, double);
static double qo_estimate_ndv (double N, double p, double n);

static QO_PLAN *qo_top_plan_new (QO_PLAN *);

static double log3 (double);

static void qo_init_planvec (QO_PLANVEC *);
static void qo_uninit_planvec (QO_PLANVEC *);
static QO_PLAN_COMPARE_RESULT qo_check_planvec (QO_PLANVEC *, QO_PLAN *);
static QO_PLAN_COMPARE_RESULT qo_cmp_planvec (QO_PLANVEC *, QO_PLAN *);
static QO_PLAN *qo_find_best_plan_on_planvec (QO_PLANVEC *, double);

static void qo_info_nodes_init (QO_ENV *);
static QO_INFO *qo_alloc_info (QO_PLANNER *, BITSET *, BITSET *, BITSET *, double, double);
static void qo_free_info (QO_INFO *);
static void qo_detach_info (QO_INFO *);
static void qo_dump_planvec (QO_PLANVEC *, FILE *, int);
static void qo_dump_info (QO_INFO *, FILE *);
static void qo_dump_planner_info (QO_PLANNER *, QO_PARTITION *, FILE *);

static bool qo_get_term_hit_prob (QO_TERM * term, QO_INFO * head_info, QO_INFO * tail_info, QO_ENV * env,
				  double *out_head_factor, double *out_tail_factor);
static void planner_visit_node (QO_PLANNER *, QO_PARTITION *, PT_HINT_ENUM, QO_NODE *, QO_NODE *, BITSET *, BITSET *,
				BITSET *, BITSET *, BITSET *, BITSET *, BITSET *, int);
static double planner_index_probe_cost (QO_PLANNER *, QO_NODE *, BITSET *, double);
static QO_NODE *planner_next_joined_node (QO_PLANNER *, BITSET *, BITSET *, double *);
static double planner_node_join_cost (QO_PLANNER *, QO_NODE *);
static double planner_node_scan_join_cost (QO_PLANNER *, QO_NODE *, double);
static double planner_nodeset_join_cost (QO_PLANNER *, QO_INFO *, BITSET *);
static void planner_permutate (QO_PLANNER *, QO_PARTITION *, PT_HINT_ENUM, QO_NODE *, BITSET *, BITSET *, BITSET *,
			       BITSET *, BITSET *, BITSET *, BITSET *, int, int *);

static QO_PLAN *qo_find_best_nljoin_inner_plan_on_info (QO_PLAN *, QO_INFO *, JOIN_TYPE, int);
static QO_PLAN *qo_distinct_new (QO_PLAN *, QO_INFO *, QO_EQCLASS *);
static void qo_prepare_distinct_info (QO_PLANNER *);
static QO_INFO *qo_get_distinct_info_ahead (QO_PLANNER *, QO_NODE *, BITSET *);
static QO_PLAN *qo_find_best_plan_on_info (QO_INFO *, QO_EQCLASS *, double);
static bool qo_check_new_best_plan_on_info (QO_INFO *, QO_PLAN *);
static int qo_check_plan_on_info (QO_INFO *, QO_PLAN *);
static PT_HINT_ENUM qo_join_hint_common_to_nodes (QO_INFO *);
static bool qo_lenient_join_hint (QO_ENV *);
static bool qo_node_idx_join_possible (QO_NODE *);
static int qo_examine_idx_join (QO_INFO *, JOIN_TYPE, QO_INFO *, QO_INFO *, BITSET *, BITSET *, BITSET *, BITSET *,
				int *);
static int qo_examine_nl_join (QO_INFO *, JOIN_TYPE, QO_INFO *, QO_INFO *, BITSET *, BITSET *, BITSET *, BITSET *,
			       BITSET *, int, int, BITSET *);
static int qo_examine_merge_join (QO_INFO *, JOIN_TYPE, QO_INFO *, QO_INFO *, BITSET *, BITSET *, BITSET *, BITSET *,
				  BITSET *, int);
static int qo_examine_hash_join (QO_INFO *, JOIN_TYPE, QO_INFO *, QO_INFO *, BITSET *, BITSET *, BITSET *, BITSET *,
				 BITSET *, int);
static bool qo_can_hash_terms (QO_ENV * env, BITSET * terms);
static PT_NODE *qo_check_collection_type (PARSER_CONTEXT * parser, PT_NODE * tree, void *arg, int *continue_walk);
static int qo_examine_correlated_index (QO_INFO *, JOIN_TYPE, QO_INFO *, QO_INFO *, BITSET *, BITSET *, BITSET *,
					int *);
static int qo_examine_follow (QO_INFO *, QO_TERM *, QO_INFO *, BITSET *, BITSET *);
static void qo_compute_projected_segs (QO_PLANNER *, BITSET *, BITSET *, BITSET *);
static int qo_compute_projected_size (QO_PLANNER *, BITSET *);


static QO_PLANNER *qo_alloc_planner (QO_ENV *);
static void qo_clean_planner (QO_PLANNER *);
static QO_INFO *qo_search_partition_join (QO_PLANNER *, QO_PARTITION *, BITSET *);
static QO_PLAN *qo_search_partition (QO_PLANNER *, QO_PARTITION *, QO_EQCLASS *, BITSET *);
static QO_PLAN *qo_search_planner (QO_PLANNER *);
static void sort_partitions (QO_PLANNER *);
static QO_PLAN *qo_combine_partitions (QO_PLANNER *, BITSET *);
static int qo_generate_join_index_scan (QO_INFO *, JOIN_TYPE, QO_PLAN *, QO_INFO *, QO_NODE *, QO_NODE_INDEX_ENTRY *,
					BITSET *, BITSET *, BITSET *, BITSET *, int *);
static void qo_generate_seq_scan (QO_INFO *, QO_NODE *);
static bool qo_node_using_index_forced (QO_NODE *);
static int qo_generate_index_scan (QO_INFO *, QO_NODE *, QO_NODE_INDEX_ENTRY *, int, int);
static int qo_index_terms_first_col (QO_ENV * env, QO_INDEX_ENTRY * index_entry, BITSET * terms);
static bool qo_terms_may_wait (QO_ENV * env, BITSET * terms);
static int qo_iss_join_start_col (QO_ENV * env, QO_INDEX_ENTRY * index_entry, BITSET * indexable_terms);
static double qo_scan_key_list_len (QO_PLAN * plan, bool * known);
static bool qo_iss_auto_allowed (QO_PLAN * plan);
static bool qo_iss_groups_are_large (QO_NODE * node, QO_ATTR_CUM_STATS * stats, int ncols, double list_len);
static int qo_index_seg_terms (QO_INDEX_ENTRY * index_entry, int start_column, BITSET * seg_terms);
static int qo_generate_loose_index_scan (QO_INFO *, QO_NODE *, QO_NODE_INDEX_ENTRY *);
static int qo_generate_sort_limit_plan (QO_ENV *, QO_INFO *, QO_PLAN *);
static void qo_plan_add_to_free_list (QO_PLAN *, void *ignore);
static void qo_plans_teardown (QO_ENV * env);
static void qo_plans_init (QO_ENV * env);
static void qo_plan_walk (QO_PLAN *, void (*)(QO_PLAN *, void *), void *, void (*)(QO_PLAN *, void *), void *);
static QO_PLAN *qo_plan_finalize (QO_PLAN *);
static QO_PLAN *qo_plan_order_by (QO_PLAN *, QO_EQCLASS *);
static QO_PLAN_COMPARE_RESULT qo_plan_cmp_prefer_covering_index (QO_PLAN *, QO_PLAN *);
static void qo_plan_fprint (QO_PLAN *, FILE *, int, const char *);
static void qo_plan_fprint_internal (QO_PLAN *, FILE *, int, const char *, QO_PARALLEL_MARK);
static bool qo_plan_runs_parallel (QO_PLAN * plan);
static QO_PARALLEL_MARK qo_plan_child_parallel_mark (QO_PLAN * parent, QO_PLAN * child);
static double qo_parallel_cost_divisor (QO_PLAN * join);
static double qo_join_input_factor (QO_PLAN * input, double divisor);
static QO_PLAN_COMPARE_RESULT qo_plan_cmp (QO_PLAN *, QO_PLAN *);
static QO_PLAN_COMPARE_RESULT qo_plan_cmp_parallel_drive (QO_PLAN *, QO_PLAN *, QO_PLAN_COMPARE_RESULT);
static QO_PLAN *qo_find_best_parallel_driving_plan_on_info (QO_INFO *);
static QO_PLAN_COMPARE_RESULT qo_plan_cmp_list_input (QO_PLAN *, QO_PLAN *, QO_PLAN_COMPARE_RESULT);
static QO_PLAN *qo_find_best_list_input_on_info (QO_INFO * info, QO_EQCLASS * order);
static bool qo_plan_drives_groupby_skip_only (QO_PLAN * plan);
static QO_PLAN *qo_find_groupby_skip_outer_on_info (QO_INFO * info);
static bool qo_plan_drives_limit_only (QO_PLAN * plan);
static int qo_check_limit_drive_plan_on_info (QO_INFO * info, QO_PLAN * plan);
static void qo_generate_limit_drive_scan (QO_INFO * infop, QO_NODE * nodep, QO_NODE_INDEX_ENTRY * ni_entryp,
					  BITSET * range_terms);
static QO_PLAN_COMPARE_RESULT qo_plan_iscan_terms_cmp (QO_PLAN * a, QO_PLAN * b);
static QO_PLAN_COMPARE_RESULT qo_index_covering_plans_cmp (QO_PLAN *, QO_PLAN *);
static QO_PLAN_COMPARE_RESULT qo_order_by_skip_plans_cmp (QO_PLAN *, QO_PLAN *);
static QO_PLAN_COMPARE_RESULT qo_group_by_skip_plans_cmp (QO_PLAN *, QO_PLAN *);
static QO_PLAN_COMPARE_RESULT qo_multi_range_opt_plans_cmp (QO_PLAN *, QO_PLAN *);
static void qo_plan_free (QO_PLAN *);
static QO_PLAN *qo_plan_malloc (QO_ENV *);
static const char *qo_term_string (QO_TERM *, char *buf);
static QO_PLAN *qo_worst_new (QO_ENV *);
static QO_PLAN *qo_cp_new (QO_INFO *, QO_PLAN *, QO_PLAN *, BITSET *, BITSET *);
static QO_PLAN *qo_follow_new (QO_INFO *, QO_PLAN *, QO_TERM *, BITSET *, BITSET *);
static QO_PLAN *qo_join_new (QO_INFO *, JOIN_TYPE, QO_JOINMETHOD, QO_PLAN *, QO_PLAN *, BITSET *, BITSET *, BITSET *,
			     BITSET *, BITSET *, BITSET *);
static QO_PLAN *qo_sort_new (QO_PLAN *, QO_EQCLASS *, SORT_TYPE);
static QO_PLAN *qo_seq_scan_new (QO_INFO *, QO_NODE *);
static QO_PLAN *qo_index_scan_new (QO_INFO *, QO_NODE *, QO_NODE_INDEX_ENTRY *, QO_SCANMETHOD, BITSET *, BITSET *);
static int qo_has_is_not_null_term (QO_NODE * node);

static bool qo_validate_index_term_notnull (QO_ENV * env, QO_INDEX_ENTRY * index_entryp, int seg_idx);
static bool qo_validate_index_attr_notnull (QO_ENV * env, QO_INDEX_ENTRY * index_entryp, PT_NODE * col);
static int qo_validate_index_for_sort (QO_ENV * env, QO_NODE_INDEX_ENTRY * ni_entryp, SORT_TYPE sort_type);
static bool qo_index_covers_analytic_sort (QO_ENV * env, QO_NODE * node, QO_NODE_INDEX_ENTRY * ni_entryp, bool any);
static PT_NODE *qo_index_covers_analytic_sort_pre (PARSER_CONTEXT * parser, PT_NODE * tree, void *arg,
						   int *continue_walk);
static double qo_analytic_sort_cost (QO_PLAN * plan);
static QO_PLAN *qo_plan_top_scan (QO_PLAN * plan);
static double qo_limit_rows (QO_ENV * env);
static void qo_price_limit_guess (QO_ENV * env);
static double qo_limit_fraction (QO_ENV * env);
static double qo_orderby_limit_fraction (QO_ENV * env);
static double qo_unordered_limit_fraction (QO_ENV * env, bool can_apply_limit_card);
static QO_NODE *qo_term_join_node (QO_ENV * env, QO_TERM * term);
static bool qo_orderby_limit_join_factor (QO_ENV * env, QO_NODE * node, double *factor);
static bool qo_scan_has_join_term (QO_PLAN * plan);
static double qo_scan_limit_fraction (QO_PLAN * plan);
static bool qo_index_keeps_asc_key_order (QO_ENV * env, QO_NODE * node, QO_INDEX_ENTRY * index_entryp);
static bool qo_key_seg_is_asc_column (QO_ENV * env, TP_DOMAIN * col_type, int seg_idx);
static int qo_iscan_sort_segs (QO_PLAN * plan, int *seg_idxs, int max);
static QO_EQCLASS *qo_iscan_order (QO_PLAN * plan);
static bool qo_full_iscan_keeps_rows (QO_ENV * env, QO_NODE * node, QO_NODE_INDEX_ENTRY * ni_entryp);
static bool qo_is_full_iscan_candidate (QO_ENV * env, QO_NODE * node, QO_NODE_INDEX_ENTRY * ni_entryp);
static bool qo_mjoin_input_sorted (QO_PLAN * input, QO_EQCLASS * order, BITSET * join_terms, bool * sort_uncharged,
				   int *term_order, int *term_cnt);
static bool qo_mjoin_terms_are_names (QO_ENV * env, BITSET * join_terms);
static int qo_mjoin_sort_segs (QO_PLAN * join, int *outer_segs, int *inner_segs);
static bool qo_plan_has_sorted_mjoin_input (QO_PLAN * plan);
static PT_NODE *qo_plan_compute_mjoin_sort_list (QO_PLAN * root, PT_NODE * order_by);
static PT_NODE *qo_search_isnull_key_expr (PARSER_CONTEXT * parser, PT_NODE * tree, void *arg, int *continue_walk);
static PT_NODE *qo_get_col_product_ndv (PARSER_CONTEXT * parser, PT_NODE * tree, void *arg, int *continue_walk);
static PT_NODE *qo_check_next_value (PARSER_CONTEXT * parser, PT_NODE * tree, void *arg, int *continue_walk);
static PT_NODE *qo_check_serial_block_expr (PARSER_CONTEXT * parser, PT_NODE * tree, void *arg, int *continue_walk);
static PT_NODE *qo_check_session_state_expr (PARSER_CONTEXT * parser, PT_NODE * tree, void *arg, int *continue_walk);
static PT_NODE *qo_check_serial_subquery (PARSER_CONTEXT * parser, PT_NODE * tree, void *arg, int *continue_walk);
static PT_NODE *qo_check_hjoin_term_expr (PARSER_CONTEXT * parser, PT_NODE * tree, void *arg, int *continue_walk);
static PT_NODE *qo_skip_subquery (PARSER_CONTEXT * parser, PT_NODE * tree, void *arg, int *continue_walk);
static int qo_query_serial_level (QO_ENV * env);
static PT_NODE *qo_check_groupby_skip_serial_agg (PARSER_CONTEXT * parser, PT_NODE * tree, void *arg,
						  int *continue_walk);
static bool qo_groupby_skip_runs_parallel (QO_PLAN * scan);
static PT_NODE *qo_check_order_bound_agg (PARSER_CONTEXT * parser, PT_NODE * tree, void *arg, int *continue_walk);
static bool qo_query_reads_list_in_order (QO_ENV * env);
static bool qo_check_orderby_skip_descending (QO_PLAN * plan);
static PT_HINT_ENUM qo_plan_order_iss_direction (QO_PLAN * plan);
static int qo_set_iss_hint_direction (QO_PLAN * plan, void *arg);
static bool qo_check_skip_term (QO_ENV * env, BITSET visited_segs, QO_TERM * term, BITSET * visited_terms,
				BITSET * cur_visited_terms);
static bool qo_check_groupby_skip_descending (QO_PLAN * plan, PT_NODE * list);

static int qo_walk_plan_tree (QO_PLAN * plan, QO_WALK_FUNCTION f, void *arg);
static double qo_bitmap_heap_gain (QO_PLAN * planp);
static bool qo_bitmap_heap_allowed (QO_PLANNER * planner);
static bool qo_index_holds_minmax_column (QO_ENV * env, QO_INDEX_ENTRY * index_entry, BITSET * range_terms);
static bool qo_plan_has_bitmap_heap (QO_PLAN * plan);
static bool qo_plan_saves_sort (QO_PLAN * plan);
static void qo_generate_bitmap_heap_scan (QO_INFO * infop, QO_NODE * nodep, QO_NODE_INDEX_ENTRY * ni_entryp,
					  BITSET * range_terms);
static int qo_check_groupby_iscan (QO_PLAN * plan, void *arg);
static void qo_set_use_desc (QO_PLAN * plan);
static void qo_set_sort_limit_use_desc (QO_PLAN * plan);
static int qo_set_orderby_skip (QO_PLAN * plan, void *arg);
static int qo_unset_hint_use_desc_idx (QO_PLAN * plan, void *arg);
static int qo_validate_indexes_for_orderby (QO_PLAN * plan, void *arg);
static int qo_unset_multi_range_optimization (QO_PLAN * plan, void *arg);
static bool qo_plan_is_orderby_skip_candidate (QO_PLAN * plan);
static bool qo_is_sort_limit (QO_PLAN * plan);
static int qo_check_like_recompile_candidate (QO_PLAN * plan, void *arg);
static void qo_reset_index_skip_flags (QO_ENV * env);
static void qo_finalize_best_plan (QO_PLANNER * planner, QO_PLAN * plan);

static trace_json_t *qo_plan_scan_print_json (QO_PLAN * plan);
static trace_json_t *qo_plan_sort_print_json (QO_PLAN * plan);
static trace_json_t *qo_plan_join_print_json (QO_PLAN * plan);
static trace_json_t *qo_plan_follow_print_json (QO_PLAN * plan);
static trace_json_t *qo_plan_print_json (QO_PLAN * plan);

static void qo_plan_scan_print_text (FILE * fp, QO_PLAN * plan, int indent);
static void qo_plan_sort_print_text (FILE * fp, QO_PLAN * plan, int indent);
static void qo_plan_join_print_text (FILE * fp, QO_PLAN * plan, int indent);
static void qo_plan_follow_print_text (FILE * fp, QO_PLAN * plan, int indent);
static void qo_plan_print_text (FILE * fp, QO_PLAN * plan, int indent);

static bool qo_index_has_bit_attr (QO_INDEX_ENTRY * index_entryp);

static QO_PLAN_VTBL qo_seq_scan_plan_vtbl = {
  "sscan",
  qo_scan_fprint,
  qo_scan_walk,
  qo_scan_free,
  qo_sscan_cost,
  qo_sscan_cost,
  qo_scan_info,
  "Sequential scan"
};

static QO_PLAN_VTBL qo_index_scan_plan_vtbl = {
  "iscan",
  qo_scan_fprint,
  qo_scan_walk,
  qo_scan_free,
  qo_iscan_cost,
  qo_iscan_cost,
  qo_scan_info,
  "Index scan"
};

static QO_PLAN_VTBL qo_sort_plan_vtbl = {
  "temp",
  qo_sort_fprint,
  qo_sort_walk,
  qo_sort_free,
  qo_sort_cost,
  qo_sort_cost,
  qo_sort_info,
  "Sort"
};

static QO_PLAN_VTBL qo_nl_join_plan_vtbl = {
  "nl-join",
  qo_join_fprint,
  qo_join_walk,
  qo_join_free,
  qo_nljoin_cost,
  qo_nljoin_cost,
  qo_join_info,
  "Nested-loop join"
};

static QO_PLAN_VTBL qo_idx_join_plan_vtbl = {
  "idx-join",
  qo_join_fprint,
  qo_join_walk,
  qo_join_free,
  qo_nljoin_cost,
  qo_nljoin_cost,
  qo_join_info,
  "Correlated-index join"
};

static QO_PLAN_VTBL qo_merge_join_plan_vtbl = {
  "m-join",
  qo_join_fprint,
  qo_join_walk,
  qo_join_free,
  qo_mjoin_cost,
  qo_mjoin_cost,
  qo_join_info,
  "Merge join"
};

static QO_PLAN_VTBL qo_hash_join_plan_vtbl = {
  "hash-join",
  qo_hjoin_fprint,
  qo_join_walk,
  qo_join_free,
#if TEST_HASH_JOIN_FORCE_ENABLE
  qo_zero_cost,
  qo_zero_cost,
#else /* TEST_HASH_JOIN_FORCE_ENABLE */
  qo_hjoin_cost,
  qo_hjoin_cost,
#endif /* TEST_HASH_JOIN_FORCE_ENABLE */
  qo_join_info,
  "Hash join"
};

static QO_PLAN_VTBL qo_follow_plan_vtbl = {
  "follow",
  qo_follow_fprint,
  qo_follow_walk,
  qo_follow_free,
  qo_follow_cost,
  qo_follow_cost,
  qo_follow_info,
  "Object fetch"
};

static QO_PLAN_VTBL qo_set_follow_plan_vtbl = {
  "set_follow",
  qo_follow_fprint,
  qo_follow_walk,
  qo_follow_free,
  qo_follow_cost,
  qo_follow_cost,
  qo_follow_info,
  "Set fetch"
};

static QO_PLAN_VTBL qo_worst_plan_vtbl = {
  "worst",
  qo_worst_fprint,
  qo_worst_walk,
  qo_worst_free,
  qo_worst_cost,
  qo_worst_cost,
  qo_worst_info,
  "Bogus"
};

QO_PLAN_VTBL *all_vtbls[] = {
  &qo_seq_scan_plan_vtbl,
  &qo_index_scan_plan_vtbl,
  &qo_sort_plan_vtbl,
  &qo_nl_join_plan_vtbl,
  &qo_idx_join_plan_vtbl,
  &qo_merge_join_plan_vtbl,
  &qo_hash_join_plan_vtbl,
  &qo_follow_plan_vtbl,
  &qo_set_follow_plan_vtbl,
  &qo_worst_plan_vtbl
};

static double qo_or_selectivity (QO_ENV * env, double lhs_sel, double rhs_sel);

static double qo_and_selectivity (QO_ENV * env, double lhs_sel, double rhs_sel);

static double qo_not_selectivity (QO_ENV * env, double sel);

static double qo_equal_selectivity (QO_ENV * env, PT_NODE * pt_expr);

static double qo_comp_selectivity (QO_ENV * env, PT_NODE * pt_expr);

static double qo_between_selectivity (QO_ENV * env, PT_NODE * pt_expr);

static double qo_range_selectivity (QO_ENV * env, PT_NODE * pt_expr);

static double qo_all_some_in_selectivity (QO_ENV * env, PT_NODE * pt_expr);
static DB_VALUE *qo_in_list_elem_value (QO_ENV * env, PT_NODE * elem);

static double qo_like_selectivity (QO_ENV * env, PT_NODE * pt_expr);
static double qo_rlike_selectivity (QO_ENV * env, PT_NODE * pt_expr);

static INT64 qo_index_cardinality (QO_ENV * env, PT_NODE * attr);
static INT64 qo_index_cardinality_with_dedup (QO_ENV * env, PT_NODE * attr, BITSET * seg_bitset);

/*
 * log3 () -
 *   return:
 *   n(in):
 */
static double
log3 (double n)
{
  // C++11 and later: Thread-safe initialization for local static variables is guaranteed by the compiler, called "Magic Statics"
  static double ln3_value = log (3.0);
  return log (n) / ln3_value;
}

/*
 * qo_plan_malloc () -
 *   return:
 *   env(in):
 */
static QO_PLAN *
qo_plan_malloc (QO_ENV * env)
{
  QO_PLAN *plan;

  ++qo_plans_allocated;
  if (qo_plan_free_list)
    {
      plan = qo_plan_free_list;
      qo_plan_free_list = plan->plan_un.free.link;
    }
  else
    {
      ++qo_plans_malloced;
      plan = (QO_PLAN *) malloc (sizeof (QO_PLAN));
      if (plan == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (QO_PLAN));
	  return NULL;
	}

#if !defined(NDEBUG)
      /* Prevent faults when qo_plan_fprint or qo_plan_lite_print is called. */
      plan->vtbl = NULL;
#endif
    }

  bitset_init (&(plan->sarged_terms), env);
  bitset_init (&(plan->subqueries), env);

  plan->parallel_opt_use = PLAN_PARALLEL_OPT_NO;
  plan->skip_orderby_opt = QO_PLAN_SKIP_ORDERBY_NO;

  plan->has_sort_limit = false;
  plan->parallel_driven = false;
  plan->use_iscan_descending = false;
  plan->need_final_sort = false;
  plan->groupby_skip_join = false;
  plan->groupby_skip_scan = false;
  plan->limit_nljoin_guessed_card = 0.0;
  plan->limit_scan_fraction = 1.0;
  plan->limit_whole_cpu_cost = 0.0;
  plan->limit_whole_io_cost = 0.0;
  plan->iscan_index_rows = 0.0;
  plan->iscan_range_rows = 0.0;
  plan->iscan_heap_io = 0.0;
  plan->iscan_descent_cpu = 0.0;
  plan->iscan_uncover_io = 0.0;
  plan->iscan_uncover_cpu = 0.0;

  return plan;
}


/*
 * qo_term_string () -
 *   return:
 *   term(in):
 */
static const char *
qo_term_string (QO_TERM * term, char *buf)
{
  char *p;
  BITSET_ITERATOR bi;
  int i;
  QO_ENV *env;
  const char *separator;
  PT_NODE *conj, *saved_next = NULL;

  env = QO_TERM_ENV (term);

  conj = QO_TERM_PT_EXPR (term);
  if (conj)
    {
      saved_next = conj->next;
      conj->next = NULL;
    }

  switch (QO_TERM_CLASS (term))
    {
    case QO_TC_DEP_LINK:
      sprintf (buf, "table(");
      p = buf + strlen (buf);
      separator = "";
      for (i = bitset_iterate (&(QO_NODE_DEP_SET (QO_TERM_TAIL (term))), &bi); i != -1; i = bitset_next_member (&bi))
	{
	  sprintf (p, "%s%s", separator, QO_NODE_NAME (QO_ENV_NODE (env, i)));
	  p = buf + strlen (buf);
	  separator = ",";
	}
      sprintf (p, ") -> %s", QO_NODE_NAME (QO_TERM_TAIL (term)));
      p = buf;
      break;

    case QO_TC_DEP_JOIN:
      p = buf;
      sprintf (p, "dep-join(%s,%s)", QO_NODE_NAME (QO_TERM_HEAD (term)), QO_NODE_NAME (QO_TERM_TAIL (term)));
      break;

    case QO_TC_DUMMY_JOIN:
      p = buf;
      sprintf (p, "dummy(%s,%s)", QO_NODE_NAME (QO_TERM_HEAD (term)), QO_NODE_NAME (QO_TERM_TAIL (term)));
      break;

    default:
      assert_release (conj != NULL);
      if (conj)
	{
	  PARSER_CONTEXT *parser = QO_ENV_PARSER (QO_TERM_ENV (term));
	  PT_PRINT_VALUE_FUNC saved_func = parser->print_db_value;
	  unsigned int save_custom = parser->custom_print;

	  parser->custom_print |= PT_CONVERT_RANGE;
	  parser->print_db_value = NULL;

	  p = parser_print_tree (parser, conj);

	  parser->custom_print = save_custom;
	  parser->print_db_value = saved_func;
	}
      else
	{
	  p = buf;
	  buf[0] = '\0';
	}
    }

  /* restore link */
  if (conj)
    {
      conj->next = saved_next;
    }

  return p;
}

#define QO_HAVING_HAS_AGGREGATE 0x01
#define QO_HAVING_HAS_GROUPBY_NUM 0x02

/*
 * qo_has_aggregate_pre () - walk function to find an aggregate and GROUPBY_NUM () outside subqueries
 */
static PT_NODE *
qo_has_aggregate_pre (PARSER_CONTEXT * parser, PT_NODE * tree, void *arg, int *continue_walk)
{
  int *found = (int *) arg;

  /* a subquery stops the walk below itself only: what comes after it is walked again */
  *continue_walk = PT_CONTINUE_WALK;

  if (PT_IS_QUERY_NODE_TYPE (tree->node_type))
    {
      *continue_walk = PT_LIST_WALK;
    }
  else if (pt_is_aggregate_function (parser, tree))
    {
      *found |= QO_HAVING_HAS_AGGREGATE;
      if (tree->info.function.function_type == PT_GROUPBY_NUM)
	{
	  *found |= QO_HAVING_HAS_GROUPBY_NUM;
	}
    }

  return tree;
}

/* an aggregate predicate of HAVING that the histograms cannot price; HAVING kept every group before it was estimated */
#define QO_HAVING_DEFAULT_SELECTIVITY 0.5

/* what HAVING is estimated against */
typedef struct qo_having_env QO_HAVING_ENV;
struct qo_having_env
{
  QO_ENV *env;
  double group_size;		/* average number of rows in a group, 0 when unknown */
  PT_NODE *group_attr;		/* the only GROUP BY column, when it has a histogram */
  double group_scale;		/* group_size over the average count of a value of group_attr */
};

/*
 * qo_having_value () - the value a HAVING predicate compares with
 *   return: the value, or NULL if the node is not a constant or a bound host variable, or is NULL
 */
static DB_VALUE *
qo_having_value (PARSER_CONTEXT * parser, PT_NODE * node)
{
  DB_VALUE *value;

  if (node == NULL)
    {
      return NULL;
    }
  if (qo_classify (node) == PC_CONST)
    {
      value = &node->info.value.db_value;
    }
  else if (qo_classify (node) == PC_HOST_VAR && node->info.host_var.var_type == PT_HOST_IN)
    {
      value = &parser->host_variables[node->info.host_var.index];
    }
  else
    {
      return NULL;
    }

  return DB_IS_NULL (value) ? NULL : value;
}

/*
 * qo_having_row_compare () - selectivity of "x op value" over the rows, from the histogram of x
 *   return: selectivity, or -1.0 if the histogram cannot price the value
 *
 * Note: A number beyond what the histogram keys hold is past every value of the column.
 */
static double
qo_having_row_compare (PT_NODE * attr, DB_VALUE * value, bool is_ge, bool include_equal)
{
  DB_VALUE number;
  double p = 0.0, d;
  bool success = false;

  histogram_get_comp_selectivity (attr, value, is_ge, include_equal, &p, &success);
  if (success)
    {
      return p;
    }

  db_make_null (&number);
  if (tp_value_coerce (value, &number, &tp_Double_domain) != DOMAIN_COMPATIBLE)
    {
      return -1.0;
    }
  d = db_get_double (&number);
  if (d >= -9.0e18 && d <= 9.0e18)
    {
      return -1.0;
    }

  return (is_ge == (d < 0.0)) ? 1.0 : 0.0;
}

/*
 * qo_having_column () - the aggregated column of SUM, AVG, MIN or MAX (x) with the histogram on it
 *   return: the name node of the column's segment, which carries the histogram, or NULL
 *
 * Note: The attribute name in HAVING is not annotated; the histogram is on its segment's name.
 */
static PT_NODE *
qo_having_column (QO_HAVING_ENV * henv, PT_NODE * agg)
{
  PT_NODE *attr, *dummy;
  FUNC_CODE func = agg->info.function.function_type;
  QO_NODE *node;
  QO_SEGMENT *seg;

  if (func != PT_SUM && func != PT_AVG && func != PT_MIN && func != PT_MAX)
    {
      return NULL;
    }
  if (func != PT_MIN && func != PT_MAX && agg->info.function.all_or_distinct == PT_DISTINCT)
    {
      return NULL;
    }

  attr = agg->info.function.arg_list;
  if (attr == NULL || attr->next != NULL || qo_classify (attr) != PC_ATTR || attr->node_type == PT_EXPR)
    {
      return NULL;
    }
  attr = pt_get_end_path_node (attr);

  node = lookup_node (attr, henv->env, &dummy);
  if (node == NULL || (seg = lookup_seg (node, attr, henv->env)) == NULL || QO_SEG_PT_NODE (seg) == NULL)
    {
      return NULL;
    }
  qo_seg_load_histogram (henv->env, seg);
  if (QO_SEG_PT_NODE (seg)->info.name.histogram == NULL)
    {
      return NULL;
    }

  return QO_SEG_PT_NODE (seg);
}

/*
 * qo_having_group_size () - average number of rows in a group, 1 when unknown
 */
static double
qo_having_group_size (QO_HAVING_ENV * henv)
{
  return (henv->group_size > 1.0) ? henv->group_size : 1.0;
}

/*
 * qo_having_has_value () - fraction of the groups whose aggregate is not NULL
 *
 * Note: The aggregate of a group whose x is all NULL is NULL and fails every comparison, the negated ones too.
 *   With the group sizes geometric (see qo_having_compare ()), the chance that every row of a group is NULL is
 *   n (1 - r) / (1 - r n), n = the NULL fraction of x. COUNT (*) is never NULL.
 */
static double
qo_having_has_value (QO_HAVING_ENV * henv, PT_NODE * agg)
{
  PT_NODE *column;
  double nullfrac, r;

  if (agg->info.function.function_type == PT_COUNT_STAR || (column = qo_having_column (henv, agg)) == NULL)
    {
      return 1.0;
    }

  nullfrac = MIN (MAX (column->info.name.null_frequency, 0.0), 1.0);
  r = 1.0 - 1.0 / qo_having_group_size (henv);

  return MAX (1.0 - nullfrac * (1.0 - r) / (1.0 - r * nullfrac), 0.0);
}

/*
 * qo_having_compare () - selectivity of "aggregate op value" over the groups
 *   return: selectivity, or -1.0 if the aggregate cannot be priced
 *   henv(in): what HAVING is estimated against
 *   agg(in): the aggregate
 *   value(in): the value it is compared with
 *   is_ge(in): aggregate > value or >= value, otherwise < or <=
 *   include_equal(in): >= or <=
 *
 * Note: The aggregate is mapped to a predicate on the aggregated column and estimated with its histogram.
 *   With p = selectivity of "x op c" over the non-NULL rows, and only the groups with a value counted
 *   (qo_having_has_value ()):
 *     SUM (x) op c : x op c / group_size (the average row of the group)
 *     AVG (x) op c : p
 *     MAX (x) > c, MIN (x) < c : at least one row of the group satisfies x op c, the rows taken as independent
 *     MAX (x) < c, MIN (x) > c : every row of the group satisfies x op c, taken as p. Independent rows would make
 *       it far smaller, but the rows of a group often move together (the first or last date of a user), and then
 *       it is p; p does not go below that, the independent value can go below it by the size of the group.
 *   COUNT (*) op c is the group size op c: from the histogram of the GROUP BY column when there is one, otherwise
 *   from the average group size, and not at all when that is unknown.
 */
static double
qo_having_compare (QO_HAVING_ENV * henv, PT_NODE * agg, DB_VALUE * value, bool is_ge, bool include_equal)
{
  PT_NODE *column;
  FUNC_CODE func;
  DB_VALUE threshold;
  double p, r, nullfrac, has_value, value_size, group_size;
  bool success = false;

  /* The group sizes are unknown besides their average; taken as geometric with that mean, the chance that any
   * row of a group satisfies a predicate of selectivity s is 1 - (1 - s) (1 - r) / (1 - r (1 - s)),
   * r = 1 - 1 / group_size. Using the average size as the size of every group instead overestimates it when
   * the sizes vary, since small groups pass far less often. */
  group_size = qo_having_group_size (henv);
  r = 1.0 - 1.0 / group_size;

  func = agg->info.function.function_type;
  if (func == PT_COUNT_STAR)
    {
      double c, k;

      db_make_null (&threshold);
      if (tp_value_coerce (value, &threshold, &tp_Double_domain) != DOMAIN_COMPATIBLE)
	{
	  return -1.0;
	}
      c = db_get_double (&threshold);
      /* size > c and size <= c split at floor (c) + 1, size >= c and size < c at ceil (c) */
      k = (is_ge != include_equal) ? floor (c) + 1.0 : ceil (c);
      if (k <= 1.0)
	{
	  p = 1.0;
	}
      else if (henv->group_attr != NULL)
	{
	  histogram_get_group_size_selectivity (henv->group_attr, k, henv->group_scale, &p, &success);
	  if (!success)
	    {
	      return -1.0;
	    }
	}
      else if (henv->group_size > 0.0)
	{
	  /* P (size >= k) = r ^ (k - 1) */
	  p = pow (r, k - 1.0);
	}
      else
	{
	  /* the groups were not counted: one row a group is a guess, not a size */
	  return -1.0;
	}

      return is_ge ? p : 1.0 - p;
    }

  column = qo_having_column (henv, agg);
  if (column == NULL)
    {
      return -1.0;
    }

  /* the groups with a value aggregate their non-NULL rows only, which is what the histogram selectivity is
   * conditioned on */
  has_value = qo_having_has_value (henv, agg);
  if (has_value <= 0.0)
    {
      return 0.0;
    }
  nullfrac = MIN (MAX (column->info.name.null_frequency, 0.0), 1.0);
  value_size = MAX (group_size * (1.0 - nullfrac) / has_value, 1.0);
  r = 1.0 - 1.0 / value_size;

  if (func == PT_SUM)
    {
      db_make_null (&threshold);
      if (tp_value_coerce (value, &threshold, &tp_Double_domain) != DOMAIN_COMPATIBLE)
	{
	  return -1.0;
	}
      db_make_double (&threshold, db_get_double (&threshold) / value_size);
      value = &threshold;
    }

  p = qo_having_row_compare (column, value, is_ge, include_equal);
  if (p < 0.0)
    {
      return -1.0;
    }

  if ((func == PT_MAX && is_ge) || (func == PT_MIN && !is_ge))
    {
      p = 1.0 - (1.0 - p) * (1.0 - r) / (1.0 - r * (1.0 - p));
    }

  return MIN (MAX (p * has_value, 0.0), 1.0);
}

/*
 * qo_having_equal () - selectivity of "aggregate = value" over the groups: P (agg >= value) - P (agg > value)
 */
static double
qo_having_equal (QO_HAVING_ENV * henv, PT_NODE * agg, DB_VALUE * value)
{
  double ge, gt;

  ge = qo_having_compare (henv, agg, value, true, true);
  gt = qo_having_compare (henv, agg, value, true, false);
  if (ge < 0.0 || gt < 0.0)
    {
      return -1.0;
    }

  return MAX (ge - gt, 0.0);
}

/*
 * qo_having_between () - selectivity of "aggregate in [low, high]" over the groups
 *   return: selectivity, or -1.0 if the aggregate cannot be priced
 *   low, high(in): the bounds, NULL for an open end
 *
 * Note: P (low <= agg <= high) = P (agg >= low) + P (agg <= high) - P (agg is not NULL) for low <= high.
 */
static double
qo_having_between (QO_HAVING_ENV * henv, PT_NODE * agg, DB_VALUE * low, bool low_equal, DB_VALUE * high,
		   bool high_equal)
{
  double has_value = qo_having_has_value (henv, agg);
  double lp = has_value, hp = has_value;

  if (low != NULL && (lp = qo_having_compare (henv, agg, low, true, low_equal)) < 0.0)
    {
      return -1.0;
    }
  if (high != NULL && (hp = qo_having_compare (henv, agg, high, false, high_equal)) < 0.0)
    {
      return -1.0;
    }

  /* the two bounds together cover the groups with a value, not every group */
  return MAX (lp + hp - has_value, 0.0);
}

/*
 * qo_having_in () - selectivity of "aggregate IN (values)" over the groups, the equalities summed
 */
static double
qo_having_in (QO_HAVING_ENV * henv, PT_NODE * agg, PT_NODE * list)
{
  DB_SET *set;
  DB_VALUE elem, prev;
  double p, total = 0.0;
  int i, j, size;
  bool repeated;

  if (list == NULL || list->node_type != PT_VALUE || qo_classify (list) != PC_SET
      || (set = db_get_set (&list->info.value.db_value)) == NULL || (size = db_set_size (set)) <= 0)
    {
      return -1.0;
    }

  for (i = 0; i < size; i++)
    {
      if (db_set_get (set, i, &elem) != NO_ERROR)
	{
	  return -1.0;
	}
      /* a value listed twice is counted once, as the WHERE estimate does */
      repeated = false;
      for (j = 0; j < i && !repeated; j++)
	{
	  if (db_set_get (set, j, &prev) == NO_ERROR)
	    {
	      repeated = (tp_value_compare (&elem, &prev, 1, 0) == DB_EQ);
	      pr_clear_value (&prev);
	    }
	}
      p = (DB_IS_NULL (&elem) || repeated) ? 0.0 : qo_having_equal (henv, agg, &elem);
      pr_clear_value (&elem);
      if (p < 0.0)
	{
	  return -1.0;
	}
      total += p;
    }

  return MIN (total, 1.0);
}

/*
 * qo_having_aggregate_term () - selectivity of a comparison of an aggregate over the groups
 *   return: selectivity, or -1.0 if the predicate is not of a form the histograms price
 */
static double
qo_having_aggregate_term (QO_HAVING_ENV * henv, PT_NODE * pred)
{
  PARSER_CONTEXT *parser = QO_ENV_PARSER (henv->env);
  PT_NODE *agg = pred->info.expr.arg1, *other = pred->info.expr.arg2;
  PT_OP_TYPE op = pred->info.expr.op;
  DB_VALUE *value;
  double p;

  if (agg == NULL)
    {
      return -1.0;
    }

  switch (op)
    {
    case PT_GT:
    case PT_GE:
    case PT_LT:
    case PT_LE:
    case PT_EQ:
    case PT_NE:
      if (!pt_is_aggregate_function (parser, agg))
	{
	  /* c op AGG (x) is AGG (x) reversed op c */
	  PT_NODE *tmp = agg;
	  agg = other;
	  other = tmp;
	  op = (op == PT_GT) ? PT_LT : (op == PT_GE) ? PT_LE : (op == PT_LT) ? PT_GT : (op == PT_LE) ? PT_GE : op;
	}
      if (agg == NULL || !pt_is_aggregate_function (parser, agg) || (value = qo_having_value (parser, other)) == NULL)
	{
	  return -1.0;
	}
      if (op == PT_EQ || op == PT_NE)
	{
	  if (op == PT_EQ && agg->info.function.function_type == PT_SUM)
	    {
	      /* SUM (x) = c is no row of the group at c / group_size, which mostly falls between the values of x */
	      return -1.0;
	    }
	  p = qo_having_equal (henv, agg, value);
	  /* <>, NOT BETWEEN and NOT IN fail on a NULL aggregate too */
	  return (p < 0.0 || op == PT_EQ) ? p : MAX (qo_having_has_value (henv, agg) - p, 0.0);
	}
      return qo_having_compare (henv, agg, value, (op == PT_GT || op == PT_GE), (op == PT_GE || op == PT_LE));

    case PT_BETWEEN:
    case PT_NOT_BETWEEN:
      if (!pt_is_aggregate_function (parser, agg) || other == NULL || other->node_type != PT_EXPR
	  || other->info.expr.op != PT_BETWEEN_AND)
	{
	  return -1.0;
	}
      {
	DB_VALUE *low = qo_having_value (parser, other->info.expr.arg1);
	DB_VALUE *high = qo_having_value (parser, other->info.expr.arg2);

	if (low == NULL || high == NULL)
	  {
	    return -1.0;
	  }
	p = qo_having_between (henv, agg, low, true, high, true);
      }
      return (p < 0.0 || op == PT_BETWEEN) ? p : MAX (qo_having_has_value (henv, agg) - p, 0.0);

    case PT_IS_IN:
    case PT_IS_NOT_IN:
      if (!pt_is_aggregate_function (parser, agg) || (op == PT_IS_IN && agg->info.function.function_type == PT_SUM))
	{
	  /* SUM (x) IN (...) is not priced, as SUM (x) = c */
	  return -1.0;
	}
      p = qo_having_in (henv, agg, other);
      return (p < 0.0 || op == PT_IS_IN) ? p : MAX (qo_having_has_value (henv, agg) - p, 0.0);

    default:
      /* PT_RANGE is made over a column only (qo_convert_to_range), never over an aggregate */
      return -1.0;
    }
}

static double qo_having_pred_selectivity (QO_HAVING_ENV * henv, PT_NODE * pred);

/*
 * qo_having_disjunct_selectivity () - selectivity of one disjunct of HAVING over the groups
 */
static double
qo_having_disjunct_selectivity (QO_HAVING_ENV * henv, PT_NODE * pred)
{
  QO_DETACHED_LINK next_link, or_next_link;
  double p;
  int found = 0;

  if (pred->node_type != PT_EXPR)
    {
      /* a folded constant: true keeps every group */
      return (pred->node_type == PT_VALUE && !pt_false_search_condition (QO_ENV_PARSER (henv->env), pred)) ? 1.0 : 0.0;
    }

  /* look at this disjunct only; the walk and the WHERE estimate would follow next and or_next */
  qo_detach_link (henv->env, &next_link, &pred->next);
  qo_detach_link (henv->env, &or_next_link, &pred->or_next);

  (void) parser_walk_tree (QO_ENV_PARSER (henv->env), pred, qo_has_aggregate_pre, &found, NULL, NULL);
  if (found & QO_HAVING_HAS_GROUPBY_NUM)
    {
      /* GROUPBY_NUM () numbers the groups instead of filtering them: one a LIMIT was rewritten into is capped by
       * that LIMIT (the derived table's limit cap), one written in HAVING is not estimated */
      p = 1.0;
    }
  else if (!(found & QO_HAVING_HAS_AGGREGATE))
    {
      p = qo_expr_selectivity (henv->env, pred);
    }
  else if (pred->info.expr.op == PT_AND)
    {
      p = qo_and_selectivity (henv->env, qo_having_pred_selectivity (henv, pred->info.expr.arg1),
			      qo_having_pred_selectivity (henv, pred->info.expr.arg2));
    }
  else if (pred->info.expr.op == PT_OR)
    {
      p = qo_or_selectivity (henv->env, qo_having_pred_selectivity (henv, pred->info.expr.arg1),
			     qo_having_pred_selectivity (henv, pred->info.expr.arg2));
    }
  else if (pred->info.expr.op == PT_NOT)
    {
      p = qo_not_selectivity (henv->env, qo_having_pred_selectivity (henv, pred->info.expr.arg1));
    }
  else
    {
      p = qo_having_aggregate_term (henv, pred);
      /* the mapping assumes the groups are alike; do not go below the guess for an equality */
      p = (p < 0.0) ? QO_HAVING_DEFAULT_SELECTIVITY : MIN (MAX (p, DEFAULT_EQUAL_SELECTIVITY), 1.0);
    }

  qo_reattach_link (henv->env, &or_next_link);
  qo_reattach_link (henv->env, &next_link);

  return p;
}

/*
 * qo_having_pred_selectivity () - selectivity of a HAVING predicate and its or_next disjuncts over the groups
 */
static double
qo_having_pred_selectivity (QO_HAVING_ENV * henv, PT_NODE * pred)
{
  PT_NODE *node;
  double selectivity = 0.0;

  for (node = pred; node != NULL; node = node->or_next)
    {
      double p = qo_having_disjunct_selectivity (henv, node);

      selectivity = (node == pred) ? p : qo_or_selectivity (henv->env, selectivity, p);
    }

  return selectivity;
}

/*
 * qo_having_selectivity () - fraction of the groups that pass HAVING
 *   return: selectivity
 *   henv(in): what HAVING is estimated against
 *   having(in): HAVING conjuncts
 *
 * Note: A predicate without an aggregate is estimated as a WHERE term. A comparison, BETWEEN or IN of an
 *   aggregate with constants is estimated by qo_having_aggregate_term () from the histograms; any other aggregate
 *   predicate takes QO_HAVING_DEFAULT_SELECTIVITY. AND, OR and NOT combine as in WHERE. A predicate with
 *   GROUPBY_NUM () is not estimated: one a LIMIT was rewritten into is capped by that LIMIT, one written in HAVING
 *   is not.
 */
static double
qo_having_selectivity (QO_HAVING_ENV * henv, PT_NODE * having)
{
  PT_NODE *pred;
  double selectivity = 1.0;

  for (pred = having; pred != NULL; pred = pred->next)
    {
      selectivity = qo_and_selectivity (henv->env, selectivity, qo_having_pred_selectivity (henv, pred));
    }

  return selectivity;
}

/*
 * qo_having_seg_filtered () - is the segment filtered by a term on it alone
 */
static bool
qo_having_seg_filtered (QO_ENV * env, QO_SEGMENT * seg)
{
  QO_TERM *term;
  int i;

  for (i = 0; i < env->nterms; i++)
    {
      term = QO_ENV_TERM (env, i);
      if (QO_TERM_CLASS (term) == QO_TC_SARG && bitset_cardinality (&QO_TERM_SEGS (term)) == 1
	  && BITSET_MEMBER (QO_TERM_SEGS (term), QO_SEG_IDX (seg)))
	{
	  return true;
	}
    }

  return false;
}

/*
 * qo_having_env_init () - what HAVING of the plan is estimated against
 *   group_size(in): average number of rows in a group, 0 when unknown
 *   whole_group_size(in): average number of rows in a group before the filters, 0 when unknown
 *
 * Note: The filters and joins are taken to thin every group alike, which group_size says. A filter on the single
 *   GROUP BY column alone does not: it drops whole groups and leaves the others whole, so their size is the one
 *   before the filters.
 */
static void
qo_having_env_init (QO_HAVING_ENV * henv, QO_PLAN * plan, double group_size, double whole_group_size)
{
  PT_NODE *tree = QO_ENV_PT_TREE (plan->info->env);
  PT_NODE *group_by, *attr, *dummy;
  QO_NODE *node;
  QO_SEGMENT *seg;
  double rows, ndv;
  bool success;

  henv->env = plan->info->env;
  henv->group_size = group_size;
  henv->group_attr = NULL;
  henv->group_scale = 1.0;

  /* the groups of a single GROUP BY column are the rows of its values, which its histogram counts */
  group_by = tree->info.query.q.select.group_by;
  if (group_size <= 0.0 || group_by == NULL || group_by->next != NULL || group_by->node_type != PT_SORT_SPEC
      || (attr = group_by->info.sort_spec.expr) == NULL || qo_classify (attr) != PC_ATTR)
    {
      return;
    }
  attr = pt_get_end_path_node (attr);
  node = lookup_node (attr, henv->env, &dummy);
  if (node == NULL || (seg = lookup_seg (node, attr, henv->env)) == NULL || QO_SEG_PT_NODE (seg) == NULL)
    {
      return;
    }

  if (whole_group_size > 0.0 && qo_having_seg_filtered (henv->env, seg))
    {
      henv->group_size = whole_group_size;
    }

  qo_seg_load_histogram (henv->env, seg);
  if (QO_SEG_PT_NODE (seg)->info.name.histogram == NULL || !histogram_get_total_rows (QO_SEG_PT_NODE (seg), &rows)
      || rows <= 0.0)
    {
      return;
    }
  histogram_get_column_ndv (QO_SEG_PT_NODE (seg), &ndv, &success);
  if (!success || ndv <= 0.0)
    {
      return;
    }

  henv->group_attr = QO_SEG_PT_NODE (seg);
  henv->group_scale = henv->group_size / (rows / ndv);
}

/*
 * qo_estimate_ngroups () -
 *   return:
 *   plan(in):
 *
 * GROUP BY cardinality estimation:
 *
 * - Single table without filters:
 *   The number of groups is estimated as the NDV of the GROUP BY column.
 *   e.g. GROUP BY col2 -> Ngroups = NDV(col2)
 *
 * - Multiple GROUP BY columns:
 *   Columns are assumed to be independent.
 *   Ngroups = NDV(col1) * NDV(col2)
 *   This may overestimate the actual number of groups.
 *
 * - With filters:
 *   NDV after filtering is estimated using:
 *     n * (1 - ((N - p) / N)^(N / n))
 *   where n = NDV, N = total rows, p = filtered rows.
 *
 * - With joins:
 *   The same formula is applied.
 *   N is the estimated row count after join conditions,
 *   and p is the estimated row count after applying all predicates.
 */
static void
qo_estimate_ngroups (QO_PLAN * plan, SORT_TYPE sort_type)
{
  double group_ndv, estimate_ndv;
  double expected_nrows = plan->info->cardinality;
  double total_nrows = plan->info->total_rows;
  double estimate_rows;
  PT_NODE *tree = QO_ENV_PT_TREE (plan->info->env);
  PT_NODE *having = NULL;
  QO_HAVING_ENV henv;

  if (sort_type == SORT_GROUPBY && tree->node_type == PT_SELECT)
    {
      having = tree->info.query.q.select.having;
    }

  /* get NDV of GROUP BY: the product of the column NDVs, which stops growing at the number of input rows.
   * The estimates below are kept in whole rows. */
  group_ndv = qo_get_group_ndv (plan, sort_type, expected_nrows);
  if (group_ndv < 0)
    {
      estimate_rows = expected_nrows;
      if (having != NULL)
	{
	  qo_having_env_init (&henv, plan, 0.0, 0.0);
	  estimate_rows = MAX (expected_nrows * qo_having_selectivity (&henv, having), 1.0);
	}

      /* the info is shared: a DISTINCT over a GROUP BY must not undo the groups estimated before */
      if (plan->info->group_rows > estimate_rows)
	{
	  plan->info->group_rows = estimate_rows;
	}
      return;
    }

  if (expected_nrows == total_nrows)
    {
      estimate_ndv = group_ndv;
    }
  else
    {
      /* estimate number of groups */
      estimate_ndv = MAX (floor (qo_estimate_ndv (total_nrows, expected_nrows, group_ndv)), 1);
    }

  estimate_ndv = floor (MIN (expected_nrows, estimate_ndv));

  if (having != NULL && estimate_ndv > 0)
    {
      /* only the groups that pass HAVING are returned */
      qo_having_env_init (&henv, plan, expected_nrows / estimate_ndv, (group_ndv > 0) ? total_nrows / group_ndv : 0.0);
      estimate_ndv = MAX (floor (estimate_ndv * qo_having_selectivity (&henv, having)), 1);
    }

  if (plan->info->group_rows > estimate_ndv)
    {
      plan->info->group_rows = estimate_ndv;
    }
}

/*
 * qo_estimate_ndv () - NDV estimation formula derived from extracted data volume
 *   return:  estimated ndv
 *
 * formula:
 *   n * (1 - ((N - p) / N)^(N / n))
 *
 * N: total_nrows
 * p: expected_nrows
 * n: NDV of group columns
 *
 * It is the expected number of distinct values among p rows drawn from N rows that hold n values
 * N / n times each, the same estimate PostgreSQL estimate_num_groups () applies per base relation.
 */
double
qo_estimate_ndv (double N, double p, double n)
{
  if (N <= 0.0 || n <= 0.0 || p <= 0.0)
    {
      return 0.0;
    }

  if (p >= N)
    {
      /* all rows are drawn; (N - p) / N would go negative and pow () return NaN */
      return n;
    }

  double ratio = (N - p) / N;
  double exponent = N / n;

  return n * (1.0 - pow (ratio, exponent));
}

/*
 * qo_get_group_ndv () - product of the NDVs of the GROUP BY (or DISTINCT) columns
 *   return: the product in whole rows, at most max_ndv; -1 when no column has a known NDV
 *   plan(in):
 *   sort_type(in): SORT_GROUPBY reads the GROUP BY list, anything else the select list
 *   max_ndv(in): the number of rows that are grouped; there cannot be more groups than this
 */
static double
qo_get_group_ndv (QO_PLAN * plan, SORT_TYPE sort_type, double max_ndv)
{
  PT_NODE *nodes;
  QO_ENV *env = NULL;
  PARSER_CONTEXT *parser = NULL;
  NDV_INFO ndv_info;


  env = (plan->info)->env;
  parser = QO_ENV_PARSER (env);

  if ((QO_ENV_PT_TREE (env))->node_type == PT_SELECT)
    {
      if (sort_type == SORT_GROUPBY)
	{
	  nodes = (QO_ENV_PT_TREE (env))->info.query.q.select.group_by;
	}
      else
	{
	  nodes = (QO_ENV_PT_TREE (env))->info.query.q.select.list;
	}
    }
  else
    {
      return -1;
    }

  ndv_info.env = env;
  ndv_info.total_ndv = 1;
  ndv_info.max_ndv = max_ndv;
  ndv_info.has_ndv = false;
  ndv_info.has_unknown = false;
  bitset_init (&ndv_info.seg_bitset, env);
  /* The NDV is simply extracted from column without considering the function, etc. and product of NDV of each column */
  parser_walk_tree (parser, nodes, qo_get_col_product_ndv, &ndv_info, NULL, NULL);
  bitset_delset (&ndv_info.seg_bitset);

  if (!ndv_info.has_ndv || (ndv_info.has_unknown && ndv_info.total_ndv <= 1))
    {
      /* a product of 1 does not tell this: columns that hold a single value make one group, but not when another
       * column may hold any number of values */
      return -1;
    }

  return floor (ndv_info.total_ndv);
}

/*
 * qo_plan_compute_cost () -
 *   return:
 *   plan(in):
 */
static void
qo_plan_compute_cost (QO_PLAN * plan)
{
  QO_ENV *env;
  QO_SUBQUERY *subq;
  PT_NODE *query;
  double subq_cpu_cost, subq_io_cost, eval_rows;
  int i;
  BITSET_ITERATOR iter;

  /* This computes the specific cost characteristics for each plan. */
  (*(plan->vtbl)->cost_fn) (plan);

  /* When computing the cost for a WORST_PLAN, we'll get in here without a backing info node; just work around it. */
  if (plan->info == NULL)
    {
      return;
    }
  env = (plan->info)->env;

  /* Now add in the costs for all of the subqueries. The cost of each evaluation is the fixed cost of the subquery
   * plus one trip through the result, i.e.,
   *
   * QO_PLAN_FIXED_COST(subplan) + QO_PLAN_ACCESS_COST(subplan)
   *
   * The cost info for the subplan has (probably) been kept in the XASL of the subquery, reachable from the original
   * select node (preserve_info ()).
   *
   * A pinned subquery is not evaluated for every scanned row: a term containing a subquery is never put on the
   * access predicate of the scan but on the if-predicate, which is evaluated only for the rows that survived the
   * access predicate. Multiply the cost by that estimated number of evaluations (see qo_plan_subquery_eval_rows ()).
   * A scan that stops at the LIMIT (limit_scan_fraction, CBRD-28111) evaluates it for the share of the rows it reads.
   */
  for (i = bitset_iterate (&(plan->subqueries), &iter); i != -1; i = bitset_next_member (&iter))
    {
      subq = &env->subqueries[i];
      query = subq->node;
      qo_plan_compute_subquery_cost (query, &subq_cpu_cost, &subq_io_cost);
      eval_rows = qo_plan_subquery_eval_rows (plan, i);

      plan->variable_cpu_cost += eval_rows * subq_cpu_cost * plan->limit_scan_fraction;
      plan->variable_io_cost += eval_rows * subq_io_cost * plan->limit_scan_fraction;
      if (plan->limit_scan_fraction < 1.0)
	{
	  plan->limit_whole_cpu_cost += eval_rows * subq_cpu_cost;
	  plan->limit_whole_io_cost += eval_rows * subq_io_cost;
	}
    }
}

/*
 * qo_term_is_evaluated_before () - Tells whether term1 is evaluated before term2 when both are AND-ed terms of the
 *				    same predicate
 *   return: true if term1 is evaluated first
 *   term1(in):
 *   term2(in):
 *
 * Note: This mirrors the ordering used by make_pred_from_bitset () in plan_generation.c, which is the order the
 *   terms of a predicate are evaluated in at run time (eval_pred () short-circuits an AND on the first false
 *   operand): pred_order desc, selectivity asc, rank asc, and finally the term index for a complete tie.
 */
static bool
qo_term_is_evaluated_before (QO_TERM * term1, QO_TERM * term2)
{
  if (QO_TERM_PRED_ORDER (term1) != QO_TERM_PRED_ORDER (term2))
    {
      return QO_TERM_PRED_ORDER (term1) > QO_TERM_PRED_ORDER (term2);
    }

  if (QO_TERM_SELECTIVITY (term1) != QO_TERM_SELECTIVITY (term2))
    {
      return QO_TERM_SELECTIVITY (term1) < QO_TERM_SELECTIVITY (term2);
    }

  if (QO_TERM_RANK (term1) != QO_TERM_RANK (term2))
    {
      return QO_TERM_RANK (term1) < QO_TERM_RANK (term2);
    }

  return QO_TERM_IDX (term1) < QO_TERM_IDX (term2);
}

/*
 * qo_plan_subquery_eval_rows () - Estimate how many times a pinned subquery is evaluated by the plan
 *   return: estimated number of evaluations (an expectation; may be fractional)
 *   plan(in): plan the subquery is pinned to
 *   subq_idx(in): index of the subquery in env->subqueries
 *
 * Note: The sarg terms of a scan are split by is_normal_access_term ()/is_normal_if_term () in plan_generation.c:
 *   a term containing a subquery (or of class QO_TC_OTHER) goes to the if-predicate, every other term to the access
 *   predicate of the scan (the after-join classes never reach a scan plan; they are listed here only to mirror
 *   is_normal_access_term ()). An OR-derived restriction that make_pred_from_plan () drops from the data filter
 *   (too expensive, or letting most rows through) is not evaluated at all and must not be counted either. The
 *   if-predicate is evaluated only for the rows that passed the access predicate, and its terms are AND-ed with
 *   short-circuit in the order given by qo_term_is_evaluated_before (). So the subquery term is evaluated for
 *   scan_rows * (selectivity of all access terms) * (selectivity of the if-predicate terms evaluated before it)
 *   rows. Neither the subquery term itself nor the if-predicate terms evaluated after it reduce the number of
 *   evaluations. The index range and key filter terms of an index scan are already reflected in scan_rows. For
 *   other plans, or when the subquery is not attached to a sarg term of this scan, it is assumed to be evaluated
 *   for every row of scan_rows.
 */
static double
qo_plan_subquery_eval_rows (QO_PLAN * plan, int subq_idx)
{
  QO_ENV *env;
  QO_TERM *term, *subq_term;
  BITSET_ITERATOR iter;
  double sel;
  int t;

  assert (plan->info != NULL);
  env = (plan->info)->env;

  if (plan->plan_type != QO_PLANTYPE_SCAN)
    {
      return (plan->info)->scan_rows;
    }

  /* find the sarg term of this scan which contains the subquery */
  subq_term = NULL;
  for (t = bitset_iterate (&(plan->sarged_terms), &iter); t != -1; t = bitset_next_member (&iter))
    {
      term = QO_ENV_TERM (env, t);
      if (BITSET_MEMBER (QO_TERM_SUBQUERIES (term), subq_idx))
	{
	  subq_term = term;
	  break;
	}
    }

  if (subq_term == NULL)
    {
      return (plan->info)->scan_rows;
    }

  /* rows reaching the subquery term = scan_rows * selectivity of the sarg terms evaluated before it */
  sel = 1.0;
  for (t = bitset_iterate (&(plan->sarged_terms), &iter); t != -1; t = bitset_next_member (&iter))
    {
      term = QO_ENV_TERM (env, t);
      if (term == subq_term || QO_IS_FAKE_TERM (term))
	{
	  continue;
	}

      /* dropped from the data filter by make_pred_from_plan (): not evaluated at the scan */
      if (QO_TERM_IS_FLAGED (term, QO_TERM_OR_DERIVED_EXPENSIVE)
	  || (QO_TERM_IS_FLAGED (term, QO_TERM_OR_DERIVED) && !QO_TERM_IS_FLAGED (term, QO_TERM_OR_DERIVED_ORIGIN)
	      && QO_TERM_SELECTIVITY (term) > 0.5))
	{
	  continue;
	}

      if (!bitset_is_empty (&(QO_TERM_SUBQUERIES (term))) || QO_TERM_CLASS (term) == QO_TC_OTHER)
	{
	  /* if-predicate term (is_normal_if_term ()): counts only if evaluated before the subquery term */
	  if (qo_term_is_evaluated_before (term, subq_term))
	    {
	      sel *= QO_TERM_SELECTIVITY (term);
	    }
	}
      else if (QO_TERM_CLASS (term) != QO_TC_AFTER_JOIN && QO_TERM_CLASS (term) != QO_TC_TOTALLY_AFTER_JOIN)
	{
	  /* access predicate term (is_normal_access_term ()): always evaluated before the if-predicate */
	  sel *= QO_TERM_SELECTIVITY (term);
	}
    }

  /* No lower bound: this is an expectation. Flooring it at one evaluation would charge the inner side of a
   * nested-loop join (scan_rows of 1 per probe) with a full evaluation per probe even when almost no probed row
   * reaches the subquery term.
   */
  return (plan->info)->scan_rows * sel;
}

/*
 * qo_plan_compute_subquery_cost () -
 *   return:
 *   subquery(in):
 *   subq_cpu_cost(in):
 *   subq_io_cost(in):
 */
static void
qo_plan_compute_subquery_cost (PT_NODE * subquery, double *subq_cpu_cost, double *subq_io_cost)
{
  XASL_NODE *xasl;
  double arg1_cpu_cost, arg1_io_cost, arg2_cpu_cost, arg2_io_cost;

  *subq_cpu_cost = *subq_io_cost = 0.0;	/* init */

  if (subquery == NULL)
    {
      /* This case is selected when a subquery wasn't optimized for some reason.
       * just take a guess. ---> NEED MORE CONSIDERATION
       */
      *subq_cpu_cost = 5.0;
      *subq_io_cost = 5.0;
      return;
    }

  switch (subquery->node_type)
    {
    case PT_SELECT:
      xasl = (XASL_NODE *) subquery->info.query.xasl;
      if (xasl != NULL && xasl->has_plan_cost)
	{
	  *subq_cpu_cost += xasl->plan_cpu_cost;
	  *subq_io_cost += xasl->plan_io_cost;
	}
      else
	{
	  /* it may be unknown error. just take a guess. ---> NEED MORE CONSIDERATION */
	  *subq_cpu_cost = 5.0;
	  *subq_io_cost = 5.0;
	}

      /* Here, GROUP BY and ORDER BY cost must be considered. ---> NEED MORE CONSIDERATION */
      /* ---> under construction <--- */
      break;

    case PT_UNION:
    case PT_INTERSECTION:
    case PT_DIFFERENCE:
      qo_plan_compute_subquery_cost (subquery->info.query.q.union_.arg1, &arg1_cpu_cost, &arg1_io_cost);
      qo_plan_compute_subquery_cost (subquery->info.query.q.union_.arg2, &arg2_cpu_cost, &arg2_io_cost);

      *subq_cpu_cost = arg1_cpu_cost + arg2_cpu_cost;
      *subq_io_cost = arg1_io_cost + arg2_io_cost;

      /* later, sort cost and result-set scan cost must be considered. ---> NEED MORE CONSIDERATION */
      /* ---> under construction <--- */
      break;

    default:
      /* it is unknown case. just take a guess. ---> NEED MORE CONSIDERATION */
      *subq_cpu_cost = 5.0;
      *subq_io_cost = 5.0;
      break;
    }

  return;
}

/*
 * qo_plan_compute_derived_join_cost () - the cost of joining the rows of a derived table, once it is built, to the
 *	outer rows: its rows written to a list file, and a nested-loop or a hash join reading them, the cheaper
 *   return: the cost
 *   outer_cardinality(in): the rows joined to the derived table
 *   derived_cardinality(in): the rows of the derived table
 *   projected_size(in): the size of a row of the derived table
 *
 * Note: costed as qo_sort_cost () writes a list file, qo_nljoin_cost () scans it for each outer row and
 *   qo_hjoin_cost () builds on it, without the partitions of a hash join larger than memory.  Keep it in sync with
 *   them.
 */
static double
qo_plan_compute_derived_join_cost (double outer_cardinality, double derived_cardinality, int projected_size)
{
  double derived_pages, list_cost, nljoin_cost, hjoin_cost;

  derived_pages = derived_cardinality * (double) projected_size / (double) IO_PAGESIZE;
  if (derived_pages < 1.0)
    {
      derived_pages = 1.0;
    }

  list_cost = TEMP_SETUP_COST + derived_cardinality * (double) QO_CPU_WEIGHT + derived_pages * QO_COST_SEQ_PAGE;

  /* the list file scanned for each outer row */
  nljoin_cost = outer_cardinality * derived_cardinality * (double) QO_CPU_WEIGHT;
  nljoin_cost += (outer_cardinality + SSCAN_DEFAULT_CARD) * derived_pages * QO_COST_SEQ_PAGE;

  /* the list file scanned once to build the hash table */
  hjoin_cost = derived_cardinality * (double) QO_CPU_WEIGHT + derived_pages * QO_COST_SEQ_PAGE;
  hjoin_cost += derived_cardinality * QO_CPU_WEIGHT * HJ_BUILD_CPU_OVERHEAD_FACTOR;
  hjoin_cost += outer_cardinality * QO_CPU_WEIGHT * HJ_PROBE_CPU_OVERHEAD_FACTOR;
  hjoin_cost += HJ_MEM_ALLOC_CONSTANT + derived_pages * QO_COST_SEQ_PAGE;

  return list_cost + MIN (nljoin_cost, hjoin_cost);
}

/*
 * qo_get_query_cost () - plan a select for its cost only, without its XASL
 *   return: false if the select has no plan
 *   parser(in):
 *   select_node(in): of PT_SELECT type
 *   cost(out): the cost of the plan, as qo_plan_compute_subquery_cost () counts it from its XASL; may be NULL
 *   cardinality(out): the rows the plan expects, as preserve_info () keeps them; may be NULL
 *   projected_size(out): the size of a result row; may be NULL
 */
static bool
qo_get_query_cost (PARSER_CONTEXT * parser, PT_NODE * select_node, double *cost, double *cardinality,
		   int *projected_size)
{
  QO_PLAN *plan;
  const unsigned save_system_generated_stmt = select_node->flag.is_system_generated_stmt;

  /* qo_env_new () dumps no plan of a system generated statement */
  select_node->flag.is_system_generated_stmt = 1;
  plan = qo_optimize_query (parser, select_node);
  if (plan == NULL && !pt_has_error (parser) && select_node->info.query.q.select.hint != PT_HINT_NONE)
    {
      /* retry ignoring only the join method hints that cannot be applied to their joins (CBRD-28089) */
      PT_SELECT_INFO_SET_FLAG (select_node, PT_SELECT_INFO_LENIENT_JOIN_HINT);
      plan = qo_optimize_query (parser, select_node);
      PT_SELECT_INFO_CLEAR_FLAG (select_node, PT_SELECT_INFO_LENIENT_JOIN_HINT);
    }
  select_node->flag.is_system_generated_stmt = save_system_generated_stmt;
  if (plan == NULL)
    {
      return false;
    }

  if (cost != NULL)
    {
      *cost = plan->fixed_cpu_cost + plan->fixed_io_cost + plan->variable_cpu_cost + plan->variable_io_cost;
    }
  if (cardinality != NULL)
    {
      *cardinality = (plan->info)->group_rows;
    }
  if (projected_size != NULL)
    {
      *projected_size = (plan->info)->projected_size;
    }
  qo_plan_discard (plan);

  return true;
}

/*
 * qo_plan_spec_rows () - the rows of a spec, under the conditions of the WHERE that read it alone
 *   return: the rows; -1.0 if not known
 *   parser(in):
 *   spec(in): a spec of the FROM
 *   from(in): the FROM the spec is in
 *   where(in): the conditions of the WHERE
 *
 * Note: the rows of its classes, as qo_add_node () counts them, are not known without their statistics (time stamp
 *   0).  Under the conditions they are the rows a plan of the spec alone expects; a condition reading another spec of
 *   the FROM is left out, and so is one with a subquery, and the ON of a join, parked in the WHERE with its location
 *   (qo_move_on_of_explicit_join_to_where ()).
 */
double
qo_plan_spec_rows (PARSER_CONTEXT * parser, PT_NODE * spec, PT_NODE * from, PT_NODE * where)
{
  PT_NODE *flat, *cnf, *save_next, *other, *query, *conds = NULL;
  SM_CLASS *smclass;
  double rows = 0.0, filtered_rows;
  UINTPTR ref;
  bool has_subquery;

  if (spec->info.spec.flat_entity_list == NULL || PT_SPEC_IS_DERIVED (spec) || PT_SPEC_IS_CTE (spec))
    {
      return -1.0;
    }

  for (flat = spec->info.spec.flat_entity_list; flat != NULL; flat = flat->next)
    {
      smclass = (flat->info.name.db_object != NULL) ? sm_get_class_with_statistics (flat->info.name.db_object) : NULL;
      if (smclass == NULL || STATS_CLASS_TIME_STAMP (smclass->stats) == 0)
	{
	  return -1.0;
	}
      rows += (double) smclass->stats->heap_num_objects;
    }

  for (cnf = where; cnf != NULL; cnf = cnf->next)
    {
      if ((cnf->node_type == PT_EXPR && cnf->info.expr.location != 0)
	  || (cnf->node_type == PT_VALUE && cnf->info.value.location != 0))
	{
	  continue;
	}

      save_next = cnf->next;
      cnf->next = NULL;
      for (other = from; other != NULL; other = other->next)
	{
	  if (other == spec)
	    {
	      continue;
	    }
	  ref = other->info.spec.id;
	  (void) parser_walk_tree (parser, cnf, pt_is_spec_referenced, &ref, pt_continue_walk, NULL);
	  if (ref == 0)
	    {
	      break;
	    }
	}
      has_subquery = false;
      (void) parser_walk_tree (parser, cnf, pt_check_subquery_pre, NULL, pt_check_subquery_post, &has_subquery);
      cnf->next = save_next;
      if (other == NULL && !has_subquery)
	{
	  conds = parser_append_node (parser_copy_tree (parser, cnf), conds);
	}
    }
  if (conds == NULL)
    {
      return rows;
    }

  query = parser_new_node (parser, PT_SELECT);
  if (query == NULL)
    {
      parser_free_tree (parser, conds);
      PT_INTERNAL_ERROR (parser, "allocate new node");
      return -1.0;
    }
  query->info.query.q.select.list = pt_make_integer_value (parser, 1);
  query->info.query.q.select.from = parser_copy_tree (parser, spec);
  query->info.query.q.select.where = conds;
  if (query->info.query.q.select.list == NULL || query->info.query.q.select.from == NULL)
    {
      parser_free_tree (parser, query);
      PT_INTERNAL_ERROR (parser, "allocate new node");
      return -1.0;
    }

  /* remove outer join info, which is included in the spec too */
  query->info.query.q.select.from->info.spec.join_type = PT_JOIN_NONE;

  if (qo_get_query_cost (parser, query, NULL, &filtered_rows, NULL) && filtered_rows < rows)
    {
      rows = filtered_rows;
    }
  parser_free_tree (parser, query);

  return rows;
}

/*
 * qo_prefer_correlated_subquery () - whether to run a correlated subquery over several tables for each outer row
 *	rather than build once the uncorrelated derived table it would be unnested into and join it to the outer
 *	rows: so when the former costs far less (CBRD-27929)
 *   return: true if so; false also when either has no plan
 *   parser(in):
 *   outer_cardinality(in): the outer rows the subquery is run for
 *   subquery(in): the subquery as it is run for each outer row
 *   derived_table(in): the derived table the subquery would be unnested into
 *
 * Note: the subquery is costed as qo_plan_compute_cost () costs a correlated subquery, its evaluations times its
 *   cost, the derived table by its plan and qo_plan_compute_derived_join_cost ().
 */
bool
qo_prefer_correlated_subquery (PARSER_CONTEXT * parser, double outer_cardinality, PT_NODE * subquery,
			       PT_NODE * derived_table)
{
  double subq_cost, join_cost, derived_cardinality;
  int projected_size;

  if (!qo_get_query_cost (parser, derived_table, &join_cost, &derived_cardinality, &projected_size)
      || !qo_get_query_cost (parser, subquery, &subq_cost, NULL, NULL))
    {
      return false;
    }
  join_cost += qo_plan_compute_derived_join_cost (outer_cardinality, derived_cardinality, projected_size);

  return outer_cardinality * subq_cost * SEMI_ANTI_SUBQUERY_COST_RATIO < join_cost;
}

/*
 * qo_walk_plan_tree () - applies a callback to every plan in a plan tree
 *                        and stops on errors
 *   return:  the error of the first callback function that returns something
 *            other than NO_ERROR, or NO_ERROR.
 *   plan(in): the root of the plan tree to walk
 *   f(in): functor (callback) to apply to each non-null plan
 *   arg(in/out): argument to be used liberally by the callback
 */
static int
qo_walk_plan_tree (QO_PLAN * plan, QO_WALK_FUNCTION f, void *arg)
{
  int ret = NO_ERROR;

  if (!plan)
    {
      return NO_ERROR;
    }

  switch (plan->plan_type)
    {
    case QO_PLANTYPE_SCAN:
      return f (plan, arg);

    case QO_PLANTYPE_FOLLOW:
      return qo_walk_plan_tree (plan->plan_un.follow.head, f, arg);

    case QO_PLANTYPE_SORT:
      return qo_walk_plan_tree (plan->plan_un.sort.subplan, f, arg);

    case QO_PLANTYPE_JOIN:
      ret = qo_walk_plan_tree (plan->plan_un.join.outer, f, arg);
      if (ret != NO_ERROR)
	{
	  return ret;
	}

      return qo_walk_plan_tree (plan->plan_un.join.inner, f, arg);

    default:
      return ER_FAILED;
    }
}

/*
 * qo_check_groupby_iscan () - qo_walk_plan_tree () function that fails on a full index scan generated for the GROUP BY
 *			       order (QO_SCANMETHOD_INDEX_GROUPBY_SCAN) other than the one that drives the GROUP BY skip
 *   return: NO_ERROR or ER_FAILED
 *   plan(in): a scan of the plan tree
 *   arg(in): the scan that drives the GROUP BY skip of a join, or NULL
 *
 * Note: such a scan is kept below a join only to drive its GROUP BY skip (qo_check_plan_on_info ()); anywhere else it
 *	 reads the whole index for an order nothing uses (CBRD-27685)
 */
static int
qo_check_groupby_iscan (QO_PLAN * plan, void *arg)
{
  return (qo_is_iscan_from_groupby (plan) && plan != (QO_PLAN *) arg) ? ER_FAILED : NO_ERROR;
}

/*
 * qo_set_use_desc () - sets certain plans' use_descending index flag
 *
 * return: NO_ERROR
 * plan(in):
 *
 * note: the function only cares about index scans and skips other plan types
 */
static void
qo_set_use_desc (QO_PLAN * plan)
{
  switch (plan->plan_type)
    {
    case QO_PLANTYPE_SCAN:
      if (((qo_is_iscan (plan) || qo_is_iscan_from_groupby (plan))
	   && plan->plan_un.scan.index->head->groupby_skip == true)
	  || ((qo_is_iscan (plan) || qo_is_iscan_from_orderby (plan))
	      && plan->plan_un.scan.index->head->orderby_skip == true))
	{
	  plan->plan_un.scan.index->head->use_descending = true;
	}
      break;

    case QO_PLANTYPE_SORT:
      qo_set_use_desc (plan->plan_un.sort.subplan);
      break;

    case QO_PLANTYPE_JOIN:
      qo_set_use_desc (plan->plan_un.join.outer);
      break;

    case QO_PLANTYPE_FOLLOW:
      qo_set_use_desc (plan->plan_un.follow.head);
      break;

    default:
      break;
    }
}

/*
 * qo_unset_multi_range_optimization () - set all multi_range_opt flags
 *					  on all indexes to false
 *
 * return    : NO_ERROR
 * plan (in) : current plan
 * arg (in)  : not used
 */
static int
qo_unset_multi_range_optimization (QO_PLAN * plan, void *arg)
{
  if (plan->multi_range_opt_use == PLAN_MULTI_RANGE_OPT_NO)
    {
      /* nothing to do */
      return NO_ERROR;
    }

  /* set multi_range_opt to false */
  plan->multi_range_opt_use = PLAN_MULTI_RANGE_OPT_NO;

  if (qo_is_index_mro_scan (plan))
    {
      QO_INDEX_ENTRY *index_entryp;

      index_entryp = plan->plan_un.scan.index->head;

      /* multi_range_opt may have set the descending order on index */
      if (index_entryp->use_descending)
	{
	  /* if descending order is hinted or if skip order by / skip group by are true, leave the index as descending */
	  if (((plan->info->env->pt_tree->info.query.q.select.hint & PT_HINT_USE_IDX_DESC) == 0)
	      && !index_entryp->groupby_skip && !index_entryp->orderby_skip)
	    {
	      /* set use_descending to false */
	      index_entryp->use_descending = false;
	    }
	}
    }

  return NO_ERROR;
}

/*
 * qo_set_sort_limit_use_desc () - set the index scan of a SORT-LIMIT plan descending when only its reversed key order
 *   covers the ORDER BY
 *   return: void
 *   plan(in): the chosen plan
 *
 * Reason:
 *   - A SORT-LIMIT plan that skips its sort takes its first rows in key order wherever it stands in the plan
 *     (add_sort_spec ()).
 *   - qo_set_use_desc () decides the direction only when the top plan reads its rows in the order of that scan.
 */
static void
qo_set_sort_limit_use_desc (QO_PLAN * plan)
{
  QO_ENV *env = plan->info->env;
  QO_PLAN *subplan;
  PT_NODE *sort_list;
  bool is_index_w_prefix;

  switch (plan->plan_type)
    {
    case QO_PLANTYPE_FOLLOW:
      qo_set_sort_limit_use_desc (plan->plan_un.follow.head);
      break;

    case QO_PLANTYPE_JOIN:
      qo_set_sort_limit_use_desc (plan->plan_un.join.outer);
      qo_set_sort_limit_use_desc (plan->plan_un.join.inner);
      break;

    case QO_PLANTYPE_SORT:
      subplan = plan->plan_un.sort.subplan;
      if (plan->plan_un.sort.sort_type != SORT_LIMIT || !(qo_is_iscan (subplan) || qo_is_iscan_from_orderby (subplan))
	  || (subplan->skip_orderby_opt != QO_PLAN_SKIP_ORDERBY_USE
	      && subplan->skip_orderby_opt != QO_PLAN_SKIP_ORDERBY_CAN_USE))
	{
	  qo_set_sort_limit_use_desc (subplan);
	  break;
	}

      sort_list = qo_plan_compute_iscan_sort_list (subplan, NULL, &is_index_w_prefix, false);
      if (sort_list != NULL && !pt_sort_spec_cover (sort_list, QO_ENV_PT_TREE (env)->info.query.order_by))
	{
	  subplan->plan_un.scan.index->head->use_descending = true;
	}
      parser_free_tree (QO_ENV_PARSER (env), sort_list);
      break;

    default:
      break;
    }
}

/*
 * qo_set_orderby_skip () - sets certain plans' orderby_skip index flag to the
 *                          boolean value given in *arg.
 *
 * return: NO_ERROR
 * plan(in):
 * arg(in): will be cast to bool* and its values used to set
 *          the orderby_skip property
 * note: the function only cares about index scans and skips other plan types
 */
static int
qo_set_orderby_skip (QO_PLAN * plan, void *arg)
{
  if (qo_is_iscan (plan) || qo_is_iscan_from_orderby (plan))
    {
      bool yn = *((bool *) arg);
      plan->plan_un.scan.index->head->orderby_skip = yn;
      plan->skip_orderby_opt = (yn) ? QO_PLAN_SKIP_ORDERBY_USE : plan->skip_orderby_opt;
    }

  return NO_ERROR;
}

static int
qo_unset_hint_use_desc_idx (QO_PLAN * plan, void *arg)
{
  if (qo_is_interesting_order_scan (plan))
    {
      if (plan->plan_un.scan.index && plan->plan_un.scan.index->head)
	{
	  if (plan->plan_un.scan.index->head->use_descending)
	    {
	      /* We no longer need to set the USE_DESC_IDX hint if the planner wants a descending index, because the
	       * requirement is copied to each scan_ptr's index info at XASL generation.
	       * plan->info->env->pt_tree->info.query.q.select.hint |= PT_HINT_USE_IDX_DESC;
	       */
	    }
	  else if (plan->plan_un.scan.index->head->orderby_skip || plan->plan_un.scan.index->head->groupby_skip
		   || qo_is_index_mro_scan (plan))
	    {
	      /* the plan skips a sort because the forward scan gives its order; the hint would reverse the scan and the
	       * rows would come in the opposite order */
	      if (plan->info->env != NULL)
		{
		  plan->info->env->pt_tree->info.query.q.select.hint &= ~PT_HINT_USE_IDX_DESC;
		}
	    }
	}
    }

  return NO_ERROR;
}

/*
 * qo_validate_indexes_for_orderby () - wrapper function for
 *					qo_validate_index_for_sort
 *                                      used with qo_walk_plan_tree.
 * return: NO_ERROR or ER_FAILED if the wrapped function returns false
 * plan(in):
 * arg(in): not used, must be NULL
 */
static int
qo_validate_indexes_for_orderby (QO_PLAN * plan, void *arg)
{
  if (qo_is_iscan_from_orderby (plan))
    {
      if (!qo_validate_index_for_sort (plan->info->env, plan->plan_un.scan.index, SORT_ORDERBY))
	{
	  return ER_FAILED;
	}
    }

  return NO_ERROR;
}

/*
 * qo_top_plan_new () -
 *   return:
 *   plan(in):
 */
static QO_PLAN *
qo_top_plan_new (QO_PLAN * plan)
{
  QO_ENV *env;
  PT_NODE *tree, *group_by, *order_by, *orderby_for;
  bool ordbynum_flag = false;
  PT_MISC_TYPE all_distinct;
  PARSER_CONTEXT *parser;

  if (plan == NULL || plan->top_rooted)
    {
      return plan;		/* is already top-level plan - OK */
    }

  if (plan->info == NULL	/* worst plan */
      || (env = (plan->info)->env) == NULL || bitset_cardinality (&((plan->info)->nodes)) < env->Nnodes
      || /* sub-plan */ (tree = QO_ENV_PT_TREE (env)) == NULL
      || (parser = QO_ENV_PARSER (env)) == NULL)
    {
      return plan;		/* do nothing */
    }

  QO_ASSERT (env, tree->node_type == PT_SELECT);

  plan->top_rooted = true;	/* mark as top-level plan */

  if (pt_is_single_tuple (QO_ENV_PARSER (env), tree))
    {				/* one tuple plan */
      return plan;		/* do nothing */
    }

  if (qo_plan_multi_range_opt (plan))
    {
      /* already found out that multi range optimization can be applied on current plan, skip any other checks */
      return plan;
    }

  all_distinct = tree->info.query.all_distinct;
  group_by = tree->info.query.q.select.group_by;
  order_by = tree->info.query.order_by;
  orderby_for = tree->info.query.orderby_for;

  if (order_by)
    {
      (void) parser_walk_leaves (parser, tree, pt_check_orderbynum_pre, NULL, pt_check_orderbynum_post, &ordbynum_flag);
    }

  if (group_by || (all_distinct == PT_DISTINCT || order_by))
    {

      bool groupby_skip, orderby_skip, mjoin_orderby_skip, is_index_w_prefix;
      bool found_instnum;
      int t;

      groupby_skip = orderby_skip = mjoin_orderby_skip = false;	/* init */

      found_instnum = false;
      for (t = 0; t < (signed) plan->info->planner->T; t++)
	{
	  if (QO_TERM_CLASS (&plan->info->planner->term[t]) == QO_TC_TOTALLY_AFTER_JOIN)
	    {
	      found_instnum = true;
	      break;
	    }
	}

      plan->iscan_sort_list = qo_plan_compute_iscan_sort_list (plan, NULL, &is_index_w_prefix, false);

      /* GROUP BY */
      if (group_by)
	{
	  PT_NODE *group_sort_list = NULL;

	  group_sort_list = qo_plan_compute_iscan_sort_list (plan, group_by, &is_index_w_prefix, false);

	  if (group_sort_list)
	    {
	      /* a prefix index orders only the key prefix: its keys do not separate the groups (as ORDER BY below) */
	      if (tree->info.query.q.select.connect_by || found_instnum /* && found_grpynum */  || is_index_w_prefix)
		{
		  ;		/* give up */
		}
	      else
		{
		  groupby_skip = (qo_plan_order_iss_direction (plan) != PT_HINT_INDEX_SS_DESC
				  && pt_sort_spec_cover_groupby (parser, group_sort_list, group_by, tree));

		  /* if index plan and can't skip group by, we search that maybe a descending scan can be used. */
		  if (qo_is_interesting_order_scan (plan) && !groupby_skip)
		    {
		      groupby_skip = qo_check_groupby_skip_descending (plan, group_sort_list);

		      if (groupby_skip)
			{
			  plan->use_iscan_descending = true;
			}
		    }
		}

	      parser_free_node (parser, group_sort_list);
	    }

	  if (groupby_skip && plan->plan_type == QO_PLANTYPE_JOIN && qo_groupby_skip_driving_scan (plan) == NULL)
	    {
	      /* the order of a join other than nested loops is not kept: it sorts, and pays the sort (CBRD-27685,
	       * CBRD-27187) */
	      groupby_skip = false;
	    }

	  if (groupby_skip)
	    {
	      QO_PLAN *driving = qo_groupby_skip_driving_scan (plan);

	      if (driving == NULL)
		{
		  /* a plan that is neither a scan nor a join keeps its plan as before, except that a full index scan
		   * generated for the GROUP BY order (qo_check_plan_on_info ()) has nothing to give it */
		  if (qo_walk_plan_tree (plan, qo_check_groupby_iscan, NULL) != NO_ERROR)
		    {
		      qo_worst_cost (plan);
		      return plan;
		    }
		}
	      /* if the plan is index_groupby, we validate the plan */
	      else if ((qo_is_iscan_from_groupby (driving) || qo_is_iscan_from_orderby (driving))
		       && !qo_validate_index_for_sort (plan->info->env, driving->plan_un.scan.index, SORT_GROUPBY))
		{
		  /* drop the plan if it wasn't validated */
		  qo_worst_cost (plan);
		  return plan;
		}
	      /* if all goes well, we have an indexed plan with group by skip! */
	      else if (driving == plan && plan->plan_un.scan.index)
		{
		  plan->plan_un.scan.index->head->groupby_skip = true;
		  plan->groupby_skip_scan = true;
		}
	      else if (driving != plan && driving->plan_un.scan.index)
		{
		  if (qo_walk_plan_tree (plan, qo_check_groupby_iscan, driving) != NO_ERROR)
		    {
		      qo_worst_cost (plan);
		      return plan;
		    }
		  /* the index entry is shared with the plans this join competes with: it is marked when the join is
		   * chosen (qo_planner_search ()) */
		  plan->groupby_skip_join = true;
		}
	    }
	  else
	    {
	      if (plan->iscan_sort_list)
		{
		  parser_free_tree (parser, plan->iscan_sort_list);
		  plan->iscan_sort_list = NULL;
		}

	      /* if the order by is not skipped we drop the plan because it didn't helped us. A join over a full index
	       * scan generated for the GROUP BY order is dropped only when the scan is priced as stopping at the LIMIT
	       * groups (CBRD-27685), which a join that does not skip reads whole; without a LIMIT it is priced whole and
	       * the join sorts, as when it is the only plan of its node under USING INDEX (CBRD-27187) */
	      if (qo_is_iscan_from_groupby (plan) || qo_is_iscan_from_orderby (plan)
		  || (plan->plan_type == QO_PLANTYPE_JOIN && plan->info->planner->groupby_limit_groups > 0.0
		      && qo_walk_plan_tree (plan, qo_check_groupby_iscan, NULL) != NO_ERROR))
		{
		  qo_worst_cost (plan);
		  return plan;
		}

	      plan = qo_sort_new (plan, QO_UNORDERED, SORT_GROUPBY);
	      assert (plan->iscan_sort_list == NULL);
	    }
	}

      /* DISTINCT, ORDER BY */
      if (all_distinct == PT_DISTINCT || order_by)
	{
	  if (plan->iscan_sort_list)
	    {			/* need to check */
	      if (all_distinct == PT_DISTINCT)
		{
		  ;		/* give up */
		}
	      else
		{		/* non distinct */
		  if (group_by)
		    {
		      /* we already removed covered ORDER BY in reduce_order_by(). so is not covered ordering */
		      ;		/* give up; DO NOT DELETE ME - need future work */
		    }
		  else
		    {		/* non group_by */
		      if (found_instnum && (orderby_for || ordbynum_flag))
			{
			  /* at here, we can not merge orderby_num pred with inst_num pred */
			  ;	/* give up; DO NOT DELETE ME - need future work */
			}
		      else if (!is_index_w_prefix && !tree->info.query.q.select.connect_by
			       && !pt_has_analytic (parser, tree))
			{
			  orderby_skip = (qo_plan_order_iss_direction (plan) != PT_HINT_INDEX_SS_DESC
					  && pt_sort_spec_cover (plan->iscan_sort_list, order_by));

			  /* try using a reverse scan; not under a merge join that reads an index scan in ascending order */
			  if (!orderby_skip && !qo_plan_has_sorted_mjoin_input (plan))
			    {
			      orderby_skip = qo_check_orderby_skip_descending (plan);

			      if (orderby_skip)
				{
				  plan->use_iscan_descending = true;
				}
			    }
			}
		    }
		}
	    }

	  if (orderby_skip)
	    {
	      if (qo_is_iscan_from_groupby (plan))
		{
		  /* group by skipping plan and we have order by skip -> drop */
		  qo_worst_cost (plan);
		  return plan;
		}

	      if (orderby_for)
		{		/* apply inst_num filter */
		  ;		/* DO NOT DELETE ME - need future work */
		}

	      /* validate the index orderby plan or subplans */
	      if (qo_walk_plan_tree (plan, qo_validate_indexes_for_orderby, NULL) != NO_ERROR)
		{
		  /* drop the plan if it wasn't validated */
		  qo_worst_cost (plan);
		  return plan;
		}

	      /* if all goes well, we have an indexed plan with order by skip: set the flag to all suitable subplans */
	      {
		bool yn = true;
		qo_walk_plan_tree (plan, qo_set_orderby_skip, &yn);
		/* and on the top plan itself, which a join is not: the chosen plan marks the index entries again
		 * (qo_search_planner ()) */
		plan->skip_orderby_opt = QO_PLAN_SKIP_ORDERBY_USE;
	      }

	      if (plan->need_final_sort)
		{
		  /*
		   * orderby_skip was accepted because the outermost index scan returns rows in ORDER BY order,
		   * but a hash join, a merge join that re-sorts its outer or an NL join whose inner is read class by
		   * class (see qo_join_new) loses that order.
		   * Append a SORT_ORDERBY plan so that the subplans can keep the order by skip.
		   */
		  plan = qo_sort_new (plan, QO_UNORDERED, SORT_ORDERBY);
		}
	    }
	  else
	    {
	      if (!groupby_skip && plan->iscan_sort_list)
		{
		  parser_free_tree (parser, plan->iscan_sort_list);
		  plan->iscan_sort_list = NULL;
		}

	      /* if the order by is not skipped we drop the plan because it didn't helped us */
	      if (qo_is_iscan_from_orderby (plan))
		{
		  qo_worst_cost (plan);
		  return plan;
		}

	      if (prm_get_bool_value (PRM_ID_OPTIMIZER_ENABLE_MERGE_JOIN) && all_distinct != PT_DISTINCT
		  && group_by == NULL && !(found_instnum && (orderby_for || ordbynum_flag))
		  && !tree->info.query.q.select.connect_by && !pt_has_analytic (parser, tree))
		{
		  plan->iscan_sort_list = qo_plan_compute_mjoin_sort_list (plan, order_by);
		  mjoin_orderby_skip = pt_sort_spec_cover (plan->iscan_sort_list, order_by);
		  if (!mjoin_orderby_skip && plan->iscan_sort_list != NULL)
		    {
		      parser_free_tree (parser, plan->iscan_sort_list);
		      plan->iscan_sort_list = NULL;
		    }
		}

	      if (mjoin_orderby_skip)
		{
		  /* a merge join already returns the rows in ORDER BY order */
		  plan->need_final_sort = false;
		}
	      else
		{
		  plan = qo_sort_new (plan, QO_UNORDERED, all_distinct == PT_DISTINCT ? SORT_DISTINCT : SORT_ORDERBY);
		}
	    }
	}
    }

  return plan;
}

/*
 * qo_generic_walk () -
 *   return:
 *   plan(in):
 *   child_fn(in):
 *   child_data(in):
 *   parent_fn(in):
 *   parent_data(in):
 */
static void
qo_generic_walk (QO_PLAN * plan, void (*child_fn) (QO_PLAN *, void *), void *child_data,
		 void (*parent_fn) (QO_PLAN *, void *), void *parent_data)
{
  if (parent_fn)
    {
      (*parent_fn) (plan, parent_data);
    }
}

/*
 * qo_plan_print_sort_spec_helper () -
 *   return:
 *   list(in):
 *   f(in):
 *   howfar(in):
 */
static void
qo_plan_print_sort_spec_helper (PT_NODE * list, bool is_iscan_asc, FILE * f, int howfar)
{
  const char *prefix;
  bool is_sort_spec_asc = true;

  if (list == NULL)
    {
      return;
    }

  fprintf (f, "\n" INDENTED_TITLE_FMT, (int) howfar, ' ', "sort:  ");

  prefix = "";
  for (; list; list = list->next)
    {
      if (list->info.sort_spec.pos_descr.pos_no < 1)
	{			/* useless from here */
	  break;
	}
      fputs (prefix, f);

      if (list->info.sort_spec.asc_or_desc == PT_ASC)
	{
	  is_sort_spec_asc = true;
	}
      else
	{
	  is_sort_spec_asc = false;
	}

      fprintf (f, "%d %s", list->info.sort_spec.pos_descr.pos_no, (is_sort_spec_asc == is_iscan_asc) ? "asc" : "desc");

      if (TP_TYPE_HAS_COLLATION (TP_DOMAIN_TYPE (list->info.sort_spec.pos_descr.dom))
	  && TP_DOMAIN_COLLATION (list->info.sort_spec.pos_descr.dom) != LANG_SYS_COLLATION
	  && TP_DOMAIN_COLLATION_FLAG (list->info.sort_spec.pos_descr.dom) != TP_DOMAIN_COLL_LEAVE)
	{
	  fprintf (f, " collate %s",
		   lang_get_collation_name (TP_DOMAIN_COLLATION (list->info.sort_spec.pos_descr.dom)));
	}
      prefix = ", ";
    }
}

/*
 * qo_plan_print_sort_spec () -
 *   return:
 *   plan(in):
 *   f(in):
 *   howfar(in):
 */
static void
qo_plan_print_sort_spec (QO_PLAN * plan, FILE * f, int howfar)
{
  bool is_iscan_asc = true;

  if (plan->top_rooted != true)
    {				/* check for top level plan */
      return;
    }

  is_iscan_asc = plan->use_iscan_descending ? false : true;

  qo_plan_print_sort_spec_helper (plan->iscan_sort_list, is_iscan_asc, f, howfar);

  if (plan->plan_type == QO_PLANTYPE_SORT)
    {
      QO_ENV *env;
      PT_NODE *tree;

      env = (plan->info)->env;
      if (env == NULL)
	{
	  assert (false);
	  return;		/* give up */
	}
      tree = QO_ENV_PT_TREE (env);
      if (tree == NULL)
	{
	  assert (false);
	  return;		/* give up */
	}

      if (plan->plan_un.sort.sort_type == SORT_GROUPBY && tree->node_type == PT_SELECT)
	{
	  qo_plan_print_sort_spec_helper (tree->info.query.q.select.group_by, true, f, howfar);
	}

      if ((plan->plan_un.sort.sort_type == SORT_DISTINCT || plan->plan_un.sort.sort_type == SORT_ORDERBY)
	  && PT_IS_QUERY (tree))
	{
	  qo_plan_print_sort_spec_helper (tree->info.query.order_by, true, f, howfar);
	}
    }
}

/*
 * qo_plan_print_costs () -
 *   return:
 *   plan(in):
 *   f(in):
 *   howfar(in):
 */
static void
qo_plan_print_costs (QO_PLAN * plan, FILE * f, int howfar, bool parallel_scan)
{
  double fixed = plan->fixed_cpu_cost + plan->fixed_io_cost;
  double variable = plan->variable_cpu_cost + plan->variable_io_cost;

  if (parallel_scan)
    {
      /* the cost the parent join charged for this scan (qo_join_input_factor ()) */
      variable /= qo_parallel_cost_divisor (plan);
    }
  double card = (plan->plan_type == QO_PLANTYPE_JOIN && QO_IS_NL_JOIN (plan) && plan->limit_nljoin_guessed_card > 0)
    ? plan->limit_nljoin_guessed_card : (plan->info)->cardinality;

  fprintf (f, "\n" INDENTED_TITLE_FMT "%.0f card %.0f", (int) howfar, ' ', "cost:", fixed + variable, card);

#if TEST_DUMP_PLAN_SCAN_COST
  fprintf (f, "\n" INDENTED_TITLE_FMT "%.0f expected %.0f scan %.0f total %.0f group %.0f hit_prob %.5f", (int) howfar,
	   ' ', "cost:", fixed + variable, (plan->info)->cardinality, (plan->info)->scan_rows, (plan->info)->total_rows,
	   (plan->info)->group_rows, (plan->info)->hit_prob);
#endif /* TEST_DUMP_PLAN_SCAN_COST */
}


/*
 * qo_plan_print_projected_segs () -
 *   return:
 *   plan(in):
 *   f(in):
 *   howfar(in):
 */
static void
qo_plan_print_projected_segs (QO_PLAN * plan, FILE * f, int howfar)
{
  int sx;
  const char *prefix = "";
  BITSET_ITERATOR si;

  if (!((plan->info)->env->dump_enable))
    {
      return;
    }

  fprintf (f, "\n" INDENTED_TITLE_FMT, (int) howfar, ' ', "segs:");
  for (sx = bitset_iterate (&((plan->info)->projected_segs), &si); sx != -1; sx = bitset_next_member (&si))
    {
      fputs (prefix, f);
      qo_seg_fprint (&(plan->info)->env->segs[sx], f);
      prefix = ", ";
    }
}


/*
 * qo_plan_print_sarged_terms () -
 *   return:
 *   plan(in):
 *   f(in):
 *   howfar(in):
 */
static void
qo_plan_print_sarged_terms (QO_PLAN * plan, FILE * f, int howfar)
{
  if (!bitset_is_empty (&(plan->sarged_terms)))
    {
      fprintf (f, "\n" INDENTED_TITLE_FMT, (int) howfar, ' ', "sargs:");
      qo_termset_fprint ((plan->info)->env, &plan->sarged_terms, f);
    }
}

/*
 * qo_plan_print_outer_join_terms () -
 *   return:
 *   plan(in):
 *   f(in):
 *   howfar(in):
 */
static void
qo_plan_print_outer_join_terms (QO_PLAN * plan, FILE * f, int howfar)
{
  if (!bitset_is_empty (&(plan->plan_un.join.during_join_terms)))
    {
      fprintf (f, "\n" INDENTED_TITLE_FMT, (int) howfar, ' ', "during:");
      qo_termset_fprint ((plan->info)->env, &(plan->plan_un.join.during_join_terms), f);
    }
  if (!bitset_is_empty (&(plan->plan_un.join.after_join_terms)))
    {
      fprintf (f, "\n" INDENTED_TITLE_FMT, (int) howfar, ' ', "after:");
      qo_termset_fprint ((plan->info)->env, &(plan->plan_un.join.after_join_terms), f);
    }
}


/*
 * qo_plan_print_subqueries () -
 *   return:
 *   plan(in):
 *   f(in):
 *   howfar(in):
 */
static void
qo_plan_print_subqueries (QO_PLAN * plan, FILE * f, int howfar)
{
  if (!bitset_is_empty (&(plan->subqueries)))
    {
      fprintf (f, "\n" INDENTED_TITLE_FMT, (int) howfar, ' ', "subqs: ");
      bitset_print (&(plan->subqueries), f);
    }
}

/*
 * qo_plan_print_analytic_eval () - print evaluation order of analytic
 *				    functions
 *   return:
 *   plan(in):
 *   f(in):
 *   howfar(in):
 */
static void
qo_plan_print_analytic_eval (QO_PLAN * plan, FILE * f, int howfar)
{
  ANALYTIC_EVAL_TYPE *eval;
  ANALYTIC_TYPE *func;
  SORT_LIST *sort;
  int i, j, k;
  char buf[32];

  if (plan->analytic_eval_list != NULL)
    {
      fprintf (f, "\n\nAnalytic functions:");

      /* list functions */
      for (i = 0, k = 0, eval = plan->analytic_eval_list; eval != NULL; eval = eval->next, k++)
	{
	  /* run info */
	  sprintf (buf, "run[%d]: ", k);
	  fprintf (f, "\n" INDENTED_TITLE_FMT, (int) howfar, ' ', buf);
	  fprintf (f, "sort with key (");

	  /* eval sort list */
	  for (sort = eval->sort_list; sort != NULL; sort = sort->next)
	    {
	      fprintf (f, SORT_SPEC_FMT (sort));
	      if (sort->next != NULL)
		{
		  fputs (", ", f);
		}
	    }
	  fputs (")", f);

	  for (func = eval->head; func != NULL; func = func->next, i++)
	    {
	      /* func info */
	      fprintf (f, "\n" INDENTED_TITLE_FMT, (int) howfar, ' ', "");
	      fprintf (f, "func[%d]: ", i);
	      fputs (fcode_get_lowercase_name (func->function), f);

	      /* func partition by */
	      fputs (" partition by (", f);
	      for (sort = eval->sort_list, j = func->sort_prefix_size; sort != NULL && j > 0; sort = sort->next, j--)
		{
		  fprintf (f, SORT_SPEC_FMT (sort));
		  if (sort->next != NULL && j != 1)
		    {
		      fputs (", ", f);
		    }
		}

	      /* func order by */
	      fputs (") order by (", f);
	      for (j = func->sort_list_size - func->sort_prefix_size; sort != NULL && j > 0; sort = sort->next, j--)
		{
		  fprintf (f, SORT_SPEC_FMT (sort));
		  if (sort->next != NULL && j != 1)
		    {
		      fputs (", ", f);
		    }
		}
	      fputs (")", f);
	    }
	}
    }
}

/*
 * qo_scan_new () -
 *   return:
 *   info(in):
 *   node(in):
 *   scan_method(in):
 */
static QO_PLAN *
qo_scan_new (QO_INFO * info, QO_NODE * node, QO_SCANMETHOD scan_method)
{
  QO_PLAN *plan;

  plan = qo_plan_malloc (info->env);
  if (plan == NULL)
    {
      return NULL;
    }

  plan->info = info;
  plan->refcount = 0;
  plan->top_rooted = false;
  plan->well_rooted = true;
  plan->iscan_sort_list = NULL;
  plan->analytic_eval_list = NULL;
  plan->plan_type = QO_PLANTYPE_SCAN;
  plan->order = QO_UNORDERED;

  plan->plan_un.scan.scan_method = scan_method;
  plan->plan_un.scan.node = node;

  bitset_assign (&(plan->sarged_terms), &(QO_NODE_SARGS (node)));

  bitset_assign (&(plan->subqueries), &(QO_NODE_SUBQUERIES (node)));
  bitset_init (&(plan->plan_un.scan.terms), info->env);
  bitset_init (&(plan->plan_un.scan.kf_terms), info->env);
  bitset_init (&(plan->plan_un.scan.hash_terms), info->env);
  plan->plan_un.scan.index_equi = false;
  plan->plan_un.scan.index_cover = false;
  plan->plan_un.scan.index_iss = false;
  plan->plan_un.scan.iss_ncols = 0;
  plan->plan_un.scan.index_loose = false;
  plan->plan_un.scan.bitmap_heap = false;
  plan->plan_un.scan.index = NULL;

  plan->multi_range_opt_use = PLAN_MULTI_RANGE_OPT_NO;
  bitset_init (&(plan->plan_un.scan.multi_col_range_segs), info->env);

  return plan;
}


/*
 * qo_scan_free () -
 *   return:
*   plan(in):
 */
static void
qo_scan_free (QO_PLAN * plan)
{
  bitset_delset (&(plan->plan_un.scan.terms));
  bitset_delset (&(plan->plan_un.scan.kf_terms));
  bitset_delset (&(plan->plan_un.scan.hash_terms));
  bitset_delset (&(plan->plan_un.scan.multi_col_range_segs));
}


/*
 * qo_seq_scan_new () -
 *   return:
 *   info(in):
 *   node(in):
 */
static QO_PLAN *
qo_seq_scan_new (QO_INFO * info, QO_NODE * node)
{
  QO_PLAN *plan;

  plan = qo_scan_new (info, node, QO_SCANMETHOD_SEQ_SCAN);
  if (plan == NULL)
    {
      return NULL;
    }

  plan->vtbl = &qo_seq_scan_plan_vtbl;

  assert (bitset_is_empty (&(plan->plan_un.scan.terms)));
  assert (bitset_is_empty (&(plan->plan_un.scan.kf_terms)));
  assert (plan->plan_un.scan.index_equi == false);
  assert (plan->plan_un.scan.index_cover == false);
  assert (plan->plan_un.scan.index_iss == false);
  assert (plan->plan_un.scan.index_loose == false);
  assert (plan->plan_un.scan.index == NULL);

  qo_plan_compute_cost (plan);

  plan = qo_top_plan_new (plan);

  return plan;
}


/*
 * qo_sscan_cost () -
 *   return:
 *   planp(in):
 */
static void
qo_sscan_cost (QO_PLAN * planp)
{
  QO_NODE *nodep;

  nodep = planp->plan_un.scan.node;
  planp->fixed_cpu_cost = 0.0;
  planp->fixed_io_cost = 0.0;
  if (QO_NODE_NCARD (nodep) == 0)
    {
      planp->variable_cpu_cost = 1.0 * (double) QO_CPU_WEIGHT;
    }
  else
    {
      planp->variable_cpu_cost = (double) QO_NODE_NCARD (nodep) * (double) QO_CPU_WEIGHT;
    }
  /* a heap scan reads its pages in order: sequential unit price */
  planp->variable_io_cost = (double) QO_NODE_TCARD (nodep) * QO_COST_SEQ_PAGE;
  planp->info->scan_rows = MAX (1, QO_NODE_NCARD (nodep));

#if TEST_DUMP_PLAN_SCAN_COST
  fprintf (stdout, "\nSequential Scan Cost: \n");
  fprintf (stdout, "  -    Fixed CPU Cost: %lf\n", planp->fixed_cpu_cost);
  fprintf (stdout, "  -    Fixed I/O Cost: %lf\n", planp->fixed_io_cost);
  fprintf (stdout, "  - Variable CPU Cost: %lf\n", planp->variable_cpu_cost);
  fprintf (stdout, "  - Variable I/O Cost: %lf\n", planp->variable_io_cost);
  fprintf (stdout, "  -    Total     Cost: %lf\n",
	   planp->fixed_cpu_cost + planp->fixed_io_cost + planp->variable_cpu_cost + planp->variable_io_cost);
  if (planp->vtbl != NULL)
    {
      // qo_plan_lite_print (planp, stdout, 0);
      qo_plan_fprint (planp, stdout, 0, NULL);
      fprintf (stdout, "\n");
    }
  fprintf (stdout, "\n");
#endif /* TEST_DUMP_PLAN_SCAN_COST */
}

/*
 * qo_index_has_bit_attr () - temporary function
 *    determines if index has any bit/varbit attributes
 *    return: true/false
 *    index_entyp(in):
 */
static bool
qo_index_has_bit_attr (QO_INDEX_ENTRY * index_entryp)
{
  TP_DOMAIN *domain;
  int col_num = index_entryp->col_num;
  int j;

  for (j = 0; j < col_num; j++)
    {
      domain = index_entryp->constraints->attributes[j]->domain;
      if (TP_DOMAIN_TYPE (domain) == DB_TYPE_BIT || TP_DOMAIN_TYPE (domain) == DB_TYPE_VARBIT)
	{
	  return true;
	}
    }

  return false;
}

/*
 * qo_index_forbids_key_filter () - true when the index cannot host key-filter
 *   terms, so the terms that are not key ranges stay data filters.
 *   return: true if key-filters are disabled for this index
 *   env(in):
 *   node(in):
 *   index_entryp(in):
 *
 * note: The key has no function arguments, so a function index needs its result routed from the key.
 */
bool
qo_index_forbids_key_filter (QO_ENV * env, QO_NODE * node, QO_INDEX_ENTRY * index_entryp)
{
  return (index_entryp->constraints->func_index_info != NULL && index_entryp->cover_segments == false
	  && !qo_is_func_index_key_filter_routable (env, node, index_entryp));
}

/*
 * qo_index_terms_first_col () - the first index column the terms bound
 *   return: position of the column in the index, or nsegs if they bound none
 *   env(in):
 *   index_entry(in):
 *   terms(in): key range terms of a scan of the index
 *
 * Note: every term counts, a term on several columns by the first of them: a plan that leaves out the first
 *	 columns is an index skip scan whatever order its terms come in.
 */
static int
qo_index_terms_first_col (QO_ENV * env, QO_INDEX_ENTRY * index_entry, BITSET * terms)
{
  BITSET_ITERATOR iter;
  QO_TERM *term;
  int t, col, first_col = index_entry->nsegs;

  for (t = bitset_iterate (terms, &iter); t != -1; t = bitset_next_member (&iter))
    {
      term = QO_ENV_TERM (env, t);
      for (col = 0; col < first_col; col++)
	{
	  if (index_entry->seg_idxs[col] != -1 && BITSET_MEMBER (QO_TERM_SEGS (term), index_entry->seg_idxs[col]))
	    {
	      first_col = col;
	      break;
	    }
	}
    }

  return first_col;
}

/*
 * qo_terms_may_wait () - whether a term evaluates an operator that may wait (QO_TERM_MAY_WAIT)
 *   return: true if one does
 *   env(in):
 *   terms(in):
 */
static bool
qo_terms_may_wait (QO_ENV * env, BITSET * terms)
{
  BITSET_ITERATOR iter;
  int t;

  for (t = bitset_iterate (terms, &iter); t != -1; t = bitset_next_member (&iter))
    {
      if (QO_TERM_IS_FLAGED (QO_ENV_TERM (env, t), QO_TERM_MAY_WAIT))
	{
	  return true;
	}
    }

  return false;
}

/*
 * qo_iss_join_start_col () - the first index column the key range of an index skip scan inner of an index join starts
 *			       at
 *   return: the column, 0 if the scan is no index skip scan
 *   env(in):
 *   index_entry(in):
 *   indexable_terms(in): the terms the key range may use, the join terms among them
 */
static int
qo_iss_join_start_col (QO_ENV * env, QO_INDEX_ENTRY * index_entry, BITSET * indexable_terms)
{
  BITSET terms;
  BITSET_ITERATOR iter;
  int t, first_col;

  if (!index_entry->iss_eligible)
    {
      return 0;
    }

  bitset_init (&terms, env);
  for (t = bitset_iterate (indexable_terms, &iter); t != -1; t = bitset_next_member (&iter))
    {
      if (QO_TERM_CLASS (QO_ENV_TERM (env, t)) != QO_TC_DUMMY_JOIN)
	{
	  bitset_add (&terms, t);
	}
    }
  first_col = qo_index_terms_first_col (env, index_entry, &terms);
  bitset_delset (&terms);

  return (first_col == 1 && first_col < index_entry->nsegs) ? first_col : 0;
}

/*
 * qo_index_scan_new () -
 *   return:
 *   info(in):
 *   node(in):
 *   ni_entry(in):
 *   scan_method(in):
 *   range_terms(in):
 *   indexable_terms(in):
 */
static QO_PLAN *
qo_index_scan_new (QO_INFO * info, QO_NODE * node, QO_NODE_INDEX_ENTRY * ni_entry, QO_SCANMETHOD scan_method,
		   BITSET * range_terms, BITSET * indexable_terms)
{
  QO_PLAN *plan = NULL;
  BITSET_ITERATOR iter;
  int t = -1;
  QO_ENV *env = info->env;
  QO_INDEX_ENTRY *index_entryp = NULL;
  QO_TERM *term = NULL;
  BITSET index_segs;
  BITSET term_segs;
  BITSET remaining_terms;

  assert (ni_entry != NULL);
  assert (ni_entry->head != NULL);

  assert (scan_method == QO_SCANMETHOD_INDEX_SCAN || scan_method == QO_SCANMETHOD_INDEX_ORDERBY_SCAN
	  || scan_method == QO_SCANMETHOD_INDEX_GROUPBY_SCAN || scan_method == QO_SCANMETHOD_INDEX_SCAN_INSPECT
	  || scan_method == QO_SCANMETHOD_INDEX_ANALYTIC_SCAN);

  assert (scan_method != QO_SCANMETHOD_INDEX_SCAN || !(ni_entry->head->force < 0));
  assert (scan_method == QO_SCANMETHOD_INDEX_SCAN_INSPECT || range_terms != NULL);

  if (ni_entry->head->iss_eligible && range_terms != NULL && !bitset_is_empty (range_terms))
    {
      t = qo_index_terms_first_col (env, ni_entry->head, range_terms);
      if (t > 0 && t < ni_entry->head->nsegs && qo_terms_may_wait (env, range_terms))
	{
	  /* an index skip scan makes its key range again for each value of the columns it skips */
	  return NULL;
	}
    }

  plan = qo_scan_new (info, node, scan_method);
  if (plan == NULL)
    {
      return NULL;
    }

  bitset_init (&index_segs, env);
  bitset_init (&term_segs, env);
  bitset_init (&remaining_terms, env);

  if (range_terms != NULL)
    {
      /* remove key-range terms from sarged terms */
      bitset_difference (&(plan->sarged_terms), range_terms);
    }

  /* remove key-range terms from remaining terms */
  if (indexable_terms != NULL)
    {
      bitset_assign (&remaining_terms, indexable_terms);
      bitset_difference (&remaining_terms, range_terms);
    }
  bitset_union (&remaining_terms, &(plan->sarged_terms));

  /*
   * This is, in essence, the selectivity of the index.  We
   * really need to do a better job of figuring out the cost of
   * an indexed scan.
   */
  plan->vtbl = &qo_index_scan_plan_vtbl;
  plan->plan_un.scan.index = ni_entry;

  index_entryp = (plan->plan_un.scan.index)->head;

  if (range_terms != NULL)
    {
      /* set key-range terms */
      bitset_assign (&(plan->plan_un.scan.terms), range_terms);
      bitset_assign (&(plan->plan_un.scan.multi_col_range_segs), &(index_entryp->multi_col_range_segs));
      for (t = bitset_iterate (range_terms, &iter); t != -1; t = bitset_next_member (&iter))
	{
	  term = QO_ENV_TERM (env, t);

	  if (!QO_TERM_IS_FLAGED (term, QO_TERM_EQUAL_OP))
	    {
	      break;
	    }
	}
    }

  if (!bitset_is_empty (&(plan->plan_un.scan.terms)) && t == -1)
    {
      /* is all equi-cond key-range terms */
      plan->plan_un.scan.index_equi = true;
    }
  else
    {
      plan->plan_un.scan.index_equi = false;
    }

  if (qo_index_forbids_key_filter (env, node, index_entryp))
    {
      /* do not permit key-filter */
      assert (bitset_is_empty (&(plan->plan_un.scan.kf_terms)));
    }
  else
    {
      /* all segments consisting in key columns */
      for (t = 0; t < index_entryp->nsegs; t++)
	{
	  if ((index_entryp->seg_idxs[t]) != -1)
	    {
	      bitset_add (&index_segs, (index_entryp->seg_idxs[t]));
	    }
	}

      for (t = bitset_iterate (&remaining_terms, &iter); t != -1; t = bitset_next_member (&iter))
	{
	  term = QO_ENV_TERM (env, t);

	  if (QO_TERM_IS_FLAGED (term, QO_TERM_NON_IDX_SARG_COLL))
	    {
	      /* term contains a collation that prevents us from using this term as a key range/filter */
	      continue;
	    }

	  if (!bitset_is_empty (&(QO_TERM_SUBQUERIES (term))) || QO_TERM_IS_FLAGED (term, QO_TERM_MAY_WAIT))
	    {
	      /* term contains correlated subquery, or its evaluation may wait: a key filter runs under the leaf latch */
	      continue;
	    }

	  /* check for no key-range index scan */
	  if (bitset_is_empty (&(plan->plan_un.scan.terms)))
	    {
	      if (qo_is_filter_index (index_entryp) || qo_is_iscan_from_orderby (plan)
		  || qo_is_iscan_from_groupby (plan) || qo_is_iscan_from_analytic (plan))
		{
		  /* filter index has a pre-defined key-range. ordery/groupby/analytic scan already checked nullable
		   * terms */
		  ;		/* go ahead */
		}
	      else
		{
		  /* do not permit non-indexable term as key-filter */
		  if (!term->can_use_index)
		    {
		      continue;
		    }
		}
	    }

	  bitset_assign (&term_segs, &(QO_TERM_SEGS (term)));
	  bitset_intersect (&term_segs, &(QO_NODE_SEGS (node)));

	  /* if the term is consisted by only the node's segments which appear in scan terms, it will be key-filter.
	   * otherwise will be data filter
	   */
	  if (!bitset_is_empty (&term_segs))
	    {
	      if (bitset_subset (&index_segs, &term_segs))
		{
		  bitset_add (&(plan->plan_un.scan.kf_terms), t);
		}
	    }
	}

      /* exclude key filter terms from sargs terms */
      bitset_difference (&(plan->sarged_terms), &(plan->plan_un.scan.kf_terms));
      bitset_difference (&remaining_terms, &(plan->plan_un.scan.kf_terms));
    }

  /* check for index cover scan */
  plan->plan_un.scan.index_cover = false;	/* init */
  if (index_entryp->cover_segments)
    {
      /* do not consider prefix index */
      if (qo_is_prefix_index (index_entryp) == false)
	{
	  for (t = bitset_iterate (&remaining_terms, &iter); t != -1; t = bitset_next_member (&iter))
	    {
	      term = QO_ENV_TERM (env, t);

	      if (!bitset_is_empty (&(QO_TERM_SUBQUERIES (term)))
		  || (QO_TERM_IS_FLAGED (term, QO_TERM_MAY_WAIT) && !qo_is_padding_on_cond_term (term)))
		{
		  /* term contains correlated subquery, or its evaluation may wait: the block evaluates it (if_pred).
		   * Not the ON condition of a join that pads rows, which is a data filter: evaluated after the join
		   * it would drop the padded rows */
		  continue;
		}

	      break;		/* found data-filter */
	    }

	  if (t == -1)
	    {
	      /* such an ON condition is a data filter of this scan also when the join hands it over later (the inner
	       * of a nested loop join): the scan of the padded side, not of the preserved one */
	      for (t = 0; t < env->nterms; t++)
		{
		  term = QO_ENV_TERM (env, t);
		  if (QO_TERM_IS_FLAGED (term, QO_TERM_MAY_WAIT) && qo_is_padding_on_cond_term (term)
		      && qo_padding_on_cond_term_reaches (term, node))
		    {
		      break;
		    }
		}

	      /* not found data-filter; mark as covering index scan */
	      plan->plan_un.scan.index_cover = (t == env->nterms);
	    }
	}
    }

  assert (!bitset_intersects (&(plan->plan_un.scan.terms), &(plan->plan_un.scan.kf_terms)));

  assert (!bitset_intersects (&(plan->plan_un.scan.terms), &(plan->sarged_terms)));
  assert (!bitset_intersects (&(plan->plan_un.scan.kf_terms), &(plan->sarged_terms)));

  assert (!bitset_intersects (&(plan->plan_un.scan.terms), &remaining_terms));
  assert (!bitset_intersects (&(plan->plan_un.scan.kf_terms), &remaining_terms));

  bitset_delset (&remaining_terms);
  bitset_delset (&term_segs);
  bitset_delset (&index_segs);

  /* check for index skip scan */
  plan->plan_un.scan.index_iss = false;	/* init */
  plan->plan_un.scan.iss_ncols = 0;
  if (index_entryp->iss_eligible && !bitset_is_empty (&(plan->plan_un.scan.terms)))
    {
      assert (!(index_entryp->ils_prefix_len > 0));
      assert (!qo_is_filter_index (index_entryp));

      t = qo_index_terms_first_col (env, index_entryp, &(plan->plan_un.scan.terms));
      if (t > 0 && t < index_entryp->nsegs)
	{
	  plan->plan_un.scan.iss_ncols = t;
	  plan->plan_un.scan.index_iss = true;
	  if (!index_entryp->iss_by_hint && !qo_iss_auto_allowed (plan))
	    {
	      qo_plan_release (plan);
	      return NULL;
	    }
	}
    }

  /* check for loose index scan */
  plan->plan_un.scan.index_loose = false;	/* init */
  plan->plan_un.scan.bitmap_heap = false;	/* init */
  if (index_entryp->ils_prefix_len > 0)
    {
      assert (plan->plan_un.scan.index_iss == false);

      /* do not consider prefix index */
      if (qo_is_prefix_index (index_entryp) == false)
	{
	  if (scan_method == QO_SCANMETHOD_INDEX_SCAN && qo_is_index_covering_scan (plan)
	      && !qo_index_has_bit_attr (index_entryp))
	    {
	      /* covering index, no key-range, no data-filter; mark as loose index scan */
	      plan->plan_un.scan.index_loose = true;
	    }

	  /* keep out not good index scan */
	  if (!qo_is_index_loose_scan (plan))
	    {
	      /* check for no key-range, no key-filter index scan */
	      if (qo_is_iscan (plan) && bitset_is_empty (&(plan->plan_un.scan.terms))
		  && bitset_is_empty (&(plan->plan_un.scan.kf_terms)))
		{
		  assert (!qo_is_iscan_from_groupby (plan));
		  assert (!qo_is_iscan_from_orderby (plan));

		  /* is not good index scan */
		  qo_plan_release (plan);
		  return NULL;
		}
	    }
	}
    }

  /* check for no key-range, no key-filter index scan */
  if (qo_is_iscan (plan) && bitset_is_empty (&(plan->plan_un.scan.terms))
      && bitset_is_empty (&(plan->plan_un.scan.kf_terms)) && scan_method != QO_SCANMETHOD_INDEX_SCAN_INSPECT)
    {
      assert (!qo_is_iscan_from_groupby (plan));
      assert (!qo_is_iscan_from_orderby (plan));

      /* check for filter-index, loose index scan, full index scan for its key order */
      if (qo_is_filter_index (index_entryp) || qo_is_index_loose_scan (plan) || qo_iscan_order (plan) != QO_UNORDERED)
	{
	  /* filter index has a pre-defined key-range. */
	  assert (bitset_is_empty (&(plan->plan_un.scan.terms)));

	  ;			/* go ahead */
	}
      else
	{
	  assert (false);
	  qo_plan_release (plan);
	  return NULL;
	}
    }

  if (qo_check_iscan_for_multi_range_opt (plan))
    {
      bool dummy;

      plan->multi_range_opt_use = PLAN_MULTI_RANGE_OPT_USE;
      plan->iscan_sort_list = qo_plan_compute_iscan_sort_list (plan, NULL, &dummy, false);
    }

  assert (plan->plan_un.scan.index != NULL);

  plan->order = qo_iscan_order (plan);

  if (info->planner != NULL && info->planner->bitmap_heap_twin)
    {
      /* the same scan, its heap read through a bitmap: made when that is cheaper and the key order saves no sort */
      if (qo_bitmap_heap_gain (plan) <= 0.0
	  || (QO_ENV_PT_TREE (env)->info.query.order_by != NULL && qo_plan_is_orderby_skip_candidate (plan))
	  || qo_plan_is_groupby_skip_candidate (plan) || qo_index_covers_analytic_sort (env, node, ni_entry, true))
	{
	  qo_plan_release (plan);
	  return NULL;
	}
      plan->plan_un.scan.bitmap_heap = true;
      plan->order = QO_UNORDERED;
    }

  qo_plan_compute_cost (plan);

  plan = qo_top_plan_new (plan);

  return plan;
}

/*
 * qo_index_keeps_asc_key_order () - checks whether a scan of the index can return its keys in ascending order
 *   return: true if neither the index nor the query reverses or truncates the key order
 *   env(in): pointer to the optimizer environment
 *   node(in): scanned node
 *   index_entryp(in): index entry
 */
static bool
qo_index_keeps_asc_key_order (QO_ENV * env, QO_NODE * node, QO_INDEX_ENTRY * index_entryp)
{
  PT_NODE *tree = QO_ENV_PT_TREE (env);

  if (QO_NODE_INFO (node) == NULL || QO_NODE_IS_CLASS_HIERARCHY (node) || index_entryp->constraints == NULL
      || index_entryp->key_type == NULL)
    {
      return false;
    }

  if (SM_IS_CONSTRAINT_REVERSE_INDEX_FAMILY (index_entryp->constraints->type) || qo_is_prefix_index (index_entryp)
      || index_entryp->ils_prefix_len > 0 || index_entryp->use_descending)
    {
      return false;
    }

  /* the hint flips every index scan to descending at XASL generation */
  if (tree != NULL && tree->node_type == PT_SELECT && (tree->info.query.q.select.hint & PT_HINT_USE_IDX_DESC))
    {
      return false;
    }

  return true;
}

/*
 * qo_key_seg_is_asc_column () - checks whether a key segment is an ascending plain column
 *   return: true if the segment orders rows by the column value itself
 *   env(in): pointer to the optimizer environment
 *   col_type(in): key domain of the segment
 *   seg_idx(in): segment index, -1 if the key part has no segment
 */
static bool
qo_key_seg_is_asc_column (QO_ENV * env, TP_DOMAIN * col_type, int seg_idx)
{
  QO_SEGMENT *seg;

  if (col_type->is_desc || seg_idx == -1)
    {
      return false;
    }

  seg = QO_ENV_SEG (env, seg_idx);
  if (QO_SEG_FUNC_INDEX (seg) || QO_SEG_PT_NODE (seg) == NULL || QO_SEG_PT_NODE (seg)->node_type != PT_NAME)
    {
      return false;
    }

  return true;
}

/*
 * qo_iscan_sort_segs () - collect the key segments an index scan returns in ascending order
 *   return: number of segments stored in seg_idxs, starting at the first non-equality key column
 *   plan(in): scan plan
 *   seg_idxs(out): segment indexes in key order
 *   max(in): capacity of seg_idxs
 *
 * Note: follows the leading-column rule of qo_plan_compute_iscan_sort_list ().
 */
static int
qo_iscan_sort_segs (QO_PLAN * plan, int *seg_idxs, int max)
{
  QO_ENV *env;
  QO_NODE *node;
  QO_INDEX_ENTRY *index_entryp;
  TP_DOMAIN *col_type;
  int nterms, equi_nterms, i, j, n = 0;

  if (plan == NULL || plan->plan_type != QO_PLANTYPE_SCAN || !qo_is_interesting_order_scan (plan)
      || plan->plan_un.scan.scan_method == QO_SCANMETHOD_INDEX_SCAN_INSPECT || plan->plan_un.scan.index == NULL)
    {
      return 0;
    }

  node = plan->plan_un.scan.node;
  env = plan->info->env;
  index_entryp = plan->plan_un.scan.index->head;

  if (!qo_index_keeps_asc_key_order (env, node, index_entryp) || qo_is_index_loose_scan (plan)
      || plan->multi_range_opt_use == PLAN_MULTI_RANGE_OPT_USE
      || !bitset_is_empty (&(plan->plan_un.scan.multi_col_range_segs))
      || qo_iss_hint_direction (plan) == PT_HINT_INDEX_SS_DESC)
    {
      return 0;
    }

  nterms = bitset_cardinality (&(plan->plan_un.scan.terms));
  if (nterms > 0)
    {
      equi_nterms = plan->plan_un.scan.index_equi ? nterms : nterms - 1;
    }
  else
    {
      equi_nterms = 0;
    }

  if (index_entryp->rangelist_seg_idx != -1)
    {
      equi_nterms = MIN (equi_nterms, index_entryp->rangelist_seg_idx);
    }

  if (qo_is_index_iss_scan (plan))
    {
      equi_nterms = 0;
    }

  if (equi_nterms >= index_entryp->nsegs)
    {
      return 0;
    }

  if (TP_DOMAIN_TYPE (index_entryp->key_type) == DB_TYPE_MIDXKEY)
    {
      col_type = index_entryp->key_type->setdomain;
      for (j = 0; j < equi_nterms && col_type != NULL; j++)
	{
	  col_type = col_type->next;
	}
    }
  else
    {
      col_type = (equi_nterms == 0) ? index_entryp->key_type : NULL;
    }

  for (i = equi_nterms; i < index_entryp->nsegs && n < max && col_type != NULL; i++, col_type = col_type->next)
    {
      if (!qo_key_seg_is_asc_column (env, col_type, index_entryp->seg_idxs[i]))
	{
	  break;
	}

      seg_idxs[n++] = index_entryp->seg_idxs[i];
    }

  return n;
}

/*
 * qo_iscan_order () - the eqclass an index scan delivers its rows in
 *   return: eqclass of the leading ascending key segment, or QO_UNORDERED
 *   plan(in): scan plan
 */
static QO_EQCLASS *
qo_iscan_order (QO_PLAN * plan)
{
  int lead_seg;

  /* with the parameter off the planner keeps planning merge joins over sorted temp files only */
  if (!prm_get_bool_value (PRM_ID_OPTIMIZER_ENABLE_MERGE_JOIN) || qo_iscan_sort_segs (plan, &lead_seg, 1) != 1)
    {
      return QO_UNORDERED;
    }

  return QO_SEG_EQCLASS (QO_ENV_SEG (plan->info->env, lead_seg));
}

/*
 * qo_iscan_terms_all_measured () - did every key range term of this scan get its selectivity from
 *   the column histograms, rather than from an estimate the average key share has to stand in for?
 *   return: true when every term was measured
 *   planp(in): index scan plan
 *   nodep(in): the scanned node
 */
static bool
qo_iscan_terms_all_measured (QO_PLAN * planp, QO_NODE * nodep)
{
  QO_TERM *termp;
  BITSET_ITERATOR iter;
  int t;

  if (bitset_is_empty (&(planp->plan_un.scan.terms)))
    {
      return false;
    }

  for (t = bitset_iterate (&(planp->plan_un.scan.terms), &iter); t != -1; t = bitset_next_member (&iter))
    {
      termp = QO_ENV_TERM (QO_NODE_ENV (nodep), t);

      /* qo_analyze_term () sets QO_TERM_SEL_FROM_HISTOGRAM when histogram probes alone produced
       * the selectivity, with no fallback to a default guess. */
      if (!QO_TERM_IS_FLAGED (termp, QO_TERM_SEL_FROM_HISTOGRAM))
	{
	  return false;
	}

      /* A join term is measured too, but it measures the wrong thing for this cost: an equijoin
       * selectivity is the fraction of the CARTESIAN PRODUCT the join emits, averaged over every
       * value of the other side - including the values that match nothing here. What this scan
       * costs is the share one probe reads, for the outer values a query actually looks up, and
       * those are the values that do have rows. The probe value is unknown while planning, so no
       * histogram can answer that; the average share of a key (1/pkeys) is the estimate that
       * fits, and it is what PostgreSQL uses for the same case (var_eq_non_const ()). */
      if (QO_TERM_CLASS (termp) != QO_TC_SARG)
	{
	  return false;
	}
    }

  return true;
}

/*
 * qo_is_func_index_cover_routed () - check whether a covered function index scan covers the query only because the
 *   function result is read from the key, leaving out a column the query reads
 *   return: bool
 *   plan(in): plan
 *
 * Note: a list file carries the function from its raw arguments, so such a scan reads the heap wherever its output
 *   goes through one (pt_uncover_func_index_scans ()).
 */
bool
qo_is_func_index_cover_routed (QO_PLAN * plan)
{
  QO_ENV *env;
  QO_INDEX_ENTRY *index_entry;
  QO_SEGMENT *seg;
  int i, j;

  if (plan == NULL || plan->plan_type != QO_PLANTYPE_SCAN || plan->plan_un.scan.index == NULL
      || !plan->plan_un.scan.index_cover)
    {
      return false;
    }

  index_entry = plan->plan_un.scan.index->head;
  if (index_entry == NULL || index_entry->constraints == NULL || index_entry->constraints->func_index_info == NULL
      || index_entry->constraints->attributes == NULL)
    {
      return false;
    }

  env = plan->info->env;
  for (i = 0; i < env->nsegs; i++)
    {
      seg = QO_ENV_SEG (env, i);
      if (seg == NULL || QO_SEG_HEAD (seg) != plan->plan_un.scan.node || QO_SEG_FUNC_INDEX (seg)
	  || QO_SEG_IS_OID_SEG (seg))
	{
	  continue;
	}
      for (j = 0; j < index_entry->col_num && index_entry->seg_idxs[j] != QO_SEG_IDX (seg); j++)
	{
	  ;
	}
      if (j == index_entry->col_num)
	{
	  return true;
	}
    }

  return false;
}

/*
 * qo_plan_uncover_cost () - sum the heap fetch cost of the covered scans of a plan that
 *   qo_is_func_index_cover_routed () holds and that no list file above them has charged yet
 *   return: void
 *   plan(in): plan
 *   nl_outer(in): true if the plan is the outer side of a nested loop join
 *   io(out): io cost
 *   cpu(out): cpu cost
 *
 * Note: follows pt_collect_func_index_cover (): a scan under a merge or hash join input, a sort under a nested loop
 *   outer, a sort limit or a nested loop inner other than a scan is charged by that plan.
 */
static void
qo_plan_uncover_cost (QO_PLAN * plan, bool nl_outer, double *io, double *cpu)
{
  QO_PLAN *inner;

  if (plan == NULL)
    {
      return;
    }

  switch (plan->plan_type)
    {
    case QO_PLANTYPE_SCAN:
      *io += plan->iscan_uncover_io;
      *cpu += plan->iscan_uncover_cpu;
      break;

    case QO_PLANTYPE_SORT:
      if (!nl_outer && plan->plan_un.sort.sort_type != SORT_LIMIT)
	{
	  qo_plan_uncover_cost (plan->plan_un.sort.subplan, false, io, cpu);
	}
      break;

    case QO_PLANTYPE_JOIN:
      inner = plan->plan_un.join.inner;
      if ((plan->plan_un.join.join_method == QO_JOINMETHOD_NL_JOIN && plan->plan_un.join.join_type != JOIN_CSELECT)
	  || plan->plan_un.join.join_method == QO_JOINMETHOD_IDX_JOIN)
	{
	  qo_plan_uncover_cost (plan->plan_un.join.outer, true, io, cpu);
	  if (inner != NULL && (inner->plan_type == QO_PLANTYPE_SCAN || inner->plan_type == QO_PLANTYPE_FOLLOW))
	    {
	      qo_plan_uncover_cost (inner, false, io, cpu);
	    }
	}
      break;

    case QO_PLANTYPE_FOLLOW:
      qo_plan_uncover_cost (plan->plan_un.follow.head, nl_outer, io, cpu);
      break;

    default:
      break;
    }
}

/*
 * qo_plan_list_input_cost () - total cost of a plan read through a list file
 *   return: cost
 *   plan(in): plan
 */
static double
qo_plan_list_input_cost (QO_PLAN * plan)
{
  double io = 0.0, cpu = 0.0;

  qo_plan_uncover_cost (plan, false, &io, &cpu);

  return plan->fixed_cpu_cost + plan->fixed_io_cost + plan->variable_cpu_cost + plan->variable_io_cost + io + cpu;
}

/*
 * qo_scan_key_list_len () - the number of keys or ranges in the key list of an index scan
 *   return: the number, 1 for a scan without a list
 *   plan(in): index scan
 *   known(out): false for a list a subquery makes, whose length is an estimate
 */
static double
qo_scan_key_list_len (QO_PLAN * plan, bool * known)
{
  QO_ENV *env = plan->info->env;
  BITSET_ITERATOR iter;
  QO_TERM *term;
  PT_NODE *expr, *arg2;
  int t;

  *known = true;
  for (t = bitset_iterate (&(plan->plan_un.scan.terms), &iter); t != -1; t = bitset_next_member (&iter))
    {
      term = QO_ENV_TERM (env, t);
      expr = QO_TERM_PT_EXPR (term);
      if (!QO_TERM_IS_FLAGED (term, QO_TERM_RANGELIST) || expr == NULL || expr->node_type != PT_EXPR)
	{
	  continue;
	}

      arg2 = expr->info.expr.arg2;
      if (arg2 == NULL)
	{
	  continue;
	}
      if (expr->info.expr.op == PT_RANGE)
	{
	  int len = 0;

	  for (; arg2 != NULL; arg2 = arg2->or_next)
	    {
	      len++;
	    }
	  return (double) len;
	}
      if (pt_is_function (arg2))
	{
	  return (double) pt_length_of_list (arg2->info.function.arg_list);
	}
      if (arg2->node_type == PT_VALUE && PT_IS_COLLECTION_TYPE (arg2->type_enum))
	{
	  return (double) pt_length_of_list (arg2->info.value.data_value.set);
	}

      *known = false;
      if (PT_IS_QUERY_NODE_TYPE (arg2->node_type) && arg2->info.query.xasl != NULL)
	{
	  return MAX (1.0, ((XASL_NODE *) arg2->info.query.xasl)->cardinality);
	}
      return 1.0;
    }

  return 1.0;
}

/*
 * qo_iss_auto_allowed () - whether optimizer_auto_index_skip_scan may make an index skip scan plan
 *   return: true if the statistics are there and the groups of the skipped columns are large
 *   plan(in): index skip scan
 *
 * Note: a group, read through for each key of the key list, must take optimizer_auto_index_skip_scan_leaf_ratio leaf
 *	 pages on average: skipping fewer pages than that is no faster than reading the index or the heap in order, in
 *	 parallel too. A key list of unknown length, from a subquery, makes none.
 */
static bool
qo_iss_auto_allowed (QO_PLAN * plan)
{
  double list_len;
  bool known;

  list_len = qo_scan_key_list_len (plan, &known);

  return known && qo_iss_groups_are_large (plan->plan_un.scan.node, &(plan->plan_un.scan.index->cum_stats),
					   plan->plan_un.scan.iss_ncols, list_len);
}

/*
 * qo_iss_groups_are_large () - whether the groups of the leading index columns are large enough to skip through
 *   return: false without statistics too
 *   node(in):
 *   stats(in): statistics of the index
 *   ncols(in): number of the leading columns
 *   list_len(in): number of keys read in each group
 */
static bool
qo_iss_groups_are_large (QO_NODE * node, QO_ATTR_CUM_STATS * stats, int ncols, double list_len)
{
  double groups;

  if (ncols < 1 || stats->pkeys == NULL || stats->pkeys_size < ncols || stats->pkeys[ncols - 1] < 1 || stats->leafs < 1
      || QO_NODE_NCARD (node) <= 0)
    {
      return false;
    }

  groups = (double) stats->pkeys[ncols - 1] * (list_len + 1.0) / 2.0;

  return groups * (double) prm_get_integer_value (PRM_ID_OPTIMIZER_AUTO_INDEX_SKIP_SCAN_LEAF_RATIO)
    <= (double) stats->leafs;
}

/*
 * qo_iscan_cost () -
 *   return:
 *   planp(in):
 */
static void
qo_iscan_cost (QO_PLAN * planp)
{
  QO_NODE *nodep;
  QO_NODE_INDEX_ENTRY *ni_entryp;
  QO_ATTR_CUM_STATS *cum_statsp;
  QO_INDEX_ENTRY *index_entryp;
  double sel, sel_limit, height, leaves, opages, filter_sel, leaf_access, heap_access, heap_rows;
  double iss_leaves = 0.0, first_leaf = 0.0;
  double descent_cpu;
  double object_IO, index_IO;
  double heap_sel;
  QO_TERM *termp;
  BITSET_ITERATOR iter;
  int i, t, n, pkeys_num, index;

  nodep = planp->plan_un.scan.node;
  ni_entryp = planp->plan_un.scan.index;
  index_entryp = (ni_entryp)->head;
  cum_statsp = &(ni_entryp)->cum_stats;

  if (index_entryp->force < 0)
    {
      assert (false);
      qo_worst_cost (planp);
      return;
    }
  else if (index_entryp->force > 0)
    {
      qo_zero_cost (planp);
      return;
    }

  n = index_entryp->col_num;
  if (SM_IS_CONSTRAINT_UNIQUE_FAMILY (index_entryp->constraints->type) && n == index_entryp->nsegs)
    {
      assert (n > 0);

      for (i = 0; i < n; i++)
	{
	  if (bitset_is_empty (&index_entryp->seg_equal_terms[i]))
	    {
	      break;
	    }
	}

      if (i == n)
	{
	  /* When the index is a unique family and all of index columns are specified in the equal conditions, the
	   * cardinality of the scan will 0 or 1. In this case we will make the scan cost to zero, thus to force the
	   * optimizer to select this scan.
	   */
	  index_entryp->all_unique_index_columns_are_equi_terms = true;
	}
    }

  /* selectivity of the index terms */
  sel = 1.0;

  pkeys_num = MIN (n, cum_statsp->pkeys_size);
  assert (pkeys_num <= BTREE_STATS_PKEYS_NUM);

  if (bitset_is_empty (&(planp->plan_un.scan.terms)))
    {
      assert (!qo_is_index_iss_scan (planp));
    }

  for (i = 0, t = bitset_iterate (&(planp->plan_un.scan.terms), &iter); t != -1; t = bitset_next_member (&iter))
    {
      termp = QO_ENV_TERM (QO_NODE_ENV (nodep), t);
      sel *= QO_TERM_SELECTIVITY (termp);

      /* each term can have multi index column. e.g.) (a,b) in .. */
      for (int j = 0; j < index_entryp->col_num; j++)
	{
	  if (BITSET_MEMBER (QO_TERM_SEGS (termp), index_entryp->seg_idxs[j]))
	    {
	      i++;
	    }
	}
    }

  /* check upper bound */
  sel = MIN (sel, 1.0);

  sel_limit = 0.0;		/* init */

  /* set selectivity limit */
  if (qo_is_index_iss_scan (planp))
    {
      index = i;
    }
  else
    {
      index = (i == 0) ? 0 : i - 1;
    }

  /* the guard must key off the subscript that is read: an index skip scan sets index = i
   * (its key prefix includes the skipped leading column), so i <= pkeys_num let it read one
   * past the pkeys array, which holds BTREE_STATS_PKEYS_NUM entries at most. Non-ISS scans
   * read index = i - 1 and are unaffected by the change. (CBRD-27253) */
  if (index < pkeys_num && cum_statsp->pkeys[index] >= 1)
    {
      sel_limit = 1.0 / (double) cum_statsp->pkeys[index];
    }
  else
    {				/* can not use btree partial-key statistics */
      if (cum_statsp->keys >= 1)
	{
	  sel_limit = 1.0 / (double) cum_statsp->keys;
	}
      else
	{
	  if (QO_NODE_NCARD (nodep) == 0)
	    {			/* empty class */
	      sel_limit = sel = 0.0;
	    }
	  else if (QO_NODE_NCARD (nodep) >= 1)
	    {
	      sel_limit = 1.0 / (double) QO_NODE_NCARD (nodep);
	    }
	}
    }
  assert (sel_limit <= 1.0);

  /* The floor computed above is an average key share taken from the index NDV (pkeys), a
   * statistic that predates the column histograms: it stood in for the selectivities the
   * optimizer could not measure. Where every key range term WAS measured, that average knows
   * nothing the measurements do not know better, and applying it as a floor overprices exactly
   * the scan the histograms exist to price -- an equality on a rare value of a skewed low-NDV
   * column is priced at 1/pkeys, so a competing index reading orders of magnitude more rows
   * wins the plan. A measured selectivity therefore keeps only the one-row floor, since a probe
   * that finds its row reads that row (PostgreSQL's clamp_row_est ()). Default guesses,
   * fallback-tainted selectivities and histogram-less tables keep the average key share. */
  if (qo_iscan_terms_all_measured (planp, nodep) && QO_NODE_NCARD (nodep) >= 1)
    {
      sel_limit = 1.0 / (double) QO_NODE_NCARD (nodep);
    }

  /* check lower bound */
  sel = MAX (sel, sel_limit);

  /* selectivity of the index key filter terms */
  filter_sel = 1.0;
  for (t = bitset_iterate (&(planp->plan_un.scan.kf_terms), &iter); t != -1; t = bitset_next_member (&iter))
    {
      termp = QO_ENV_TERM (QO_NODE_ENV (nodep), t);
      filter_sel *= QO_TERM_SELECTIVITY (termp);
    }

  /* fraction of the rows that reach the heap: the key range and the key filter both run before
   * the fetch.  A derived duplicate needs no correction here: qo_derived_term_compensate ()
   * reduced the predicate that implies it to the share it rejects on top of it, so whichever
   * product each of the two lands in, together they charge the constraint once */
  heap_sel = sel * filter_sel;

  /* number of leaf to be selected */
  leaf_access = sel * (double) QO_NODE_NCARD (nodep);
  /* height of the B+tree */
  height = (double) cum_statsp->height - 1;
  if (height < 0)
    {
      height = 0;
    }
  /* number of leaf pages to be accessed */
  leaves = ceil (sel * (double) cum_statsp->leafs);
  /* the landing leaves the descent lands on (fixed, cached across probes): one per class the
   * index spans -- (ni_entryp)->n classes, matching the n * height descent below. cum_stats.leafs
   * is summed over those classes, so `leaves` already includes these n landing pages; the rest is
   * per-probe. */
  first_leaf = MIN (leaves, (double) (ni_entryp)->n);
  /* total number of pages occupied by objects */
  opages = (double) QO_NODE_TCARD (nodep);
  /* I/O cost to access B+tree index: only the descent (n * height) is fixed; the `leaves`
   * pages are charged per probe on the variable side below. */
  index_IO = (ni_entryp)->n * height;

  /* Index Skip Scan does K extra BTREE searches to fetch the next value for the following
   * BTRangeScan. These are K additional leaf reads that recur on every probe (like `leaves`),
   * so they belong on the variable (per-outer-row) side, not the fixed descent cost.
   */
  if (qo_is_index_iss_scan (planp))
    {
      if (pkeys_num > 0)
	{
	  assert (cum_statsp->pkeys != NULL);
	  assert (cum_statsp->pkeys_size != 0);

	  bool known;

	  /* a list searches the next value once and reads each of its keys there: half a leaf page more each */
	  iss_leaves = cum_statsp->pkeys[0] * (qo_scan_key_list_len (planp, &known) + 1.0) / 2.0;
	}
    }

  /* rows in the key range per probe, covering or not; a SEMI / ANTI idx-join inner stops on the first one */
  planp->iscan_range_rows = MAX (1.0, (double) QO_NODE_NCARD (nodep) * sel);

  /* IO cost to fetch objects.  A covering scan fetches no heap page, so it contributes no
   * per-probe object IO here: its pages are the leaf pages charged below as `leaves` (the
   * landing leaf on the fixed side, the rest per probe), exactly like the non-covering scan's
   * leaf share.  Seeding it with 1.0 instead put a phantom page on the variable side that
   * qo_nljoin_cost () then saturated against the index size while the non-covering
   * alternative saturated its real heap page against the heap size -- on a small table (heap
   * pages < index pages) the covering probe priced ABOVE the same probe fetching the heap
   * (r_outer_join: UNIQUE covering idx 60 vs non-covering idx_a 59) and covering drivers lost
   * exact ties to sequential scans (bug_bts_13884, bug_bts_9935_03). */
  planp->iscan_uncover_io = 0.0;
  planp->iscan_uncover_cpu = 0.0;
  if (qo_is_index_covering_scan (planp))
    {
      object_IO = 0.0;
      heap_access = 0;

      if (qo_is_func_index_cover_routed (planp))
	{
	  heap_rows = (double) QO_NODE_NCARD (nodep) * heap_sel;
	  planp->iscan_uncover_io =
	    MAX (1.0, qo_mackert_lohman_pages ((double) opages, heap_rows)) * QO_COST_RANDOM_PAGE;
	  planp->iscan_uncover_cpu = heap_rows * (double) ISCAN_OID_ACCESS_OVERHEAD;
	  planp->iscan_uncover_cpu *= (double) QO_CPU_WEIGHT;
	}
    }
  else
    {
      heap_rows = (double) QO_NODE_NCARD (nodep) * heap_sel;
      /* Uncorrelated heap-fetch model (no clustering/correlation statistic): use Mackert-Lohman
       * to estimate the distinct pages that heap_rows random probes touch in an opages-page heap,
       * consistent with the NL repeated-probe model in qo_nljoin_cost ().  ML tracks the Cardenas
       * exact formula to within 5%; the previous MIN (heap_rows, opages) overestimated by up to
       * 58% near k ~= T.  Unique/pk probes (heap_rows <= 1) give ML ~= 1.0, which meets the
       * MAX (1.0, ...) floor below and keeps their cost unchanged. */
      object_IO = qo_mackert_lohman_pages ((double) opages, heap_rows);
      heap_access = heap_rows * (double) ISCAN_OID_ACCESS_OVERHEAD;

      /* index-condition-only rows per probe (before non-index filters): the heap pages of these
       * rows are visited regardless of whether a later filter rejects the row; consumed by
       * qo_nljoin_cost () as the per-probe fetch count of the repeated-probe correction */
      planp->iscan_index_rows = MAX (1.0, (double) QO_NODE_NCARD (nodep) * sel);

      /* heap-page share of the per-probe IO: the MAX (1.0, ...) base charged below plus the
       * fanout surcharge. qo_nljoin_cost () applies the repeated-probe (Mackert-Lohman)
       * saturation to this share only; the leaf/ISS terms added below model index pages the
       * correction does not cover and must keep accruing per probe. Covering scans fetch no
       * heap pages and leave this at 0 (no saturation applies). Priced at the random unit
       * like variable_io_cost below, so qo_nljoin_cost () subtracts and MINs the two in one
       * unit. */
      planp->iscan_heap_io = MAX (1.0, object_IO) * QO_COST_RANDOM_PAGE;
    }
  /* Split the leaf-page IO across the fixed/variable sides. The first leaf page (the one the
   * b+tree descent lands on) is read once and stays buffer-resident across probes, so it is
   * fixed; only the extra `leaves - 1` pages a wider range scans recur on every probe and go
   * to the variable (per-outer-row) side, together with `iss_leaves` (ISS skip reads). A
   * single-leaf probe (leaves == 1, e.g. unique/pk or a small index) therefore adds nothing
   * to the variable side.  The MAX (1.0, ...) heap-page floor applies to non-covering scans
   * only -- a covering probe touches no heap page (see the covering branch above). */
  object_IO = (qo_is_index_covering_scan (planp) ? 0.0 : MAX (1.0, object_IO)) + (leaves - first_leaf) + iss_leaves;

  /* Every index scan pays a root-to-leaf descent: about ceil (log2 (rows)) key compares plus
   * (height + 1) page-boundary steps of 50 operator units each (height here is the local
   * cum_stats.height - 1, so the descent of a single-page index costs 1 * 50 * QO_CPU_WEIGHT
   * = 0.125 and a two-level one 0.25).
   *
   * Publish it separately (iscan_descent_cpu) instead of folding it into variable_cpu_cost:
   * only qo_nljoin_cost () charges it, once per probe on the inner side -- after the
   * repeated-probe correction saturates the heap IO, this per-probe term is what keeps a
   * multi-million-probe nested loop from looking free. The driving side of a join and a
   * standalone scan descend once per execution, not once per row, so charging the descent
   * into their variable cpu taxed index scans with no qo_sscan_cost () counterpart: on a tiny
   * or statistics-less table the flat share dwarfed the whole sequential alternative
   * (NCARD * QO_CPU_WEIGHT = 0.01 at 4 rows, 0.0 with no statistics) and systematically
   * flipped exact plan ties to sscan -- covering scans degraded to heap scans, key ranges
   * were dropped, and 1-2 page catalog probes paid 50-100 operator units. Large tables never
   * noticed (0.009% of the scan cost at 2.5M rows), which is why JOB improved while the
   * regression TCs failed. */
  descent_cpu =
    (ceil (log2 ((double) QO_NODE_NCARD (nodep) + 1.0)) +
     (height + 1.0) * (double) BTREE_DESCENT_PAGE_OVERHEAD) * (double) QO_CPU_WEIGHT;

  /* index scan requires more CPU cost than sequential scan */
  planp->fixed_cpu_cost = 0.0;
  /* Fixed: the b+tree descent (n * height, upper levels shared across probes and assumed
   * buffer-resident) plus the single leaf page the descent lands on. */
  /* Index pages and OID-fetched heap pages are random reads: random unit price. object_IO
   * itself stays a page count up to here because qo_mackert_lohman_pages () reasons in
   * pages; the price is applied once, at the end. */
  planp->fixed_io_cost = (index_IO + first_leaf) * QO_COST_RANDOM_PAGE;
  planp->variable_cpu_cost = (leaf_access + heap_access) * (double) QO_CPU_WEIGHT;
  planp->iscan_descent_cpu = descent_cpu;
  planp->variable_io_cost = object_IO * QO_COST_RANDOM_PAGE;
  planp->info->scan_rows = MAX (1, (double) QO_NODE_NCARD (nodep) * heap_sel);

  if (planp->plan_un.scan.bitmap_heap)
    {
      /* the heap rows are read through a bitmap: what that saves leaves the cost of the lookup. The scan reads all its
       * rows before it returns the first, so it is not charged for a share of them as a scan that stops at the LIMIT
       * is (below) */
      double gain = MAX (0.0, MIN (qo_bitmap_heap_gain (planp), planp->variable_io_cost + planp->variable_cpu_cost));
      double io = MIN (gain, planp->variable_io_cost);

      planp->variable_io_cost -= io;
      planp->variable_cpu_cost -= gain - io;
      planp->limit_scan_fraction = 1.0;
    }
  else
    {
      /* a scan that skips the ORDER BY or GROUP BY of a LIMIT query stops at the LIMIT (CBRD-28111): it is charged
       * for the share of its rows it reads. The leaf pages and the CPU go by the share; the heap pages are those the
       * rows of the share touch (Mackert-Lohman, as above), not the share of the pages of the whole scan, which the
       * heap size saturates. The cost of the whole scan is kept for the plans that read it whole. */
      planp->limit_scan_fraction = qo_scan_limit_fraction (planp);
      if (planp->limit_scan_fraction < 1.0)
	{
	  planp->limit_whole_cpu_cost = planp->variable_cpu_cost;
	  planp->limit_whole_io_cost = planp->variable_io_cost;

	  object_IO = (leaves - first_leaf) * planp->limit_scan_fraction;
	  if (!qo_is_index_covering_scan (planp))
	    {
	      heap_rows = (double) QO_NODE_NCARD (nodep) * heap_sel * planp->limit_scan_fraction;
	      object_IO += MAX (1.0, qo_mackert_lohman_pages ((double) opages, heap_rows));
	    }
	  planp->variable_cpu_cost *= planp->limit_scan_fraction;
	  planp->variable_io_cost = MIN (planp->variable_io_cost, object_IO * QO_COST_RANDOM_PAGE);
	}
    }

#if TEST_DUMP_PLAN_SCAN_COST
  fprintf (stdout, "\nIndex Scan Cost: \n");
  fprintf (stdout, "  -    Fixed CPU Cost: %lf\n", planp->fixed_cpu_cost);
  fprintf (stdout, "  -    Fixed I/O Cost: %lf\n", planp->fixed_io_cost);
  fprintf (stdout, "  - Variable CPU Cost: %lf\n", planp->variable_cpu_cost);
  fprintf (stdout, "  - Variable I/O Cost: %lf\n", planp->variable_io_cost);
  fprintf (stdout, "  -    Total     Cost: %lf\n",
	   planp->fixed_cpu_cost + planp->fixed_io_cost + planp->variable_cpu_cost + planp->variable_io_cost);
  if (planp->vtbl != NULL)
    {
      // qo_plan_lite_print (planp, stdout, 0);
      qo_plan_fprint (planp, stdout, 0, NULL);
      fprintf (stdout, "\n");
    }
  fprintf (stdout, "\n");
#endif /* TEST_DUMP_PLAN_SCAN_COST */
}


/*
 * qo_plan_has_bitmap_heap () - whether a scan of a plan reads its heap through a bitmap
 *   return: true or false
 *   plan(in): a plan
 */
static bool
qo_plan_has_bitmap_heap (QO_PLAN * plan)
{
  if (plan == NULL)
    {
      return false;
    }
  switch (plan->plan_type)
    {
    case QO_PLANTYPE_SCAN:
      return plan->plan_un.scan.bitmap_heap;
    case QO_PLANTYPE_SORT:
      return qo_plan_has_bitmap_heap (plan->plan_un.sort.subplan);
    case QO_PLANTYPE_FOLLOW:
      return qo_plan_has_bitmap_heap (plan->plan_un.follow.head);
    case QO_PLANTYPE_JOIN:
      return qo_plan_has_bitmap_heap (plan->plan_un.join.outer) || qo_plan_has_bitmap_heap (plan->plan_un.join.inner);
    default:
      return false;
    }
}

/*
 * qo_plan_saves_sort () - whether the order of a plan saves a sort of the statement
 *   return: true or false
 *   plan(in): a plan without a bitmap heap scan
 *
 * Note: Such a plan won by the order it gives (an ORDER BY or GROUP BY skip, a multi range optimization), which
 *	 the cost of a plan with a bitmap heap scan and a sort does not weigh: it is not replaced by one.
 */
static bool
qo_plan_saves_sort (QO_PLAN * plan)
{
  QO_PLAN *scan = plan;

  if (qo_plan_multi_range_opt (plan) || qo_plan_skip_groupby (plan)
      || plan->skip_orderby_opt == QO_PLAN_SKIP_ORDERBY_USE)
    {
      return true;
    }
  while (scan->plan_type == QO_PLANTYPE_JOIN && QO_IS_NL_JOIN (scan))
    {
      scan = scan->plan_un.join.outer;
    }
  return (scan->plan_type == QO_PLANTYPE_SCAN && scan->plan_un.scan.index != NULL
	  && scan->plan_un.scan.index->head->orderby_skip);
}

/*
 * qo_plan_mark_bitmap_heap_scans () - mark the spec of every scan of a plan that reads its heap through a bitmap
 *   return: nothing
 *   planp(in): a plan
 */
static void
qo_plan_mark_bitmap_heap_scans (QO_PLAN * planp)
{
  PT_NODE *spec;

  if (planp == NULL)
    {
      return;
    }
  switch (planp->plan_type)
    {
    case QO_PLANTYPE_SCAN:
      if (planp->plan_un.scan.bitmap_heap && (spec = QO_NODE_ENTITY_SPEC (planp->plan_un.scan.node)) != NULL)
	{
	  spec->info.spec.flag = (PT_SPEC_FLAG) (spec->info.spec.flag | PT_SPEC_FLAG_BITMAP_HEAP_SCAN);
	  /* the index entry is shared with the plans of this index that lost: a skip one of them marked is not
	   * this scan's, whose rows leave in file order below a sort of their own */
	  planp->plan_un.scan.index->head->orderby_skip = false;
	  planp->plan_un.scan.index->head->groupby_skip = false;
	}
      break;
    case QO_PLANTYPE_SORT:
      qo_plan_mark_bitmap_heap_scans (planp->plan_un.sort.subplan);
      break;
    case QO_PLANTYPE_FOLLOW:
      qo_plan_mark_bitmap_heap_scans (planp->plan_un.follow.head);
      break;
    case QO_PLANTYPE_JOIN:
      qo_plan_mark_bitmap_heap_scans (planp->plan_un.join.outer);
      qo_plan_mark_bitmap_heap_scans (planp->plan_un.join.inner);
      break;
    default:
      break;
    }
}

/*
 * qo_plan_mark_bitmap_heap () - hand the scans the plan search made bitmap heap scans to the XASL generation
 *   return: nothing
 *   planp(in): the statement's plan
 *
 * Note: The search decided them (qo_generate_bitmap_heap_scan ()); this only writes the decision on the specs.
 */
void
qo_plan_mark_bitmap_heap (QO_PLAN * planp)
{
  QO_ENV *env;
  int t;

  if (planp == NULL || planp->info == NULL || (env = planp->info->env) == NULL)
    {
      return;
    }
  /* a tree planned again is marked again: a scan of this plan keeps no mark of an earlier plan */
  for (t = 0; t < (signed) env->nnodes; t++)
    {
      PT_NODE *spec = QO_NODE_ENTITY_SPEC (QO_ENV_NODE (env, t));

      if (spec != NULL)
	{
	  spec->info.spec.flag = (PT_SPEC_FLAG) (spec->info.spec.flag & ~PT_SPEC_FLAG_BITMAP_HEAP_SCAN);
	}
    }
  qo_plan_mark_bitmap_heap_scans (planp);
}

/*
 * qo_bitmap_heap_allowed () - whether a scan of the statement may read its heap through a bitmap
 *   return: true or false
 *   planner(in): the planner of the statement
 *
 * Note: A bitmap records every row of the key range before the first row leaves, and its rows leave in file order.
 *	 A statement that locks the rows it reads, runs once an outer row, or may stop before its scans end keeps
 *	 the lookup in key order in all its scans.
 */
static bool
qo_bitmap_heap_allowed (QO_PLANNER * planner)
{
  QO_ENV *env = planner->env;
  PT_NODE *tree;
  bool calls = false;
  int t;

  if (planner->bitmap_heap_allowed != 0)
    {
      return planner->bitmap_heap_allowed > 0;
    }
  planner->bitmap_heap_allowed = -1;

  if ((tree = QO_ENV_PT_TREE (env)) == NULL
      || !PT_IS_SELECT (tree) || PT_SELECT_INFO_IS_FLAGED (tree, PT_SELECT_INFO_FOR_UPDATE)
      || PT_SELECT_INFO_IS_FLAGED (tree, PT_SELECT_INFO_MVCC_LOCK_NEEDED)
      || PT_SELECT_INFO_IS_FLAGED (tree, PT_SELECT_INFO_IS_UPD_DEL_QUERY))
    {
      /* a scan that locks the rows it reads looks them up in key order */
      return false;
    }
  if (tree->info.query.correlation_level != 0 || PT_SELECT_INFO_IS_FLAGED (tree, PT_SELECT_INFO_HQ_ITERATION))
    {
      /* a correlated subquery runs once an outer row, the scan of a hierarchical query once a parent row: a bitmap
       * made again for every run costs more than it saves */
      return false;
    }
  if (tree->info.query.limit != NULL
      && ((tree->info.query.order_by == NULL && tree->info.query.q.select.group_by == NULL
	   && !PT_SELECT_INFO_IS_FLAGED (tree, PT_SELECT_INFO_HAS_AGG)) || pt_has_analytic (QO_ENV_PARSER (env), tree)))
    {
      /* the statement may stop its scans at the row limit */
      return false;
    }
  /* a MIN or MAX read off one end of the key range needs the key order, and stops there: that holds for the scans of
   * the indexes that have the column right after their equality-bound keys, which qo_generate_bitmap_heap_scan ()
   * leaves in key order
   * (qo_index_holds_minmax_column ()) */
  if (planner->P > 1)
    {
      /* the parts of a join with no term between them are joined by nested loops, whose inner runs once an outer
       * row; which part comes first is not known when a part picks its plan */
      return false;
    }
  for (t = 0; t < (signed) planner->T; t++)
    {
      if (QO_TERM_CLASS (&planner->term[t]) == QO_TC_TOTALLY_AFTER_JOIN)
	{
	  /* an inst_num () predicate stops the scans below the statement's sort */
	  return false;
	}
    }
  (void) parser_walk_tree (QO_ENV_PARSER (env), tree, pt_is_method_call_node, &calls, NULL, NULL);
  if (calls)
    {
      /* a stored procedure or a method the block calls may run a statement between two rows, which takes a new
       * snapshot under READ COMMITTED: the rows recorded under the old one would be read under the new one */
      return false;
    }

  planner->bitmap_heap_allowed = 1;
  return true;
}

/*
 * qo_find_minmax_column () - parser_walk_tree () pre function: the column of a MIN or MAX of the block
 *   return: the node
 *   arg(out): PT_NODE **, the PT_NAME argument of the first MIN or MAX found
 */
static PT_NODE *
qo_find_minmax_column (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  PT_NODE **column = (PT_NODE **) arg;

  if (*column != NULL || PT_IS_QUERY_NODE_TYPE (node->node_type))
    {
      /* found, or a subquery: its aggregates are its own */
      *continue_walk = PT_LIST_WALK;
      return node;
    }
  if (node->node_type == PT_FUNCTION
      && (node->info.function.function_type == PT_MIN || node->info.function.function_type == PT_MAX)
      && node->info.function.arg_list != NULL && node->info.function.arg_list->node_type == PT_NAME)
    {
      *column = node->info.function.arg_list;
      *continue_walk = PT_LIST_WALK;
    }
  return node;
}

/*
 * qo_index_holds_minmax_column () - whether a scan of the index may read the block's MIN or MAX off one end of its
 *				     key range
 *   return: true when the scan has to stay in key order
 *   env(in): the block
 *   index_entry(in): the index
 *   range_terms(in): the key range terms of the scan
 *
 * Note: The value is read off one end only when the column is the key right after the keys the scan binds with an
 *	 equality: qo_plan_compute_iscan_sort_list () decides so after the search, and this counts those keys the
 *	 same way. A scan whose earlier key is a range (k BETWEEN ... on an index (k, v) for MAX (v)) reads every
 *	 row of the range whatever its order, so it may go through the bitmap. An index skip scan is counted as
 *	 binding no key, as there.
 */
static bool
qo_index_holds_minmax_column (QO_ENV * env, QO_INDEX_ENTRY * index_entry, BITSET * range_terms)
{
  PT_NODE *tree = QO_ENV_PT_TREE (env);
  PT_NODE *column = NULL;
  BITSET_ITERATOR iter;
  int nterms, equi_nterms, iss_ncols, t, pos;

  if (tree == NULL || !PT_IS_SELECT (tree) || !PT_SELECT_INFO_IS_FLAGED (tree, PT_SELECT_INFO_MINMAX_NULL_FILTERED))
    {
      return false;
    }
  (void) parser_walk_tree (QO_ENV_PARSER (env), tree->info.query.q.select.list, qo_find_minmax_column, &column, NULL,
			   NULL);
  if (column == NULL)
    {
      (void) parser_walk_tree (QO_ENV_PARSER (env), tree->info.query.q.select.having, qo_find_minmax_column, &column,
			       NULL, NULL);
    }
  if (column == NULL || index_entry == NULL || index_entry->seg_idxs == NULL)
    {
      /* the column is not known here: keep the key order, as before */
      return true;
    }

  nterms = (range_terms != NULL) ? bitset_cardinality (range_terms) : 0;
  equi_nterms = nterms;
  iss_ncols = (index_entry->iss_eligible && nterms > 0) ? qo_index_terms_first_col (env, index_entry, range_terms) : 0;
  if (iss_ncols >= index_entry->nsegs)
    {
      iss_ncols = 0;
    }
  if (nterms > 0)
    {
      for (t = bitset_iterate (range_terms, &iter); t != -1; t = bitset_next_member (&iter))
	{
	  if (!QO_TERM_IS_FLAGED (QO_ENV_TERM (env, t), QO_TERM_EQUAL_OP))
	    {
	      equi_nterms = nterms - 1;
	      break;
	    }
	}
    }
  if (index_entry->rangelist_seg_idx != -1)
    {
      equi_nterms = MIN (equi_nterms, index_entry->rangelist_seg_idx);
    }

  for (pos = 0; pos < index_entry->nsegs; pos++)
    {
      if (pos != equi_nterms && pos >= iss_ncols)
	{
	  continue;
	}
      if (index_entry->seg_idxs[pos] >= 0
	  && intl_identifier_casecmp (QO_SEG_NAME (QO_ENV_SEG (env, index_entry->seg_idxs[pos])),
				      column->info.name.original) == 0)
	{
	  return true;
	}
    }
  return false;
}

/*
 * qo_generate_bitmap_heap_scan () - make the plan of an index scan that reads its heap through a bitmap
 *   return: nothing
 *   infop(in): the info of the node
 *   nodep(in): the node
 *   ni_entryp(in): the index
 *   range_terms(in): the key range terms of the index scan just made
 *
 * Note: The plan competes with the index scan in key order and the sequential scan of the node, and with the joins
 *	 made of them, by its cost. qo_index_scan_new () drops it when the bitmap saves nothing or the key order
 *	 of the scan saves a sort.
 */
static void
qo_generate_bitmap_heap_scan (QO_INFO * infop, QO_NODE * nodep, QO_NODE_INDEX_ENTRY * ni_entryp, BITSET * range_terms)
{
  QO_PLANNER *planner = infop->planner;
  QO_PLAN *planp;

  if (planner == NULL || !qo_bitmap_heap_allowed (planner))
    {
      return;
    }
  /* a class hierarchy (a partitioned class) gets no min/max only scan: qo_plan_compute_iscan_sort_list () gives it no
   * order, so its scans read every row of the range and may go through the bitmap */
  if (!QO_NODE_IS_CLASS_HIERARCHY (nodep) && qo_index_holds_minmax_column (planner->env, ni_entryp->head, range_terms))
    {
      return;
    }
  planner->bitmap_heap_twin = true;
  planp = qo_index_scan_new (infop, nodep, ni_entryp, QO_SCANMETHOD_INDEX_SCAN, range_terms, NULL);
  planner->bitmap_heap_twin = false;
  (void) qo_check_plan_on_info (infop, planp);
}

/*
 * qo_bitmap_heap_gain () - what reading the heap rows of an index scan through a bitmap saves
 *   return: the cost of the lookup in key order less the cost of the bitmap heap scan; not positive when the scan
 *	     cannot be one
 *   planp(in): an index scan
 *
 * Note: An index scan looks its rows up in key order, one heap page fix a row. A bitmap heap scan first records
 *	 every row the index finds by heap page, then reads the recorded pages in file order, each once. Its cost
 *	 has one term a step: the tables and temp files made at its start, the heap's sectors listed, a mark a row, a record written and read a row when the workers' tables cannot hold
 *	 the pages, the pages put in order, the pages read once each at a price between a random and a sequential
 *	 read (the denser they lie, the closer to sequential), a row lookup on the page held. The index part costs
 *	 the same both ways, so only the heap parts are compared. The cost is that of a serial scan: the workers of
 *	 a parallel scan are decided after the plan and change neither side's share.
 */
static double
qo_bitmap_heap_gain (QO_PLAN * planp)
{
  QO_NODE *nodep;
  QO_INDEX_ENTRY *index_entryp;
  PT_NODE *spec;
  BITSET_ITERATOR iter;
  double heap_rows, opages, pages, tables, lookup_cost, bitmap_cost;
  size_t memory, buckets;
  int t;

  if (planp->plan_type != QO_PLANTYPE_SCAN || planp->plan_un.scan.scan_method != QO_SCANMETHOD_INDEX_SCAN
      || planp->plan_un.scan.index == NULL)
    {
      return 0.0;
    }
  nodep = planp->plan_un.scan.node;
  index_entryp = planp->plan_un.scan.index->head;
  spec = QO_NODE_ENTITY_SPEC (nodep);
  if (spec == NULL)
    {
      return 0.0;
    }
  if (qo_is_index_covering_scan (planp) || qo_is_index_iss_scan (planp) || qo_is_index_loose_scan (planp)
      || qo_plan_multi_range_opt (planp) || bitset_is_empty (&(planp->plan_un.scan.terms)) || index_entryp->orderby_skip
      || index_entryp->groupby_skip)
    {
      return 0.0;
    }
  /* rows that reach the heap: those the key range and the key filter leave. Counted here and not taken from
   * qo_iscan_cost (), which prices an index the statement forces at zero without counting anything. */
  heap_rows = (double) QO_NODE_NCARD (nodep);
  for (t = bitset_iterate (&(planp->plan_un.scan.terms), &iter); t != -1; t = bitset_next_member (&iter))
    {
      heap_rows *= QO_TERM_SELECTIVITY (QO_ENV_TERM (QO_NODE_ENV (nodep), t));
    }
  heap_rows = MIN (heap_rows, (double) QO_NODE_NCARD (nodep));
  for (t = bitset_iterate (&(planp->plan_un.scan.kf_terms), &iter); t != -1; t = bitset_next_member (&iter))
    {
      heap_rows *= QO_TERM_SELECTIVITY (QO_ENV_TERM (QO_NODE_ENV (nodep), t));
    }
  heap_rows = MAX (1.0, heap_rows);
  opages = MAX (1.0, (double) QO_NODE_TCARD (nodep));
  /* the distinct pages heap_rows rows lie on (Mackert and Lohman's estimate without a cache) */
  pages = MIN (opages, (2.0 * opages * heap_rows) / (2.0 * opages + heap_rows));
  /* page entries the table holds, as the scan sizes it from the server's index scan key buffer */
  memory = (size_t) MAX (prm_get_integer_value (PRM_ID_INDEX_SCAN_KEY_BUFFER_PAGES), 1) * DB_PAGESIZE;
  BITMAP_HEAP_TABLE_BUCKETS (buckets, memory);
  tables = (double) BITMAP_HEAP_TABLE_ENTRIES (memory, buckets);

  /* the lookup in key order as qo_iscan_cost () prices it: the pages its rows touch, each a random read, and a row */
  lookup_cost = MAX (1.0, qo_mackert_lohman_pages (opages, heap_rows)) * QO_COST_RANDOM_PAGE
    + heap_rows * (double) ISCAN_OID_ACCESS_OVERHEAD *(double) QO_CPU_WEIGHT;
  bitmap_cost = pages * (QO_COST_RANDOM_PAGE - (QO_COST_RANDOM_PAGE - QO_COST_SEQ_PAGE) * sqrt (pages / opages));
  bitmap_cost += (heap_rows * (BITMAP_HEAP_MARK_OVERHEAD + BITMAP_HEAP_LOOKUP_OVERHEAD)
		  + (pages > tables ? heap_rows * BITMAP_HEAP_RECORD_OVERHEAD : 0.0)
		  + pages * BITMAP_HEAP_PAGE_OVERHEAD
		  + BITMAP_HEAP_START_OVERHEAD
		  + (opages / (double) DISK_SECTOR_NPAGES) * BITMAP_HEAP_SECTOR_OVERHEAD) * (double) QO_CPU_WEIGHT;

  return lookup_cost - bitmap_cost;
}

static void
qo_scan_fprint (QO_PLAN * plan, FILE * f, int howfar)
{
  bool natural_desc_index = false;

  if (plan->plan_un.scan.node->entity_spec->info.spec.cte_pointer)
    {
      PT_NODE *spec = plan->plan_un.scan.node->entity_spec;
      if (spec->info.spec.cte_pointer->info.pointer.node->info.cte.recursive_part)
	{
	  fprintf (f, "\n" INDENTED_TITLE_FMT, (int) howfar, ' ', "recursive CTE: ");
	}
      else
	{
	  fprintf (f, "\n" INDENTED_TITLE_FMT, (int) howfar, ' ', "simple CTE:");
	}
    }
  else
    {
      fprintf (f, "\n" INDENTED_TITLE_FMT, (int) howfar, ' ', "class:");
    }

  qo_node_fprint (plan->plan_un.scan.node, f);

  if (qo_is_interesting_order_scan (plan))
    {
      fprintf (f, "\n" INDENTED_TITLE_FMT, (int) howfar, ' ', "index: ");
      fprintf (f, "%s ", plan->plan_un.scan.index->head->constraints->name);

      qo_termset_fprint ((plan->info)->env, &plan->plan_un.scan.terms, f);

      /* print index covering */
      if (qo_is_index_covering_scan (plan))
	{
	  if (bitset_cardinality (&(plan->plan_un.scan.terms)) > 0)
	    {
	      fprintf (f, " ");
	    }
	  fprintf (f, "(covers)");
	}

      if (qo_is_index_iss_scan (plan))
	{
	  fprintf (f, " (index skip scan)");
	}

      if (qo_is_index_loose_scan (plan))
	{
	  fprintf (f, " (loose index scan on prefix %d)", plan->plan_un.scan.index->head->ils_prefix_len);
	}

      if (qo_plan_multi_range_opt (plan))
	{
	  fprintf (f, " (multi_range_opt)");
	}

      if (plan->plan_un.scan.bitmap_heap)
	{
	  fprintf (f, " (bitmap heap scan)");
	}

      if (plan->plan_un.scan.index && plan->plan_un.scan.index->head->use_descending)
	{
	  fprintf (f, " (desc_index)");
	  natural_desc_index = true;
	}

      if (!natural_desc_index && (QO_ENV_PT_TREE (plan->info->env)->info.query.q.select.hint & PT_HINT_USE_IDX_DESC))
	{
	  fprintf (f, " (desc_index forced)");
	}

      if (!bitset_is_empty (&(plan->plan_un.scan.kf_terms)))
	{
	  fprintf (f, "\n" INDENTED_TITLE_FMT, (int) howfar, ' ', "filtr: ");
	  qo_termset_fprint ((plan->info)->env, &(plan->plan_un.scan.kf_terms), f);
	}
    }
}

/*
 * qo_scan_info () -
 *   return:
 *   plan(in):
 *   f(in):
 *   howfar(in):
 */
static void
qo_scan_info (QO_PLAN * plan, FILE * f, int howfar)
{
  qo_scan_info_internal (plan, f, howfar, false);
}

/*
 * qo_scan_info_internal () - qo_scan_info () for a scan whose parallelism the parent decided
 *   return:
 *   plan(in):
 *   f(in):
 *   howfar(in):
 *   parallel_scan(in): the parent join counted this scan as run in parallel
 */
static void
qo_scan_info_internal (QO_PLAN * plan, FILE * f, int howfar, bool parallel_scan)
{
  QO_NODE *node = plan->plan_un.scan.node;
  int i, n = 1;
  const char *name;
  char buf[257] = { '\0', };

  if (parallel_scan)
    {
      fprintf (f, "\n%*cParallel %c%s(", (int) howfar, ' ', tolower ((plan->vtbl)->info_string[0]),
	       (plan->vtbl)->info_string + 1);
    }
  else
    {
      fprintf (f, "\n%*c%s(", (int) howfar, ' ', (plan->vtbl)->info_string);
    }
  if (QO_NODE_INFO (node))
    {
      for (i = 0, n = QO_NODE_INFO_N (node); i < n; i++)
	{
	  name = QO_NODE_INFO (node)->info[i].name;
	  fprintf (f, "%s ", (name ? name : "(anon)"));
	}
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

  if (qo_is_iscan (plan) || qo_is_iscan_from_orderby (plan) || qo_is_iscan_from_analytic (plan))
    {
      BITSET_ITERATOR bi;
      QO_ENV *env;
      int i;
      const char *separator;
      bool natural_desc_index = false;

      env = (plan->info)->env;
      separator = ", ";

      fprintf (f, "%s%s", separator, plan->plan_un.scan.index->head->constraints->name);

      for (i = bitset_iterate (&(plan->plan_un.scan.terms), &bi); i != -1; i = bitset_next_member (&bi))
	{
	  fprintf (f, "%s%s", separator, qo_term_string (QO_ENV_TERM (env, i), buf));
	  separator = " and ";
	}
      if (bitset_cardinality (&(plan->plan_un.scan.kf_terms)) > 0)
	{
	  separator = ", [";
	  for (i = bitset_iterate (&(plan->plan_un.scan.kf_terms), &bi); i != -1; i = bitset_next_member (&bi))
	    {
	      fprintf (f, "%s%s", separator, qo_term_string (QO_ENV_TERM (env, i), buf));
	      separator = " and ";
	    }
	  fprintf (f, "]");
	}

      /* print index covering */
      if (qo_is_index_covering_scan (plan))
	{
	  fprintf (f, " (covers)");
	}

      if (qo_is_index_iss_scan (plan))
	{
	  fprintf (f, " (index skip scan)");
	}

      if (qo_is_index_loose_scan (plan))
	{
	  fprintf (f, " (loose index scan on prefix %d)", plan->plan_un.scan.index->head->ils_prefix_len);
	}

      if (qo_plan_multi_range_opt (plan))
	{
	  fprintf (f, " (multi_range_opt)");
	}

      if (plan->plan_un.scan.bitmap_heap)
	{
	  fprintf (f, " (bitmap heap scan)");
	}

      if (plan->plan_un.scan.index && plan->plan_un.scan.index->head->use_descending)
	{
	  fprintf (f, " (desc_index)");
	  natural_desc_index = true;
	}

      if (!natural_desc_index && (QO_ENV_PT_TREE (plan->info->env)->info.query.q.select.hint & PT_HINT_USE_IDX_DESC))
	{
	  fprintf (f, " (desc_index forced)");
	}
    }

  fprintf (f, ")");
}


/*
 * qo_sort_new () -
 *   return:
 *   root(in):
 *   order(in):
 *   sort_type(in):
 */
static QO_PLAN *
qo_sort_new (QO_PLAN * root, QO_EQCLASS * order, SORT_TYPE sort_type)
{
  QO_PLAN *subplan, *plan;

  subplan = root;

  if (sort_type == SORT_TEMP)
    {				/* is not top-level plan */
      /* skip out top-level sort plan */
      for (; subplan && subplan->plan_type == QO_PLANTYPE_SORT && subplan->plan_un.sort.sort_type != SORT_LIMIT;
	   subplan = subplan->plan_un.sort.subplan)
	{
	  if (subplan->top_rooted && subplan->plan_un.sort.sort_type != SORT_TEMP)
	    {
	      ;			/* skip and go ahead */
	    }
	  else
	    {
	      break;		/* is not top-level sort plan */
	    }
	}

      /* check for dummy sort plan */
      if (order == QO_UNORDERED && subplan != NULL && subplan->plan_type == QO_PLANTYPE_SORT)
	{
	  return qo_plan_add_ref (root);
	}

      /* skip out empty sort plan */
      for (; subplan && subplan->plan_type == QO_PLANTYPE_SORT && subplan->plan_un.sort.sort_type != SORT_LIMIT;
	   subplan = subplan->plan_un.sort.subplan)
	{
	  if (!bitset_is_empty (&(subplan->sarged_terms)))
	    {
	      break;
	    }
	}
    }

  if (subplan == NULL)
    {
      return NULL;
    }

  plan = qo_plan_malloc ((subplan->info)->env);
  if (plan == NULL)
    {
      return NULL;
    }

  plan->info = subplan->info;
  plan->refcount = 0;
  plan->top_rooted = subplan->top_rooted;
  plan->well_rooted = false;
  plan->iscan_sort_list = NULL;
  plan->analytic_eval_list = NULL;
  plan->order = order;
  plan->plan_type = QO_PLANTYPE_SORT;
  plan->vtbl = &qo_sort_plan_vtbl;

  plan->plan_un.sort.sort_type = sort_type;
  plan->plan_un.sort.subplan = qo_plan_add_ref (subplan);
  plan->plan_un.sort.xasl = NULL;	/* To be determined later */

  plan->multi_range_opt_use = PLAN_MULTI_RANGE_OPT_NO;
  plan->has_sort_limit = (sort_type == SORT_LIMIT || subplan->has_sort_limit);
  plan->need_final_sort = subplan->need_final_sort;
  /* only the top plan tells qo_planner_search () to scan the index backward (qo_set_use_desc ()): a sort keeps the
   * direction its subplan's GROUP BY or ORDER BY skip asked for */
  plan->use_iscan_descending = subplan->use_iscan_descending;

  qo_plan_compute_cost (plan);
  if (sort_type == SORT_GROUPBY || sort_type == SORT_DISTINCT)
    {
      qo_estimate_ngroups (plan, sort_type);
    }

  plan = qo_top_plan_new (plan);

  return plan;
}

/*
 * qo_distinct_new () - build a plan that reads the subplan once into a temporary file, keeping one row per
 *      distinct value of the columns the rest of the query reads from that side
 *   return: the new plan, or NULL
 *   subplan(in): the plan whose rows are to be collected
 *   distinct_info(in): the info node that holds the plans of this side read that way; its cardinality is what
 *		    the removal leaves behind, which is why the plan cannot share the subplan's info
 *   order(in): the order a merge join asks of this side, or QO_UNORDERED
 *
 * Note: which columns those are follows from the plan itself -- only the ones the rest of the query needs
 *       are projected out of a node (qo_compute_projected_segs ()).  For the inner of a SEMI JOIN they are
 *       the join columns, since nothing else in the query may read that side.  Once the duplicates are gone
 *       an ordinary join over these rows returns each outer row at most once, which is what lets the planner
 *       read this side first instead of once per outer row.
 *
 *       Unlike qo_sort_new (), this does not go through qo_top_plan_new (): the plan belongs inside a join,
 *       not at the top of the query.
 */
static QO_PLAN *
qo_distinct_new (QO_PLAN * subplan, QO_INFO * distinct_info, QO_EQCLASS * order)
{
  QO_PLAN *plan;

  if (subplan == NULL || subplan->info == NULL || distinct_info == NULL)
    {
      return NULL;
    }

  plan = qo_plan_malloc ((subplan->info)->env);
  if (plan == NULL)
    {
      return NULL;
    }

  plan->info = distinct_info;
  plan->refcount = 0;
  plan->top_rooted = false;
  plan->well_rooted = false;
  plan->iscan_sort_list = NULL;
  plan->analytic_eval_list = NULL;
  plan->order = order;
  plan->plan_type = QO_PLANTYPE_SORT;
  plan->vtbl = &qo_sort_plan_vtbl;

  plan->plan_un.sort.sort_type = SORT_DISTINCT;
  plan->plan_un.sort.subplan = qo_plan_add_ref (subplan);
  plan->plan_un.sort.xasl = NULL;

  plan->multi_range_opt_use = PLAN_MULTI_RANGE_OPT_NO;
  plan->has_sort_limit = subplan->has_sort_limit;
  plan->need_final_sort = subplan->need_final_sort;

  qo_plan_compute_cost (plan);

  return plan;
}

/*
 * qo_sort_walk () -
 *   return:
 *   plan(in):
 *   child_fn(in):
 *   child_data(in):
 *   parent_fn(in):
 *   parent_data(in):
 */
static void
qo_sort_walk (QO_PLAN * plan, void (*child_fn) (QO_PLAN *, void *), void *child_data,
	      void (*parent_fn) (QO_PLAN *, void *), void *parent_data)
{
  if (child_fn)
    {
      (*child_fn) (plan->plan_un.sort.subplan, child_data);
    }
  if (parent_fn)
    {
      (*parent_fn) (plan, parent_data);
    }
}

static void
qo_sort_fprint (QO_PLAN * plan, FILE * f, int howfar)
{
  switch (plan->plan_un.sort.sort_type)
    {
    case SORT_TEMP:
      fprintf (f, "\n" INDENTED_TITLE_FMT, (int) howfar, ' ', "order:");
      qo_eqclass_fprint_wrt (plan->order, &(plan->info->nodes), f);
      break;

    case SORT_LIMIT:
      fprintf (f, "(sort limit)");
      break;

    case SORT_GROUPBY:
      fprintf (f, "(group by)");
      break;

    case SORT_ORDERBY:
      fprintf (f, "(order by)");
      break;

    case SORT_DISTINCT:
      fprintf (f, "(distinct)");
      break;

    default:
      break;
    }

  qo_plan_fprint (plan->plan_un.sort.subplan, f, howfar, "subplan: ");
}

/*
 * qo_sort_info () -
 *   return:
 *   plan(in):
 *   f(in):
 *   howfar(in):
 */
static void
qo_sort_info (QO_PLAN * plan, FILE * f, int howfar)
{

  switch (plan->plan_un.sort.sort_type)
    {
    case SORT_TEMP:
      if (plan->order != QO_UNORDERED)
	{
#if 0
	  /*
	   * Don't bother printing these out; they're almost always
	   * superfluous from the standpoint of a naive user trying to
	   * figure out what's going on.
	   */
	  fprintf (f, "\n%*c%s(", (int) howfar, ' ', (plan->vtbl)->info_string);
	  qo_eqclass_fprint_wrt (plan->order, &(plan->info->nodes), f);
	  fprintf (f, ")");
#endif
	}
      break;
    case SORT_LIMIT:
      fprintf (f, "\n%*c%s(%s)", (int) howfar, ' ', (plan->vtbl)->info_string, "sort limit");
      howfar += INDENT_INCR;
      break;
    case SORT_GROUPBY:
      fprintf (f, "\n%*c%s(%s)", (int) howfar, ' ', (plan->vtbl)->info_string, "group by");
      howfar += INDENT_INCR;
      break;

    case SORT_ORDERBY:
      fprintf (f, "\n%*c%s(%s)", (int) howfar, ' ', (plan->vtbl)->info_string, "order by");
      howfar += INDENT_INCR;
      break;

    case SORT_DISTINCT:
      fprintf (f, "\n%*c%s(%s)", (int) howfar, ' ', (plan->vtbl)->info_string, "distinct");
      howfar += INDENT_INCR;
      break;

    default:
      break;
    }

  qo_plan_lite_print (plan->plan_un.sort.subplan, f, howfar);
}

/*
 * qo_sort_cost () -
 *   return:
 *   planp(in):
 */
static void
qo_sort_cost (QO_PLAN * planp)
{
  QO_PLAN *subplanp;

  subplanp = planp->plan_un.sort.subplan;

  /* for worst cost */
  if (subplanp->fixed_cpu_cost == QO_INFINITY || subplanp->fixed_io_cost == QO_INFINITY
      || subplanp->variable_cpu_cost == QO_INFINITY || subplanp->variable_io_cost == QO_INFINITY)
    {
      qo_worst_cost (planp);
      return;
    }

  if (subplanp->plan_type == QO_PLANTYPE_SORT && planp->plan_un.sort.sort_type == SORT_TEMP)
    {
      /* This plan won't actually incur any runtime cost because it won't actually exist (its sort spec will supersede
       * the sort spec of the subplan).  We can't just clobber the sort spec on the lower plan because it might be
       * shared by others.
       */
      planp->fixed_cpu_cost = subplanp->fixed_cpu_cost;
      planp->fixed_io_cost = subplanp->fixed_io_cost;
      planp->variable_cpu_cost = subplanp->variable_cpu_cost;
      planp->variable_io_cost = subplanp->variable_io_cost;
    }
  else if (planp->plan_un.sort.sort_type == SORT_LIMIT)
    {
      if (subplanp->plan_type == QO_PLANTYPE_SORT)
	{
	  /* No sense in having a STOP plan above a SORT plan */
	  qo_worst_cost (planp);
	}

      if (qo_is_iscan_from_orderby (subplanp))
	{
	  double save_ncard = QO_NODE_NCARD (subplanp->plan_un.scan.node);
	  QO_NODE_NCARD (subplanp->plan_un.scan.node) = (double) db_get_bigint (&QO_ENV_LIMIT_VALUE (planp->info->env));
	  /* the scan is priced as one of LIMIT rows: not charged for a share of them on top (CBRD-28111) */
	  planp->info->planner->sort_limit_costing = true;
	  (*(subplanp->vtbl)->cost_fn) (subplanp);
	  planp->info->planner->sort_limit_costing = false;
	  QO_NODE_NCARD (subplanp->plan_un.scan.node) = save_ncard;
	}

      /* SORT-LIMIT plan has the same cost as the subplan (since actually sorting items in memory is not a big
       * drawback. Costs improvements will be applied when we consider joining this plan with other plans
       */
      planp->fixed_cpu_cost = subplanp->fixed_cpu_cost;
      planp->fixed_io_cost = subplanp->fixed_io_cost;
      planp->variable_cpu_cost = QO_PLAN_VARIABLE_CPU_COST_WHOLE (subplanp);
      planp->variable_io_cost = QO_PLAN_VARIABLE_IO_COST_WHOLE (subplanp);
      qo_plan_uncover_cost (subplanp, false, &planp->variable_io_cost, &planp->variable_cpu_cost);
    }
  else
    {
      QO_EQCLASS *order;
      double objects, pages, result_size;

      order = planp->order;
      objects = (subplanp->info)->cardinality;
      result_size = objects * (double) (subplanp->info)->projected_size;
      pages = result_size / (double) IO_PAGESIZE;
      if (pages < 1.0)
	{
	  pages = 1.0;
	}

      /* The cost (in io's) of just setting up a list file.  This is mostly to discourage the optimizer from choosing
       * merge join for joins of little classes.
       */
      planp->fixed_cpu_cost = subplanp->fixed_cpu_cost + QO_PLAN_VARIABLE_CPU_COST_WHOLE (subplanp) + TEMP_SETUP_COST;
      planp->fixed_io_cost = subplanp->fixed_io_cost + QO_PLAN_VARIABLE_IO_COST_WHOLE (subplanp);
      planp->variable_cpu_cost = (planp->info)->cardinality * (double) QO_CPU_WEIGHT;
      /* the list file is written and re-read in order: sequential unit price. TEMP_SETUP_COST
       * above is a CPU-side policy offset, not a page count, and is not priced. */
      planp->variable_io_cost =
	MAX (1.0, (planp->info)->cardinality * (double) (subplanp->info)->projected_size / (double) IO_PAGESIZE)
	* QO_COST_SEQ_PAGE;

      /* a plan with an info of its own (qo_distinct_new ()) sorts to remove the duplicates whatever the order */
      if ((order != QO_UNORDERED && order != subplanp->order) || planp->info != subplanp->info)
	{
	  planp->fixed_io_cost += qo_sort_io_cost (objects, pages);
	}
    }

#if TEST_DUMP_PLAN_SORT_COST
  fprintf (stdout, "\nSort Cost: \n");
  fprintf (stdout, "  -    Fixed CPU Cost: %lf\n", planp->fixed_cpu_cost);
  fprintf (stdout, "  -    Fixed I/O Cost: %lf\n", planp->fixed_io_cost);
  fprintf (stdout, "  - Variable CPU Cost: %lf\n", planp->variable_cpu_cost);
  fprintf (stdout, "  - Variable I/O Cost: %lf\n", planp->variable_io_cost);
  fprintf (stdout, "  -    Total     Cost: %lf\n",
	   planp->fixed_cpu_cost + planp->fixed_io_cost + planp->variable_cpu_cost + planp->variable_io_cost);
  if (planp->vtbl != NULL)
    {
      // qo_plan_lite_print (planp, stdout, 0);
      qo_plan_fprint (planp, stdout, 0, NULL);
      fprintf (stdout, "\n");
    }
  fprintf (stdout, "\n");
#endif /* TEST_DUMP_PLAN_SORT_COST */
}

/*
 * qo_sort_io_cost () - io cost of sorting a temp list file
 *   return: cost
 *   objects(in): number of tuples
 *   pages(in): number of pages
 */
static double
qo_sort_io_cost (double objects, double pages)
{
  double sort_io = 0.0;

  if (objects > 1.0)
    {
      if (pages < (double) prm_get_integer_value (PRM_ID_SR_NBUFFERS))
	{
	  /* We can sort the result in memory without any additional io costs. Assume cpu costs are n*log(n) in
	   * number of recors.
	   */
	  sort_io = (double) QO_CPU_WEIGHT *objects * log2 (objects);
	}
      else
	{
	  /* External merge sort: the initial pass writes every page once into runs of the
	   * sort-buffer size, then each merge pass costs one full sweep over the data
	   * (reviewer calibration against 1M..100M-row DISTINCT sorts matches the 1x-per-pass
	   * charge; pricing read+write as 2x moved the estimate away from the measurements).
	   * The executor merges at most SORT_MERGE_FAN_IN runs per pass, so the number of
	   * passes is ceil (log_fan_in (runs)) -- the old log3 (pages / 4) model used a fixed
	   * fan-in of 3 over the raw page count and patched its overpricing with an arbitrary
	   * *0.1 cache guess. */
	  double runs = MAX (pages / MAX (2.0, (double) prm_get_integer_value (PRM_ID_SR_NBUFFERS)), 1.0);
	  double merge_passes = ceil (log (runs) / log (SORT_MERGE_FAN_IN));

	  /* initial run formation + merge passes, all sequential temp-file IO */
	  sort_io = pages * (1.0 + merge_passes) * QO_COST_SEQ_PAGE;
	}
    }

  return sort_io;
}

/*
 * qo_mjoin_input_sort_io_cost () - io cost of sorting a merge join input temp file
 *   return: cost
 *   sortp(in): SORT_TEMP plan over the input
 */
static double
qo_mjoin_input_sort_io_cost (QO_PLAN * sortp)
{
  QO_PLAN *subplanp;
  double objects, pages;

  if (sortp->plan_type != QO_PLANTYPE_SORT)
    {
      return 0.0;
    }

  subplanp = sortp->plan_un.sort.subplan;
  objects = (subplanp->info)->cardinality;
  pages = objects * (double) (subplanp->info)->projected_size / (double) IO_PAGESIZE;
  if (pages < 1.0)
    {
      pages = 1.0;
    }

  return qo_sort_io_cost (objects, pages);
}

/*
 * qo_mjoin_sort_segs () - the columns a merge join output is sorted by, in its compare order
 *   return: number of positions, -1 if the output order cannot be described
 *   join(in): merge join plan
 *   outer_segs(out): per position, the outer column of the join term
 *   inner_segs(out): per position, the inner column when it holds the same values as the outer one, else -1
 *
 * Note: the output follows the outer rows, which are sorted by the merge columns.
 */
static int
qo_mjoin_sort_segs (QO_PLAN * join, int *outer_segs, int *inner_segs)
{
  QO_ENV *env = join->info->env;
  PARSER_CONTEXT *parser = QO_ENV_PARSER (env);
  BITSET term_segs;
  BITSET_ITERATOR iter;
  TP_DOMAIN *outer_dom, *inner_dom;
  int term_ids[QO_MJOIN_MAX_SORT_TERMS];
  int nterms, t, k;

  nterms = bitset_cardinality (&(join->plan_un.join.join_terms));
  if (nterms <= 0 || nterms > QO_MJOIN_MAX_SORT_TERMS
      || !qo_mjoin_terms_are_names (env, &(join->plan_un.join.join_terms)))
    {
      return -1;
    }

  if (join->plan_un.join.nordered_terms > 0)
    {
      memcpy (term_ids, join->plan_un.join.ordered_terms, sizeof (int) * join->plan_un.join.nordered_terms);
    }
  else
    {
      for (t = bitset_iterate (&(join->plan_un.join.join_terms), &iter), k = 0; t != -1;
	   t = bitset_next_member (&iter), k++)
	{
	  term_ids[k] = t;
	}
    }

  bitset_init (&term_segs, env);

  for (k = 0; k < nterms; k++)
    {
      bitset_assign (&term_segs, &(QO_TERM_SEGS (QO_ENV_TERM (env, term_ids[k]))));
      bitset_intersect (&term_segs, &(join->plan_un.join.outer->info->projected_segs));
      outer_segs[k] = bitset_first_member (&term_segs);

      bitset_assign (&term_segs, &(QO_TERM_SEGS (QO_ENV_TERM (env, term_ids[k]))));
      bitset_intersect (&term_segs, &(join->plan_un.join.inner->info->projected_segs));
      inner_segs[k] = bitset_first_member (&term_segs);

      if (outer_segs[k] == -1)
	{
	  bitset_delset (&term_segs);
	  return -1;
	}

      /* an equality of identical domains makes the inner column carry the outer values */
      if (inner_segs[k] != -1)
	{
	  outer_dom = pt_xasl_node_to_domain (parser, QO_SEG_PT_NODE (QO_ENV_SEG (env, outer_segs[k])));
	  inner_dom = pt_xasl_node_to_domain (parser, QO_SEG_PT_NODE (QO_ENV_SEG (env, inner_segs[k])));
	  if (outer_dom == NULL || inner_dom == NULL || !tp_domain_match (outer_dom, inner_dom, TP_EXACT_MATCH))
	    {
	      inner_segs[k] = -1;
	    }
	}
    }

  bitset_delset (&term_segs);

  return nterms;
}

/*
 * qo_mjoin_input_sorted () - checks whether a merge join input already arrives in an order the merge can use
 *   return: true if the input yields all join columns in its own sort order
 *   input(in): outer or inner plan before it is wrapped in a temp file
 *   order(in): merge order (eqclass of the first join term)
 *   join_terms(in): merge join terms
 *   sort_uncharged(out): true if the input declares the merge order but must still be sorted
 *   term_order(out): join term indexes rearranged in the sort order of the input (QO_MJOIN_MAX_SORT_TERMS entries)
 *   term_cnt(out): number of entries in term_order
 *
 * Note: the input is an index scan, or the temp file of a lower inner merge join.
 */
static bool
qo_mjoin_input_sorted (QO_PLAN * input, QO_EQCLASS * order, BITSET * join_terms, bool * sort_uncharged, int *term_order,
		       int *term_cnt)
{
  QO_ENV *env;
  QO_TERM *term;
  QO_PLAN *lower;
  PT_NODE *expr, *side, *other;
  PARSER_CONTEXT *parser;
  TP_DOMAIN *side_dom, *other_dom;
  BITSET term_segs;
  BITSET_ITERATOR iter;
  int pos_segs[QO_MJOIN_MAX_SORT_TERMS], alt_segs[QO_MJOIN_MAX_SORT_TERMS];
  int term_ids[QO_MJOIN_MAX_SORT_TERMS], term_seg[QO_MJOIN_MAX_SORT_TERMS], term_pos[QO_MJOIN_MAX_SORT_TERMS];
  int nterms, npos, nused, t, i, k, n;
  bool covered = true;

  *sort_uncharged = false;
  *term_cnt = 0;

  if (!prm_get_bool_value (PRM_ID_OPTIMIZER_ENABLE_MERGE_JOIN) || input == NULL || input->has_sort_limit
      || order == QO_UNORDERED || input->order != order)
    {
      return false;
    }

  lower = NULL;
  if (input->plan_type == QO_PLANTYPE_SORT && input->plan_un.sort.sort_type == SORT_TEMP)
    {
      lower = input->plan_un.sort.subplan;
      if (lower == NULL || lower->plan_type != QO_PLANTYPE_JOIN
	  || lower->plan_un.join.join_method != QO_JOINMETHOD_MERGE_JOIN || lower->plan_un.join.join_type != JOIN_INNER
	  || lower->has_sort_limit)
	{
	  return false;
	}
    }
  else if (input->plan_type != QO_PLANTYPE_SCAN)
    {
      return false;
    }

  env = input->info->env;
  parser = QO_ENV_PARSER (env);
  nterms = bitset_cardinality (join_terms);
  if (nterms <= 0 || nterms > QO_MJOIN_MAX_SORT_TERMS)
    {
      *sort_uncharged = true;
      return false;
    }

  bitset_init (&term_segs, env);

  n = 0;
  for (t = bitset_iterate (join_terms, &iter); t != -1 && covered; t = bitset_next_member (&iter))
    {
      term = QO_ENV_TERM (env, t);
      expr = QO_TERM_PT_EXPR (term);
      if (expr == NULL || expr->node_type != PT_EXPR)
	{
	  covered = false;
	  break;
	}

      /* the side of this input, picked as gen_outer () does */
      BITSET_CLEAR (term_segs);
      qo_expr_segs (env, pt_left_part (expr), &term_segs);
      if (bitset_intersects (&term_segs, &(input->info->projected_segs)))
	{
	  side = pt_left_part (expr);
	}
      else
	{
	  side = pt_eq_right_part (expr);
	}

      if (side == NULL || !pt_is_name_node (side))
	{
	  covered = false;
	  break;
	}

      /* the merge compares against the other side's column: its ordering must agree with this column's */
      other = (side == pt_left_part (expr)) ? pt_right_part (expr) : pt_left_part (expr);
      if (other != NULL && expr->info.expr.op == PT_RANGE && other->node_type == PT_EXPR)
	{
	  other = other->info.expr.arg1;
	}
      side_dom = pt_xasl_node_to_domain (parser, side);
      other_dom = (other != NULL) ? pt_xasl_node_to_domain (parser, other) : NULL;
      if (side_dom == NULL || other_dom == NULL
	  || !(tp_domain_match (side_dom, other_dom, TP_EXACT_MATCH)
	       || (TP_IS_NUMERIC_TYPE (TP_DOMAIN_TYPE (side_dom)) && TP_IS_NUMERIC_TYPE (TP_DOMAIN_TYPE (other_dom)))))
	{
	  covered = false;
	  break;
	}

      bitset_assign (&term_segs, &(QO_TERM_SEGS (term)));
      bitset_intersect (&term_segs, &(input->info->projected_segs));
      term_ids[n] = t;
      term_seg[n] = bitset_first_member (&term_segs);
      if (term_seg[n] == -1)
	{
	  covered = false;
	  break;
	}
      n++;
    }

  bitset_delset (&term_segs);

  npos = 0;
  if (covered)
    {
      if (lower != NULL)
	{
	  npos = qo_mjoin_sort_segs (lower, pos_segs, alt_segs);
	}
      else
	{
	  npos = qo_iscan_sort_segs (input, pos_segs, n);
	  for (k = 0; k < npos; k++)
	    {
	      alt_segs[k] = -1;
	    }
	}
      covered = (npos > 0);
    }

  if (covered)
    {
      /* each join column takes the first sort position it matches; the positions used must be a prefix */
      nused = 0;
      for (i = 0; i < n && covered; i++)
	{
	  for (k = 0; k < npos && pos_segs[k] != term_seg[i] && alt_segs[k] != term_seg[i]; k++)
	    {
	      ;
	    }
	  term_pos[i] = k;
	  covered = (k < npos);
	  nused = MAX (nused, k + 1);
	}

      for (k = 0; k < nused && covered; k++)
	{
	  for (i = 0; i < n && term_pos[i] != k; i++)
	    {
	      ;
	    }
	  covered = (i < n);
	}
    }

  if (covered)
    {
      for (k = 0; k < nused; k++)
	{
	  for (i = 0; i < n; i++)
	    {
	      if (term_pos[i] == k)
		{
		  term_order[(*term_cnt)++] = term_ids[i];
		}
	    }
	}
      assert (*term_cnt == n);
    }

  *sort_uncharged = !covered;
  return covered;
}

/*
 * qo_mjoin_terms_are_names () - checks whether both sides of every merge join term are plain columns
 *   return: true if no join term needs an expression column
 *   env(in): optimizer environment
 *   join_terms(in): merge join terms
 */
static bool
qo_mjoin_terms_are_names (QO_ENV * env, BITSET * join_terms)
{
  BITSET_ITERATOR iter;
  PT_NODE *expr, *rhs;
  int t;

  for (t = bitset_iterate (join_terms, &iter); t != -1; t = bitset_next_member (&iter))
    {
      expr = QO_TERM_PT_EXPR (QO_ENV_TERM (env, t));
      if (expr == NULL || expr->node_type != PT_EXPR)
	{
	  return false;
	}

      rhs = pt_eq_right_part (expr);

      if (!pt_is_name_node (pt_left_part (expr)) || rhs == NULL || !pt_is_name_node (rhs))
	{
	  return false;
	}
    }

  return true;
}

/*
 * qo_plan_has_sorted_mjoin_input () - checks whether a merge join in the plan reads an index scan as is
 *   return: true if found
 *   plan(in): plan tree
 */
static bool
qo_plan_has_sorted_mjoin_input (QO_PLAN * plan)
{
  if (plan == NULL)
    {
      return false;
    }

  switch (plan->plan_type)
    {
    case QO_PLANTYPE_SORT:
      return qo_plan_has_sorted_mjoin_input (plan->plan_un.sort.subplan);

    case QO_PLANTYPE_FOLLOW:
      return qo_plan_has_sorted_mjoin_input (plan->plan_un.follow.head);

    case QO_PLANTYPE_JOIN:
      if (plan->plan_un.join.join_method == QO_JOINMETHOD_MERGE_JOIN
	  && (plan->plan_un.join.outer_sorted || plan->plan_un.join.inner_sorted))
	{
	  return true;
	}
      return (qo_plan_has_sorted_mjoin_input (plan->plan_un.join.outer)
	      || qo_plan_has_sorted_mjoin_input (plan->plan_un.join.inner));

    default:
      return false;
    }
}

/*
 * qo_plan_compute_mjoin_sort_list () - computes the sort list of the merge join output that reaches the top plan
 *   return: PT_SORT_SPEC list (ascending), or NULL
 *   root(in): top plan
 *   order_by(in): ORDER BY list; selects the outer or the inner column of each merge position
 *
 * Note: only plans that return the rows of their outer side in order are walked through.
 */
static PT_NODE *
qo_plan_compute_mjoin_sort_list (QO_PLAN * root, PT_NODE * order_by)
{
  QO_PLAN *plan;
  QO_ENV *env;
  PARSER_CONTEXT *parser;
  PT_NODE *tree, *sort_list = NULL, *sort, *col, *ord;
  QFILE_TUPLE_VALUE_POSITION pos_descr, inner_descr;
  int outer_segs[QO_MJOIN_MAX_SORT_TERMS], inner_segs[QO_MJOIN_MAX_SORT_TERMS];
  int npos, k, j;

  plan = root;
  while (plan != NULL
	 && !(plan->plan_type == QO_PLANTYPE_JOIN && plan->plan_un.join.join_method == QO_JOINMETHOD_MERGE_JOIN))
    {
      switch (plan->plan_type)
	{
	case QO_PLANTYPE_SORT:
	  plan = (plan->plan_un.sort.sort_type == SORT_TEMP) ? plan->plan_un.sort.subplan : NULL;
	  break;

	case QO_PLANTYPE_FOLLOW:
	  plan = plan->plan_un.follow.head;
	  break;

	case QO_PLANTYPE_JOIN:
	  plan = ((plan->plan_un.join.join_method == QO_JOINMETHOD_NL_JOIN
		   || plan->plan_un.join.join_method == QO_JOINMETHOD_IDX_JOIN)
		  && !qo_nl_inner_reruns_outer (plan->plan_un.join.inner)) ? plan->plan_un.join.outer : NULL;
	  break;

	default:
	  plan = NULL;
	  break;
	}
    }

  if (plan == NULL || (plan->plan_un.join.join_type != JOIN_INNER && plan->plan_un.join.join_type != JOIN_LEFT))
    {
      return NULL;
    }

  env = plan->info->env;
  parser = QO_ENV_PARSER (env);
  tree = QO_ENV_PT_TREE (env);

  npos = qo_mjoin_sort_segs (plan, outer_segs, inner_segs);

  for (k = 0, ord = order_by; k < npos; k++, ord = (ord != NULL) ? ord->next : NULL)
    {
      pt_to_pos_descr (parser, &pos_descr, QO_SEG_PT_NODE (QO_ENV_SEG (env, outer_segs[k])), tree, NULL, false);

      /* only an inner join returns the inner column equal to the outer one; a left join pads it with NULL */
      if (ord != NULL && pos_descr.pos_no != ord->info.sort_spec.pos_descr.pos_no && inner_segs[k] != -1
	  && plan->plan_un.join.join_type == JOIN_INNER)
	{
	  pt_to_pos_descr (parser, &inner_descr, QO_SEG_PT_NODE (QO_ENV_SEG (env, inner_segs[k])), tree, NULL, false);
	  if (inner_descr.pos_no == ord->info.sort_spec.pos_descr.pos_no)
	    {
	      pos_descr = inner_descr;
	    }
	}

      if (pos_descr.pos_no <= 0)
	{
	  break;
	}

      for (col = tree->info.query.q.select.list, j = 1; j < pos_descr.pos_no && col; j++)
	{
	  col = col->next;
	}

      if (col == NULL)
	{
	  break;
	}

      sort = parser_new_node (parser, PT_SORT_SPEC);
      if (sort == NULL)
	{
	  PT_ERRORm (parser, col, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_OUT_OF_MEMORY);
	  break;
	}

      sort->info.sort_spec.expr = pt_point (parser, pt_get_end_path_node (col));
      sort->info.sort_spec.pos_descr = pos_descr;
      sort->info.sort_spec.asc_or_desc = PT_ASC;

      sort_list = parser_append_node (sort, sort_list);
    }

  return sort_list;
}

/*
 * qo_join_new () -
 *   return:
 *   info(in):
 *   join_type(in):
 *   join_method(in):
 *   outer(in):
 *   inner(in):
 *   join_terms(in):
 *   duj_terms(in):
 *   afj_terms(in):
 *   sarged_terms(in):
 *   pinned_subqueries(in):
 */
static QO_PLAN *
qo_join_new (QO_INFO * info, JOIN_TYPE join_type, QO_JOINMETHOD join_method, QO_PLAN * outer, QO_PLAN * inner,
	     BITSET * join_terms, BITSET * duj_terms, BITSET * afj_terms, BITSET * sarged_terms,
	     BITSET * pinned_subqueries, BITSET * hash_terms)
{
  QO_PLAN *plan = NULL;
  QO_NODE *node = NULL;
  PT_NODE *spec = NULL;
  BITSET sarg_out_terms;
  bool outer_sorted = false, inner_sorted = false;
  bool outer_sort_uncharged = false, inner_sort_uncharged = false;
  int outer_term_order[QO_MJOIN_MAX_SORT_TERMS], inner_term_order[QO_MJOIN_MAX_SORT_TERMS];
  int outer_term_cnt = 0, inner_term_cnt = 0;
  int *ordered_terms = NULL;
  int nordered_terms = 0;

  bitset_init (&sarg_out_terms, info->env);

  if (inner->has_sort_limit && join_method != QO_JOINMETHOD_MERGE_JOIN)
    {
      /* SORT-LIMIT plans are allowed on inner nodes only for merge joins */
      return NULL;
    }

  plan = qo_plan_malloc (info->env);
  if (plan == NULL)
    {
      return NULL;
    }

  QO_ASSERT (info->env, outer != NULL);
  QO_ASSERT (info->env, inner != NULL);

  plan->info = info;
  plan->refcount = 0;
  plan->top_rooted = false;
  plan->well_rooted = false;
  plan->iscan_sort_list = NULL;
  plan->analytic_eval_list = NULL;
  plan->plan_type = QO_PLANTYPE_JOIN;
  plan->multi_range_opt_use = PLAN_MULTI_RANGE_OPT_NO;
  plan->has_sort_limit = (outer->has_sort_limit || inner->has_sort_limit);
  /* there is no semi/anti merge join */
  assert (join_type != JOIN_INNER || qo_plan_semi_anti_join_type (inner) == PT_JOIN_NONE
	  || join_method != QO_JOINMETHOD_MERGE_JOIN);

  /* An nl/idx join (or cartesian product) emits rows in its outer's order,
   * so it inherits only the outer's final-sort requirement:
   * the inner is probed per outer row and does not change the output order,
   * and order-by-skip likewise follows only the outer.
   * (A right outer join is normalized to a left one, so the outer is still the order-driving side.)
   * The hash/merge branches below and an NL inner read class by class override this to true. */
  plan->need_final_sort = outer->need_final_sort;

  switch (join_method)
    {

    case QO_JOINMETHOD_NL_JOIN:
    case QO_JOINMETHOD_IDX_JOIN:
      if (join_method == QO_JOINMETHOD_NL_JOIN)
	{
	  plan->vtbl = &qo_nl_join_plan_vtbl;
	}
      else
	{
	  plan->vtbl = &qo_idx_join_plan_vtbl;
	}
      plan->order = QO_UNORDERED;

      /* These checks are necessary because of restrictions in the current XASL implementation of nested loop joins.
       * Never put anything on the inner plan that isn't file-based (i.e., a scan of either a heap file or a list
       * file).
       */
      if (!VALID_INNER (inner))
	{
	  /* an outer join must not run the terms of an Object fetch inner before the NULL padding */
	  if (IS_OUTER_JOIN_TYPE (join_type))
	    {
	      inner = qo_outer_join_wrap_inner_scan (inner);
	    }
	  else
	    {
	      inner = qo_sort_new (inner, inner->order, SORT_TEMP);
	    }
	}
      else if (IS_OUTER_JOIN_TYPE (join_type))
	{
	  /* for outer join, if inner plan is a scan of classes in hierarchy: the scan block iterator would return
	   * the NULL row of each class. A partitioned table is walked per outer row instead, which returns it once
	   * after the last partition (CBRD-27866), unless a class hierarchy scan of the query could follow it, which
	   * only the iterator moves to its next class (gen_inner ()). An Object fetch inner is judged by the scan under
	   * it and only that scan goes to the temp list, so the terms of the fetch still run after the join. */
	  if (qo_nl_inner_scans_per_class (inner))
	    {
	      inner = qo_outer_join_wrap_inner_scan (inner);
	    }
	}

      if (inner != NULL && qo_nl_inner_reruns_outer (inner))
	{
	  plan->need_final_sort = true;
	}

      break;

    case QO_JOINMETHOD_MERGE_JOIN:

      plan->vtbl = &qo_merge_join_plan_vtbl;
#if 0
      /* Don't do this anymore; it relies on symmetry, which definitely doesn't apply anymore with the advent of outer
       * joins.
       */

      /* Arrange to always put the smallest cardinality on the outer term; this may lead to some savings given the
       * current merge join implementation.
       */
      if ((inner->info)->cardinality < (outer->info)->cardinality)
	{
	  QO_PLAN *tmp;
	  tmp = inner;
	  inner = outer;
	  outer = tmp;
	}
#endif

      /* The merge join result has the same nominal order as the two subjoins that feed it.  However, if it happens
       * that none of the segments in that order are to be projected from the result, the result is effectively
       * *unordered*.  Check for that condition here.
       */
      plan->order =
	bitset_intersects (&(QO_EQCLASS_SEGS (outer->order)),
			   &((plan->info)->projected_segs)) ? outer->order : QO_UNORDERED;

      {
	/* qo_examine_merge_join () fetched the outer in the order of a join term */
	QO_EQCLASS *mj_order = outer->order;
	BITSET_ITERATOR iter;
	int t, i;

	outer_sorted =
	  qo_mjoin_input_sorted (outer, mj_order, join_terms, &outer_sort_uncharged, outer_term_order, &outer_term_cnt);
	inner_sorted =
	  qo_mjoin_input_sorted (inner, mj_order, join_terms, &inner_sort_uncharged, inner_term_order, &inner_term_cnt);

	/* the merge compares the join columns in one order; the input that does not deliver it is sorted */
	if (outer_sorted)
	  {
	    ordered_terms = outer_term_order;
	    nordered_terms = outer_term_cnt;
	    if (inner_sorted
		&& (inner_term_cnt != outer_term_cnt
		    || memcmp (inner_term_order, outer_term_order, sizeof (int) * outer_term_cnt) != 0))
	      {
		inner_sorted = false;
		inner_sort_uncharged = true;
	      }
	  }
	else if (inner_sorted)
	  {
	    ordered_terms = inner_term_order;
	    nordered_terms = inner_term_cnt;
	  }

	if (nordered_terms > 0)
	  {
	    bool is_bitset_order = true;

	    for (t = bitset_iterate (join_terms, &iter), i = 0; t != -1 && i < nordered_terms;
		 t = bitset_next_member (&iter), i++)
	      {
		if (ordered_terms[i] != t)
		  {
		    is_bitset_order = false;
		    break;
		  }
	      }

	    if (is_bitset_order)
	      {
		nordered_terms = 0;
	      }
	    else if (!qo_mjoin_terms_are_names (info->env, join_terms))
	      {
		/* expression join columns are consumed in bitset order by make_mergelist_proc () */
		nordered_terms = 0;
		outer_sort_uncharged = outer_sort_uncharged || outer_sorted;
		inner_sort_uncharged = inner_sort_uncharged || inner_sorted;
		outer_sorted = inner_sorted = false;
	      }
	  }
      }

      /* The current implementation of merge joins always produces a list file These two checks are necessary because
       * of restrictions in the current XASL implementation of merge joins.
       */
      if (outer->plan_type != QO_PLANTYPE_SORT)
	{
	  outer = qo_sort_new (outer, outer->order, SORT_TEMP);
	}
      if (inner->plan_type != QO_PLANTYPE_SORT)
	{
	  inner = qo_sort_new (inner, inner->order, SORT_TEMP);
	}

      break;

    case QO_JOINMETHOD_HASH_JOIN:
      plan->vtbl = &qo_hash_join_plan_vtbl;
      plan->order = QO_UNORDERED;

      break;
    }

  assert (inner != NULL && outer != NULL);
  if (inner == NULL || outer == NULL)
    {
      return NULL;
    }

  node = QO_ENV_NODE (info->env, bitset_first_member (&((inner->info)->nodes)));

  assert (node != NULL);
  if (node == NULL)
    {
      return NULL;
    }

  /* check for cselect of method */
  spec = QO_NODE_ENTITY_SPEC (node);
  if (spec && spec->info.spec.flat_entity_list == NULL && spec->info.spec.derived_table_type == PT_IS_CSELECT)
    {
      /* mark as cselect join */
      plan->plan_un.join.join_type = JOIN_CSELECT;
    }
  else
    {
      plan->plan_un.join.join_type = join_type;
    }

  plan->plan_un.join.join_method = join_method;
  plan->plan_un.join.outer = qo_plan_add_ref (outer);
  plan->plan_un.join.inner = qo_plan_add_ref (inner);
  plan->plan_un.join.outer_sorted = outer_sorted;
  plan->plan_un.join.inner_sorted = inner_sorted;
  plan->plan_un.join.outer_sort_uncharged = outer_sort_uncharged;
  plan->plan_un.join.inner_sort_uncharged = inner_sort_uncharged;
  plan->plan_un.join.nordered_terms = nordered_terms;
  if (nordered_terms > 0)
    {
      memcpy (plan->plan_un.join.ordered_terms, ordered_terms, sizeof (int) * nordered_terms);
    }

  bitset_init (&(plan->plan_un.join.join_terms), info->env);
  bitset_init (&(plan->plan_un.join.during_join_terms), info->env);
  bitset_init (&(plan->plan_un.join.after_join_terms), info->env);
  bitset_init (&(plan->plan_un.join.hash_terms), info->env);

  /* set join terms */
  bitset_assign (&(plan->plan_un.join.join_terms), join_terms);
  /* set hash terms */
  bitset_assign (&(plan->plan_un.join.hash_terms), hash_terms);
  /* add to out terms */
  bitset_union (&sarg_out_terms, &(plan->plan_un.join.join_terms));

  if (IS_OUTER_JOIN_TYPE (join_type) || qo_plan_semi_anti_join_type (inner) == PT_JOIN_ANTI)
    {
      /* set during join terms */
      bitset_assign (&(plan->plan_un.join.during_join_terms), duj_terms);
      bitset_difference (&(plan->plan_un.join.during_join_terms), &sarg_out_terms);
      /* add to out terms */
      bitset_union (&sarg_out_terms, &(plan->plan_un.join.during_join_terms));

      /* set after join terms */
      bitset_assign (&(plan->plan_un.join.after_join_terms), afj_terms);
      bitset_difference (&(plan->plan_un.join.after_join_terms), &sarg_out_terms);
      /* add to out terms */
      bitset_union (&sarg_out_terms, &(plan->plan_un.join.after_join_terms));
    }

  /* set plan's sarged terms */
  bitset_assign (&(plan->sarged_terms), sarged_terms);
  bitset_difference (&(plan->sarged_terms), &sarg_out_terms);

  /* An OR-derived key range or key filter that reads two specs (qo_or_extract_join_keys (),
   * qo_or_extract_key_filters ()) is there for an index on the inner of a nested loop, which takes it
   * below the join.  A hash or merge join has no such index: there the term is implied by the factor it
   * was derived from, which the join evaluates anyway, and a hash join cannot even fetch a function
   * index expression it reads.  Drop it there, as make_pred_from_plan () drops
   * it from a scan no index adopted it on. */
  if (join_method == QO_JOINMETHOD_HASH_JOIN || join_method == QO_JOINMETHOD_MERGE_JOIN)
    {
      BITSET derived_terms;
      int t;

      bitset_init (&derived_terms, info->env);
      for (t = 0; t < info->env->nterms; t++)
	{
	  if (QO_TERM_IS_FLAGED (QO_ENV_TERM (info->env, t), QO_TERM_OR_DERIVED_EXPENSIVE)
	      && !BITSET_MEMBER (plan->plan_un.join.hash_terms, t))
	    {
	      bitset_add (&derived_terms, t);
	    }
	}
      bitset_difference (&(plan->sarged_terms), &derived_terms);
      bitset_difference (&(plan->plan_un.join.join_terms), &derived_terms);
      bitset_difference (&(plan->plan_un.join.during_join_terms), &derived_terms);
      bitset_difference (&(plan->plan_un.join.after_join_terms), &derived_terms);
      bitset_delset (&derived_terms);
    }

  /* Make sure that the pinned subqueries and the sargs are placed on the same node: by now the pinned subqueries are
   * very likely pinned here precisely because they're used by these sargs. Separating them (so that they get evaluated
   * in some different order) will yield incorrect results.
   */
  bitset_assign (&(plan->subqueries), pinned_subqueries);

  plan->parallel_opt_use = qo_check_hjoin_for_parallel_opt (plan);

  if (qo_check_join_for_multi_range_opt (plan))
    {
      bool dummy;

      plan->multi_range_opt_use = PLAN_MULTI_RANGE_OPT_USE;
      plan->iscan_sort_list = qo_plan_compute_iscan_sort_list (plan, NULL, &dummy, false);
    }

  qo_plan_compute_cost (plan);

  if (join_method == QO_JOINMETHOD_HASH_JOIN)
    {
      plan->need_final_sort = true;
    }

  if (QO_ENV_USE_SORT_LIMIT (info->env) && !plan->has_sort_limit
      && bitset_is_equivalent (&info->env->sort_limit_nodes, &info->nodes))
    {
      /* Consider creating a SORT_LIMIT plan over this plan only if it cannot skip order by. Since we know that we
       * already have all ORDER BY nodes in this plan, we can verify orderby_skip at this point
       */
      plan = qo_sort_new (plan, QO_UNORDERED, SORT_LIMIT);
      if (plan == NULL)
	{
	  return NULL;
	}
    }

#if 1				/* MERGE_ALWAYS_MAKES_LISTFILE */
  /* This is necessary to get the proper cost model for merge joins, which always build their result into a listfile
   * right now.  At the moment the cost model for a merge plan just models the cost of producing the result tuples, but
   * not storing them into a listfile. We could push the cost into the merge plan itself, I suppose, but a rational
   * implementation wouldn't impose this cost, and so I have hope that one day we'll be able to eliminate it.
   */
  if (join_method == QO_JOINMETHOD_MERGE_JOIN)
    {
      /* The output follows the outer rows. An outer that is re-sorted by the join columns (S_ASC) loses the index
       * order ORDER BY skip relies on; an outer read as is keeps it, unless an outer join emits NULL-padded outer rows.
       */
      if (outer_sorted && (join_type == JOIN_INNER || join_type == JOIN_LEFT))
	{
	  plan->need_final_sort = outer->need_final_sort;
	}
      else
	{
	  plan->need_final_sort = true;
	}

      plan = qo_sort_new (plan, plan->order, SORT_TEMP);
    }
#endif /* MERGE_ALWAYS_MAKES_LISTFILE */

  bitset_delset (&sarg_out_terms);

  plan = qo_top_plan_new (plan);

  return plan;
}

/*
 * qo_join_free () -
 *   return:
 *   plan(in):
 */
static void
qo_join_free (QO_PLAN * plan)
{
  bitset_delset (&(plan->plan_un.join.join_terms));
  bitset_delset (&(plan->plan_un.join.during_join_terms));
  bitset_delset (&(plan->plan_un.join.after_join_terms));
  bitset_delset (&(plan->plan_un.join.hash_terms));
}

/*
 * qo_join_walk () -
 *   return:
 *   plan(in):
 *   child_fn(in):
 *   child_data(in):
 *   parent_fn(in):
 *   parent_data(in):
 */
static void
qo_join_walk (QO_PLAN * plan, void (*child_fn) (QO_PLAN *, void *), void *child_data,
	      void (*parent_fn) (QO_PLAN *, void *), void *parent_data)
{
  if (child_fn)
    {
      (*child_fn) (plan->plan_un.join.outer, child_data);
      (*child_fn) (plan->plan_un.join.inner, child_data);
    }
  if (parent_fn)
    {
      (*parent_fn) (plan, parent_data);
    }
}

/*
 * qo_plan_semi_anti_join_type () - recover SEMI/ANTI execution from an inner input.
 *   A DISTINCT input implements an ordinary inner join; do not follow it to the
 *   original SEMI scan. A join input has already consumed its own SEMI/ANTI.
 */
PT_JOIN_TYPE
qo_plan_semi_anti_join_type (QO_PLAN * plan)
{
  while (plan != NULL)
    {
      if (plan->info != NULL && plan->info->is_distinct)
	{
	  return PT_JOIN_NONE;
	}

      switch (plan->plan_type)
	{
	case QO_PLANTYPE_SCAN:
	  return QO_NODE_IS_SEMI_ANTI_JOIN (plan->plan_un.scan.node)
	    ? QO_NODE_PT_JOIN_TYPE (plan->plan_un.scan.node) : PT_JOIN_NONE;
	case QO_PLANTYPE_SORT:
	  if (plan->plan_un.sort.sort_type == SORT_DISTINCT)
	    {
	      return PT_JOIN_NONE;
	    }
	  plan = plan->plan_un.sort.subplan;
	  break;
	case QO_PLANTYPE_FOLLOW:
	  plan = plan->plan_un.follow.head;
	  break;
	default:
	  return PT_JOIN_NONE;
	}
    }

  return PT_JOIN_NONE;
}

/*
 * qo_collect_inner_scan_terms () - add the terms an NL inner plan evaluates by itself to terms
 *   return: void
 *   plan(in): the inner plan of an NL join
 *   terms(in/out):
 *
 * An index join places the join term in the inner index scan instead of the join's terms. A sort
 * (temp list) is built once, so only the terms of the list scan over it can see the outer row.
 */
void
qo_collect_inner_scan_terms (QO_PLAN * plan, BITSET * terms)
{
  while (plan != NULL)
    {
      bitset_union (terms, &(plan->sarged_terms));

      switch (plan->plan_type)
	{
	case QO_PLANTYPE_SCAN:
	  bitset_union (terms, &(plan->plan_un.scan.terms));
	  bitset_union (terms, &(plan->plan_un.scan.kf_terms));
	  return;
	case QO_PLANTYPE_FOLLOW:
	  bitset_add (terms, QO_TERM_IDX (plan->plan_un.follow.path));
	  plan = plan->plan_un.follow.head;
	  continue;
	default:
	  return;
	}
    }
}

/*
 * qo_node_is_multi_class () - whether a node scans more than one class (a class hierarchy)
 *   return:
 *   node(in):
 */
static bool
qo_node_is_multi_class (QO_NODE * node)
{
  return QO_NODE_INFO (node) != NULL && QO_NODE_INFO_N (node) > 1;
}

/*
 * qo_seg_ndv () - NDV of a column from statistics
 *   return: the NDV, 0 if unknown
 *   seg(in):
 *
 * The NDV of a class hierarchy is the sum of its classes' NDVs (qo_get_attr_info ()), which counts a
 * value held by two classes twice, so it is left unknown. A partitioned class is one class whose NDV
 * merges its partitions' sketches.
 */
static double
qo_seg_ndv (QO_SEGMENT * seg)
{
  QO_ATTR_INFO *info = QO_SEG_INFO (seg);
  double ndv;

  if (info == NULL || info->ndv <= 0 || qo_node_is_multi_class (QO_SEG_HEAD (seg)))
    {
      return 0.0;
    }

  ndv = (double) info->ndv;
  if (info->cum_stats.is_indexed && info->cum_stats.pkeys != NULL && info->cum_stats.pkeys_size > 0
      && info->cum_stats.pkeys[0] > 0)
    {
      ndv = MIN (ndv, (double) info->cum_stats.pkeys[0]);
    }

  return ndv;
}

/*
 * qo_seg_has_unique_index () - whether a column is the only column of a unique index
 *   return:
 *   seg(in):
 *
 * A primary key or unique index that is neither filtered nor on a function.
 */
static bool
qo_seg_has_unique_index (QO_SEGMENT * seg)
{
  QO_NODE *node = QO_SEG_HEAD (seg);
  QO_NODE_INDEX *node_indexp = QO_NODE_INDEXES (node);
  QO_INDEX_ENTRY *index_entryp;
  int i;

  if (node_indexp == NULL || qo_node_is_multi_class (node))
    {
      return false;
    }

  for (i = 0; i < QO_NI_N (node_indexp); i++)
    {
      index_entryp = QO_NI_ENTRY (node_indexp, i)->head;
      if (index_entryp != NULL && index_entryp->constraints != NULL
	  && SM_IS_CONSTRAINT_UNIQUE_FAMILY (index_entryp->constraints->type)
	  && index_entryp->constraints->filter_predicate == NULL && index_entryp->constraints->func_index_info == NULL
	  && index_entryp->nsegs == 1 && index_entryp->seg_idxs[0] == QO_SEG_IDX (seg))
	{
	  return true;
	}
    }

  return false;
}

/*
 * qo_node_filtered_rows () - rows of a table after its own search conditions
 *   return:
 *   node(in):
 */
static double
qo_node_filtered_rows (QO_NODE * node)
{
  return MAX (1.0, QO_NODE_SELECTIVITY (node) * (double) QO_NODE_NCARD (node));
}

/*
 * qo_term_seg_of_node () - the segment of an equi join term that belongs to node
 *   return: the segment, NULL if the term is not an equi inner join term on node
 *   term(in):
 *   node(in):
 *   other(out): the segment on the other side
 */
static QO_SEGMENT *
qo_term_seg_of_node (QO_TERM * term, QO_NODE * node, QO_SEGMENT ** other)
{
  QO_ENV *env = QO_TERM_ENV (term);
  QO_SEGMENT *mine = NULL, *seg;
  BITSET_ITERATOR bi;
  int i;

  *other = NULL;
  if (!QO_INNER_JOIN_TERM (term) || !QO_TERM_IS_FLAGED (term, QO_TERM_EQUAL_OP)
      || bitset_cardinality (&QO_TERM_SEGS (term)) != 2 || bitset_cardinality (&QO_TERM_NODES (term)) != 2)
    {
      return NULL;
    }

  for (i = bitset_iterate (&QO_TERM_SEGS (term), &bi); i != -1; i = bitset_next_member (&bi))
    {
      seg = QO_ENV_SEG (env, i);
      if (QO_SEG_HEAD (seg) == node)
	{
	  mine = seg;
	}
      else
	{
	  *other = seg;
	}
    }

  if (mine == NULL || *other == NULL)
    {
      *other = NULL;
      return NULL;
    }

  return mine;
}

/*
 * qo_node_matches_at_most_once () - whether every row of the nodes in from matches at most one row of node
 *   return:
 *   env(in):
 *   node(in):
 *   from(in): the nodes already joined
 *
 * True when every column of a primary key or unique index of node is equated by an inner join term
 * to a column of from, as a foreign key joins its primary key. Whether the constraint is declared as
 * a foreign key does not matter: the unique key alone makes node add no duplicate.
 */
static bool
qo_node_matches_at_most_once (QO_ENV * env, QO_NODE * node, BITSET * from)
{
  QO_NODE_INDEX *node_indexp = QO_NODE_INDEXES (node);
  QO_INDEX_ENTRY *index_entryp;
  QO_SEGMENT *mine, *other;
  int i, j, t;
  bool covered;

  if (node_indexp == NULL || qo_node_is_multi_class (node))
    {
      /* the unique index of one class of a hierarchy says nothing about the other classes */
      return false;
    }

  for (i = 0; i < QO_NI_N (node_indexp); i++)
    {
      index_entryp = QO_NI_ENTRY (node_indexp, i)->head;
      if (index_entryp == NULL || index_entryp->constraints == NULL
	  || !SM_IS_CONSTRAINT_UNIQUE_FAMILY (index_entryp->constraints->type) || index_entryp->nsegs <= 0
	  || index_entryp->constraints->filter_predicate != NULL || index_entryp->constraints->func_index_info != NULL)
	{
	  /* a filtered or function unique index does not make the columns unique over the table */
	  continue;
	}

      covered = true;
      for (j = 0; j < index_entryp->nsegs && covered; j++)
	{
	  covered = false;
	  if (index_entryp->seg_idxs[j] == -1)
	    {
	      break;
	    }

	  for (t = 0; t < env->nterms && !covered; t++)
	    {
	      mine = qo_term_seg_of_node (QO_ENV_TERM (env, t), node, &other);
	      if (mine != NULL && QO_SEG_IDX (mine) == index_entryp->seg_idxs[j]
		  && BITSET_MEMBER (*from, QO_NODE_IDX (QO_SEG_HEAD (other))))
		{
		  covered = true;
		}
	    }
	}

      if (covered)
	{
	  return true;
	}
    }

  return false;
}

/*
 * qo_node_rows_in_join () - how many distinct rows of node an inner join outer holds
 *   return: the rows, or -1 if they cannot be estimated
 *   env(in):
 *   node(in): a table of the outer
 *   outer_nodes(in): the tables of the outer
 *   calls(in): the outer cardinality
 *
 * A row of node is repeated in the outer only by the tables it joins. When the other tables are
 * joined to node through their primary or unique keys (fact to dimension), a row of node appears at
 * most once and the outer holds calls distinct rows of node.
 *
 * Otherwise this follows PostgreSQL estimate_num_groups (), which reduces a column's NDV by its base
 * relation's own search conditions only, and also counts what the joins on node remove: under the
 * containment assumption of eqjoinsel_inner (), an equi join node.a = other.b keeps
 * min (1, ndv (other.b) / ndv (node.a)) of the rows of node, where ndv (other.b) is reduced by
 * other's search conditions. A table that duplicates rows of node raises calls, not this count. The
 * search conditions of tables that do not join node itself are not counted.
 */
static double
qo_node_rows_in_join (QO_ENV * env, QO_NODE * node, BITSET * outer_nodes, double calls)
{
  BITSET reached;
  BITSET_ITERATOR bi;
  QO_TERM *term;
  QO_SEGMENT *mine, *other;
  QO_NODE *other_node;
  double rows, mine_ndv, other_ndv;
  bool added, all_reached;
  int i;

  /* all the other tables are joined through their unique keys: no row of node is repeated */
  bitset_init (&reached, env);
  bitset_add (&reached, QO_NODE_IDX (node));
  do
    {
      added = false;
      for (i = bitset_iterate (outer_nodes, &bi); i != -1; i = bitset_next_member (&bi))
	{
	  if (!BITSET_MEMBER (reached, i) && qo_node_matches_at_most_once (env, QO_ENV_NODE (env, i), &reached))
	    {
	      bitset_add (&reached, i);
	      added = true;
	    }
	}
    }
  while (added);
  all_reached = bitset_subset (&reached, outer_nodes);
  bitset_delset (&reached);

  if (all_reached)
    {
      return MIN (calls, (double) QO_NODE_NCARD (node));
    }

  rows = qo_node_filtered_rows (node);
  for (i = 0; i < env->nterms; i++)
    {
      term = QO_ENV_TERM (env, i);
      if (bitset_cardinality (&QO_TERM_NODES (term)) < 2 || !BITSET_MEMBER (QO_TERM_NODES (term), QO_NODE_IDX (node))
	  || !bitset_subset (outer_nodes, &QO_TERM_NODES (term)) || QO_TERM_CLASS (term) == QO_TC_DUMMY_JOIN)
	{
	  continue;
	}

      mine = qo_term_seg_of_node (term, node, &other);
      if (mine == NULL)
	{
	  /* a join term on node that is not a simple equi join: what it removes is unknown */
	  return -1.0;
	}

      mine_ndv = qo_seg_ndv (mine);
      other_ndv = qo_seg_ndv (other);
      if (mine_ndv <= 0.0 || other_ndv <= 0.0)
	{
	  return -1.0;
	}

      other_node = QO_SEG_HEAD (other);
      other_ndv = qo_estimate_ndv ((double) QO_NODE_NCARD (other_node), qo_node_filtered_rows (other_node), other_ndv);
      rows *= MIN (1.0, other_ndv / mine_ndv);
    }

  return MIN (rows, calls);
}

/*
 * qo_nl_inner_partitions_walk_per_row () - whether a nested-loop inner scan of the node walks its partitions per
 *	outer row
 *   return: bool
 *   node(in): the inner node
 *
 * Note: a partitioned table, the only class of its node, is walked per outer row (plan_generation.c,
 *	 nl_inner_can_walk_partitions_per_row ()) unless a class hierarchy scan follows it, which only the scan block
 *	 iterator moves to its next class: so when the query reads no class hierarchy (CBRD-27866).
 */
bool
qo_nl_inner_partitions_walk_per_row (QO_NODE * node)
{
  QO_ENV *env = QO_NODE_ENV (node);
  int i;

  if (!QO_NODE_IS_CLASS_PARTITIONED (node) || QO_NODE_INFO_N (node) != 1)
    {
      return false;
    }

  for (i = 0; i < env->nnodes; i++)
    {
      QO_NODE *other = QO_ENV_NODE (env, i);

      if (QO_NODE_INFO (other) != NULL && QO_NODE_INFO_N (other) > 1)
	{
	  return false;
	}
    }

  return true;
}

/*
 * qo_nl_inner_scans_per_class () - whether an NL join inner scans a class hierarchy class by class
 *   return: bool
 *   inner(in): the inner plan of the NL join
 *
 * Note: an Object fetch inner is driven by the scan at the bottom of its path.
 */
static bool
qo_nl_inner_scans_per_class (QO_PLAN * inner)
{
  while (inner->plan_type == QO_PLANTYPE_FOLLOW)
    {
      inner = inner->plan_un.follow.head;
    }

  return (inner->plan_type == QO_PLANTYPE_SCAN && QO_NODE_IS_CLASS_HIERARCHY (inner->plan_un.scan.node)
	  && !qo_nl_inner_partitions_walk_per_row (inner->plan_un.scan.node));
}

/*
 * qo_nl_inner_reruns_outer () - whether an NL join runs its outer scan again for each class of its inner
 *   return: bool
 *   inner(in): the inner plan of the NL join
 *
 * Note: the outer order is then lost. A SEMI/ANTI inner is walked per outer row instead.
 */
static bool
qo_nl_inner_reruns_outer (QO_PLAN * inner)
{
  return qo_nl_inner_scans_per_class (inner) && qo_plan_semi_anti_join_type (inner) == PT_JOIN_NONE;
}

/*
 * qo_outer_join_wrap_inner_scan () - put the plan under the Object fetches of an outer join inner into a temp list
 *   return: the inner plan with the plan under its Object fetches read from a temp list
 *   inner(in): the inner plan of the NL join
 *
 * Note: an Object fetch keeps its terms above the temp list, since they may reject a row only after the join.
 */
static QO_PLAN *
qo_outer_join_wrap_inner_scan (QO_PLAN * inner)
{
  if (inner->plan_type == QO_PLANTYPE_FOLLOW)
    {
      return qo_follow_new (inner->info, qo_outer_join_wrap_inner_scan (inner->plan_un.follow.head),
			    inner->plan_un.follow.path, &(inner->sarged_terms), &(inner->subqueries));
    }

  return qo_sort_new (inner, inner->order, SORT_TEMP);
}

/*
 * qo_nl_inner_memoize_is_useless () - whether statistics show that memoizing the inner of an NL join
 *      cannot pay off because the outer key hardly repeats.
 *   return: true if the inner scan should not memoize
 *   outer(in): the outer plan of the NL join
 *   inner(in): the inner plan of the NL join
 *   key_segs(in): the segments of the outer columns in the inner's memoize key
 *
 * The executor memoizes every NL inner and gives up at run time when the hit ratio stays low. At run
 * time a unique key looks the same as a key that repeats with a long period, so a unique key pays the
 * storage cost until the run-time check gives up (CBRD-27543). Statistics tell them apart.
 *
 * The expected hit ratio is (calls - ndv) / calls, as in PostgreSQL cost_memoize_rescan () without its
 * cache capacity factor, where calls is the outer cardinality and ndv the number of distinct keys in
 * the outer rows. The decision is conservative and leaves the rest to the run-time check:
 * - Only an outer key column that is unique (a NOT NULL unique index) or near-unique
 *   (MEMOIZE_UNIQUE_KEY_RATIO) in its own table counts. Its NDV is a lower bound of the NDV of the whole
 *   key, so the other key columns (and their statistics) cannot make it skip. Where the few duplicates of
 *   a near-unique column sit is unknown: a filter or join that keeps just those rows repeats the key more
 *   than the estimate assumes, and the run-time check then has to catch it.
 * - Its NDV in the outer rows is estimated from the rows of its table the outer holds
 *   (qo_node_rows_in_join ()) with qo_estimate_ndv ().
 * - An outer with an outer join, or missing statistics the estimate needs, is not decided.
 * - The caller leaves out an inner that a partitioned table or class hierarchy follows in the scan chain
 *   (plan_generation.c), since the executor then runs the outer again for every scan block of it.
 */
bool
qo_nl_inner_memoize_is_useless (QO_PLAN * outer, QO_PLAN * inner, BITSET * key_segs)
{
  QO_ENV *env;
  QO_TERM *term;
  BITSET_ITERATOR bi;
  int i;
  double calls, key_ndv = 0.0;

  if (outer == NULL || inner == NULL || outer->info == NULL || inner->info == NULL || key_segs == NULL)
    {
      return false;
    }

  env = outer->info->env;
  calls = outer->info->cardinality;
  if (calls < 1.0)
    {
      return false;
    }

  /* an outer join inside the outer keeps or adds rows that the estimate does not model; the join of
   * this inner may be an outer join, it does not change the outer rows */
  for (i = 0; i < env->nterms; i++)
    {
      term = QO_ENV_TERM (env, i);
      if (QO_OUTER_JOIN_TERM (term) && bitset_cardinality (&QO_TERM_NODES (term)) >= 2
	  && bitset_subset (&(outer->info->nodes), &QO_TERM_NODES (term)))
	{
	  return false;
	}
    }

  /* key_segs: the segments of the memoize key the inner's XASL carries (plan_generation.c, CBRD-27993) */
  for (i = bitset_iterate (key_segs, &bi); i != -1; i = bitset_next_member (&bi))
    {
      QO_SEGMENT *seg = QO_ENV_SEG (env, i);
      QO_NODE *node = QO_SEG_HEAD (seg);
      double seg_ndv, node_rows;

      if (!BITSET_MEMBER (outer->info->nodes, QO_NODE_IDX (node))
	  || BITSET_MEMBER (inner->info->nodes, QO_NODE_IDX (node)))
	{
	  /* not an outer column of this join */
	  continue;
	}

      seg_ndv = qo_seg_ndv (seg);
      if (seg_ndv <= 0.0 || QO_NODE_NCARD (node) <= 0)
	{
	  /* no statistics */
	  continue;
	}
      if (qo_seg_has_unique_index (seg) && QO_SEG_IS_NOT_NULL (seg))
	{
	  /* one value per row, whatever the sampled NDV says; a unique index allows many NULLs, and
	   * memoize keeps and replays the result of a NULL key too, so a nullable column goes by its NDV */
	  seg_ndv = (double) QO_NODE_NCARD (node);
	}
      else if (seg_ndv < MEMOIZE_UNIQUE_KEY_RATIO * (double) QO_NODE_NCARD (node))
	{
	  continue;
	}

      node_rows = qo_node_rows_in_join (env, node, &(outer->info->nodes), calls);
      if (node_rows <= 0.0)
	{
	  continue;
	}

      /* distinct values left in the rows of its table the outer holds */
      key_ndv = MAX (key_ndv, qo_estimate_ndv ((double) QO_NODE_NCARD (node), node_rows, seg_ndv));
    }

  if (key_ndv <= 0.0)
    {
      return false;
    }

  key_ndv = MIN (key_ndv, calls);

  return (calls - key_ndv) / calls < MEMOIZE_MIN_HIT_RATIO;
}

/*
 * qo_join_fprint () -
 *   return:
 *   plan(in):
 *   f(in):
 *   howfar(in):
 */
static void
qo_join_fprint (QO_PLAN * plan, FILE * f, int howfar)
{
  switch (plan->plan_un.join.join_type)
    {
    case JOIN_INNER:
      {
	PT_JOIN_TYPE semi_anti = qo_plan_semi_anti_join_type (plan->plan_un.join.inner);
	if (semi_anti == PT_JOIN_SEMI)
	  {
	    fputs (" (semi join)", f);
	    break;
	  }
	if (semi_anti == PT_JOIN_ANTI)
	  {
	    fputs (" (anti join)", f);
	    break;
	  }
      }
      if (!bitset_is_empty (&(plan->plan_un.join.join_terms)))
	{
	  fputs (" (inner join)", f);
	}
      else
	{
	  if (plan->plan_un.join.join_method == QO_JOINMETHOD_IDX_JOIN)
	    {
	      fputs (" (inner join)", f);
	    }
	  else
	    {
	      fputs (" (cross join)", f);
	    }
	}
      break;
    case JOIN_LEFT:
      fputs (" (left outer join)", f);
      break;
    case JOIN_RIGHT:
      fputs (" (right outer join)", f);
      break;
    case JOIN_OUTER:		/* not used */
      fputs (" (full outer join)", f);
      break;
    case JOIN_CSELECT:
      fputs (" (cselect join)", f);
      break;
    case NO_JOIN:
    default:
      fputs (" (unknown join type)", f);
      break;
    }
  if (!bitset_is_empty (&(plan->plan_un.join.join_terms)))
    {
      fprintf (f, "\n" INDENTED_TITLE_FMT, (int) howfar, ' ', "edge:");
      qo_termset_fprint ((plan->info)->env, &(plan->plan_un.join.join_terms), f);
    }
  /* a merge input read as is, without the executor sort */
  qo_plan_fprint_internal (plan->plan_un.join.outer, f, howfar,
			   plan->plan_un.join.outer_sorted ? "outer(sorted): " : "outer: ",
			   qo_plan_child_parallel_mark (plan, plan->plan_un.join.outer));
  qo_plan_fprint_internal (plan->plan_un.join.inner, f, howfar,
			   plan->plan_un.join.inner_sorted ? "inner(sorted): " : "inner: ",
			   qo_plan_child_parallel_mark (plan, plan->plan_un.join.inner));
  qo_plan_print_outer_join_terms (plan, f, howfar);
}

/*
 * qo_join_info () -
 *   return:
 *   plan(in):
 *   f(in):
 *   howfar(in):
 */
static void
qo_join_info (QO_PLAN * plan, FILE * f, int howfar)
{
  qo_join_info_internal (plan, f, howfar, false);
}

/*
 * qo_join_info_internal () - qo_join_info () for a join the parent may have put in a parallel block
 *   return:
 *   plan(in):
 *   f(in):
 *   howfar(in):
 *   in_block(in): inside a parallel nested-loop block, already marked at its top
 */
static void
qo_join_info_internal (QO_PLAN * plan, FILE * f, int howfar, bool in_block)
{
  bool parallel = !in_block && qo_plan_runs_parallel (plan);

  if (!bitset_is_empty (&(plan->plan_un.join.join_terms)))
    {
      QO_ENV *env;
      const char *separator;
      int i;
      BITSET_ITERATOR bi;
      char buf[257] = { '\0', };

      env = (plan->info)->env;
      separator = "";

      if (parallel)
	{
	  fprintf (f, "\n%*cParallel %c%s(", (int) howfar, ' ', tolower ((plan->vtbl)->info_string[0]),
		   (plan->vtbl)->info_string + 1);
	}
      else
	{
	  fprintf (f, "\n%*c%s(", (int) howfar, ' ', (plan->vtbl)->info_string);
	}
      for (i = bitset_iterate (&(plan->plan_un.join.join_terms), &bi); i != -1; i = bitset_next_member (&bi))
	{
	  fprintf (f, "%s%s", separator, qo_term_string (QO_ENV_TERM (env, i), buf));
	  separator = " and ";
	}
      fprintf (f, ")");
    }
  else
    {
      fprintf (f, "\n%*c%s", (int) howfar, ' ', parallel ? "Parallel nested loops" : "Nested loops");
    }

  if (plan->plan_un.join.join_type == JOIN_LEFT)
    {
      fprintf (f, ": left outer");
    }
  else if (plan->plan_un.join.join_type == JOIN_RIGHT)
    {
      fprintf (f, ": right outer");
    }

  if (plan->plan_un.join.outer_sorted || plan->plan_un.join.inner_sorted)
    {
      fprintf (f, " (sorted:%s%s)", plan->plan_un.join.outer_sorted ? " outer" : "",
	       plan->plan_un.join.inner_sorted ? " inner" : "");
    }

  qo_plan_lite_print_child (plan, plan->plan_un.join.outer, f, howfar + INDENT_INCR);
  qo_plan_lite_print_child (plan, plan->plan_un.join.inner, f, howfar + INDENT_INCR);
}

/*
 * qo_plan_lite_print_child () - qo_plan_lite_print () of a join input, marking parallel units
 *   return:
 *   parent(in): the join
 *   child(in): its outer or inner
 *   f(in):
 *   howfar(in):
 */
static void
qo_plan_lite_print_child (QO_PLAN * parent, QO_PLAN * child, FILE * f, int howfar)
{
  QO_PARALLEL_MARK mark = qo_plan_child_parallel_mark (parent, child);

  if (mark == QO_PARALLEL_MARK_SCAN)
    {
      qo_scan_info_internal (child, f, howfar, true);
    }
  else if (mark == QO_PARALLEL_MARK_IN_BLOCK && child->plan_type == QO_PLANTYPE_JOIN)
    {
      qo_join_info_internal (child, f, howfar, true);
    }
  else
    {
      qo_plan_lite_print (child, f, howfar);
    }
}


/*
 * qo_can_apply_limit_card () -
 *   return: true if limit-based cardinality can be applied for guessed_result_cardinality, false otherwise
 *   env(in):
 *
 * Limit card should NOT be applied when the query has:
 * 1. ORDER BY (sort needed, cannot stop early)
 * 2. Analytic (window functions need full partition)
 * 3. DISTINCT (deduplication needs full result)
 * 4. GROUP BY (aggregation needs full group)
 * 5. Aggregate functions (scalar or with GROUP BY)
 * 6. Window / Recursive CTE / Hierarchical Query (CONNECT BY)
 */
static bool
qo_can_apply_limit_card (QO_ENV * env)
{
  PARSER_CONTEXT *parser;
  PT_NODE *tree;

  if (env == NULL || (tree = QO_ENV_PT_TREE (env)) == NULL)
    {
      return false;
    }

  parser = QO_ENV_PARSER (env);
  if (parser == NULL)
    {
      return false;
    }

  /* Only PT_SELECT has group_by, connect_by in q.select */
  if (tree->node_type != PT_SELECT)
    {
      return false;
    }

  /* 1. ORDER BY */
  if (tree->info.query.order_by != NULL)
    {
      return false;
    }

  /* 2. Analytic (Window functions) */
  if (pt_has_analytic (parser, tree))
    {
      return false;
    }

  /* 3. DISTINCT */
  if (tree->info.query.all_distinct == PT_DISTINCT)
    {
      return false;
    }

  /* 4. GROUP BY */
  if (tree->info.query.q.select.group_by != NULL)
    {
      return false;
    }

  /* 5. Aggregate functions */
  if (pt_has_aggregate (parser, tree))
    {
      return false;
    }

  /* 6. Hierarchical Query (CONNECT BY) */
  if (tree->info.query.q.select.connect_by != NULL)
    {
      return false;
    }

  /* 7. Recursive CTE */
  if (tree->info.query.with != NULL && tree->info.query.with->info.with_clause.recursive != 0)
    {
      return false;
    }

  return true;
}

/*
 * qo_limit_rows () - the rows the LIMIT of the query stops at
 *   return: LIMIT rows, GUESSED_BIND_LIMIT_CARD for a host variable
 *   env(in):
 */
static double
qo_limit_rows (QO_ENV * env)
{
  return (!DB_IS_NULL (&QO_ENV_LIMIT_VALUE (env)) && db_get_bigint (&QO_ENV_LIMIT_VALUE (env)) > 0)
    ? (double) db_get_bigint (&QO_ENV_LIMIT_VALUE (env)) : GUESSED_BIND_LIMIT_CARD;
}

/*
 * qo_price_limit_guess () - note that a cost charged a scan or a join by the guessed LIMIT
 *   return: void
 *   env(in):
 *
 * Note: CBRD-28454. The compilation of a bind type signature (CBRD-27583) sees no value of a host variable it does
 *	 not show, like the ROWNUM bound of a paging query that becomes an ORDERBY_NUM () bound only in the rewrite.
 *	 Such a plan is chosen under GUESSED_BIND_LIMIT_CARD; qo_plan_priced_limit_guess () tells the XASL
 *	 generation to mark it, so that the first execution plans it again under the values.
 */
static void
qo_price_limit_guess (QO_ENV * env)
{
  if (env->limit_guessed)
    {
      env->limit_guess_priced = true;
    }
}

/*
 * qo_plan_priced_limit_guess () - was the plan chosen under a guessed LIMIT
 *   return: true when a cost charged a scan or a join by GUESSED_BIND_LIMIT_CARD (qo_price_limit_guess ())
 *   plan(in):
 */
bool
qo_plan_priced_limit_guess (QO_PLAN * plan)
{
  return plan != NULL && plan->info != NULL && plan->info->env != NULL && plan->info->env->limit_guess_priced;
}

/*
 * qo_orderby_limit_fraction () - the share of its rows a plan that reads them in the ORDER BY order and stops at the
 *				  LIMIT reads
 *   return: LIMIT rows (GUESSED_BIND_LIMIT_CARD for a host variable) over the estimated rows of the query, at most 1;
 *	     1 when the query has no ORDER BY that an index scan could skip, or no LIMIT
 *   env(in):
 *
 * Note: CBRD-28111. The scan of the ORDER BY order stops when the query has its LIMIT rows: with the filtered rows
 *	 spread evenly along the key, as every estimate assumes, it reads this share of its rows, the first nested
 *	 loop inner is probed by this share of the scan's rows, and so on up the joins (CBRD-25080 charged the inner
 *	 for LIMIT / hit_prob rows, the same share for two tables). The rows of the query are the product of the node
 *	 cardinalities and the term selectivities, as the join infos compute them; a term evaluated after the join
 *	 (inst_num ()) does not stop the scan earlier.
 *
 *	 CBRD-28454. The inner of a semi, anti or left outer join does not multiply the rows: an outer row is kept
 *	 when it has a match (semi), when it has none (anti), or once at least (left outer), by the m rows of the
 *	 inner that match it, as the join infos compute them (qo_orderby_limit_join_factor ()).
 */
static double
qo_orderby_limit_fraction (QO_ENV * env)
{
  PT_NODE *tree = QO_ENV_PT_TREE (env);
  PARSER_CONTEXT *parser = QO_ENV_PARSER (env);

  if (tree == NULL || parser == NULL || tree->node_type != PT_SELECT || tree->info.query.order_by == NULL
      || (tree->info.query.limit == NULL && tree->info.query.orderby_for == NULL)
      || tree->info.query.q.select.group_by != NULL || tree->info.query.all_distinct == PT_DISTINCT
      || tree->info.query.q.select.connect_by != NULL || pt_has_analytic (parser, tree))
    {
      return 1.0;
    }

  return qo_limit_fraction (env);
}

/*
 * qo_unordered_limit_fraction () - the share of its rows an index scan that drives the query reads before it stops at
 *				    a LIMIT without ORDER BY
 *   return: LIMIT rows (GUESSED_BIND_LIMIT_CARD for a host variable) over the estimated rows of the query, at most 1;
 *	     1 when the query does not stop at the LIMIT
 *   env(in):
 *   can_apply_limit_card(in): qo_can_apply_limit_card ()
 *
 * Note: CBRD-29096. Without an ORDER BY any scan of the table stops at the LIMIT, but only an index scan is charged
 *	 for the share: its key range leads it to the rows it returns, while a sequential scan may read the whole heap
 *	 before it meets them, and is charged whole as before. In a join only the scan that drives the nested loops
 *	 stops at the LIMIT, so there the share is charged to a plan kept for that alone (qo_plan_drives_limit_only ()).
 */
static double
qo_unordered_limit_fraction (QO_ENV * env, bool can_apply_limit_card)
{
  PT_NODE *tree = QO_ENV_PT_TREE (env);

  if (!can_apply_limit_card || tree->info.query.limit == NULL)
    {
      return 1.0;
    }

  return qo_limit_fraction (env);
}

/*
 * qo_limit_fraction () - the rows of the LIMIT over the estimated rows of the query
 *   return: the share, at most 1
 *   env(in/out): limit_guessed is set when the LIMIT is a host variable without a value
 */
static double
qo_limit_fraction (QO_ENV * env)
{
  QO_NODE *node;
  QO_TERM *term;
  double limit, rows, factor;
  int i;

  limit = qo_limit_rows (env);

  rows = 1.0;
  for (i = 0; i < env->Nnodes; i++)
    {
      node = QO_ENV_NODE (env, i);
      if (qo_orderby_limit_join_factor (env, node, &factor))
	{
	  rows *= factor;
	}
      else
	{
	  rows *= MAX (1.0, QO_NODE_NCARD (node));
	}
    }
  for (i = 0; i < env->Nterms; i++)
    {
      term = QO_ENV_TERM (env, i);
      if (QO_TERM_CLASS (term) != QO_TC_TOTALLY_AFTER_JOIN && qo_term_join_node (env, term) == NULL)
	{
	  rows *= QO_TERM_SELECTIVITY (term);
	}
    }

  /* a query of one row at most, such as a unique key lookup, reads it whole under any LIMIT: no guess to check */
  env->limit_guessed = rows > 1.0
    && (DB_IS_NULL (&QO_ENV_LIMIT_VALUE (env)) || db_get_bigint (&QO_ENV_LIMIT_VALUE (env)) <= 0);

  return MIN (1.0, limit / MAX (1.0, rows));
}

/*
 * qo_term_join_node () - the inner node of a semi, anti or left outer join that a term is evaluated at
 *   return: the node, or NULL for a term of an inner join or of the WHERE clause
 *   env(in):
 *   term(in):
 */
static QO_NODE *
qo_term_join_node (QO_ENV * env, QO_TERM * term)
{
  QO_NODE *node;
  int i;

  if (QO_TERM_LOCATION (term) <= 0)
    {
      return NULL;
    }
  for (i = 0; i < env->Nnodes; i++)
    {
      node = QO_ENV_NODE (env, i);
      if (QO_NODE_LOCATION (node) == QO_TERM_LOCATION (term)
	  && (QO_NODE_PT_JOIN_TYPE (node) == PT_JOIN_SEMI || QO_NODE_PT_JOIN_TYPE (node) == PT_JOIN_ANTI
	      || QO_NODE_PT_JOIN_TYPE (node) == PT_JOIN_LEFT_OUTER))
	{
	  return node;
	}
    }
  return NULL;
}

/*
 * qo_orderby_limit_join_factor () - how the inner of a semi, anti or left outer join changes the rows of the query
 *   return: true for such a node, with *factor set
 *   env(in):
 *   node(in):
 *   factor(out): min (1, m) for a semi join, 1 - min (1, m) for an anti join, max (1, m) for a left outer join, m the
 *		  rows of the node that match an outer row (its cardinality times the selectivity of its terms)
 */
static bool
qo_orderby_limit_join_factor (QO_ENV * env, QO_NODE * node, double *factor)
{
  QO_TERM *term;
  double m;
  int i;

  if (QO_NODE_PT_JOIN_TYPE (node) != PT_JOIN_SEMI && QO_NODE_PT_JOIN_TYPE (node) != PT_JOIN_ANTI
      && QO_NODE_PT_JOIN_TYPE (node) != PT_JOIN_LEFT_OUTER)
    {
      return false;
    }

  m = MAX (1.0, QO_NODE_NCARD (node));
  for (i = 0; i < env->Nterms; i++)
    {
      term = QO_ENV_TERM (env, i);
      if (QO_TERM_CLASS (term) != QO_TC_TOTALLY_AFTER_JOIN && qo_term_join_node (env, term) == node)
	{
	  m *= QO_TERM_SELECTIVITY (term);
	}
    }

  switch (QO_NODE_PT_JOIN_TYPE (node))
    {
    case PT_JOIN_SEMI:
      *factor = MIN (1.0, m);
      break;
    case PT_JOIN_ANTI:
      *factor = 1.0 - MIN (1.0, m);
      break;
    default:
      *factor = MAX (1.0, m);
      break;
    }
  return true;
}

/*
 * qo_scan_has_join_term () - does an index scan take a join term as its key range or filter
 *   return: true/false
 *   plan(in):
 *
 * Note: such a scan is the inner of an index join (qo_generate_join_index_scan ()), read once per outer row.
 */
static bool
qo_scan_has_join_term (QO_PLAN * plan)
{
  BITSET_ITERATOR iter;
  int t;

  for (t = bitset_iterate (&(plan->plan_un.scan.terms), &iter); t != -1; t = bitset_next_member (&iter))
    {
      if (QO_IS_EDGE_TERM (QO_ENV_TERM (plan->info->env, t)))
	{
	  return true;
	}
    }
  for (t = bitset_iterate (&(plan->plan_un.scan.kf_terms), &iter); t != -1; t = bitset_next_member (&iter))
    {
      if (QO_IS_EDGE_TERM (QO_ENV_TERM (plan->info->env, t)))
	{
	  return true;
	}
    }

  return false;
}

/*
 * qo_scan_limit_fraction () - the share of its rows an index scan reads when it skips the ORDER BY or the GROUP BY
 *			       of a LIMIT query, or drives a LIMIT query without them
 *   return: the share, or 1 for a scan that reads its rows whole
 *   plan(in): an index scan whose cost is being computed
 *
 * Note: CBRD-28111. The scan is charged for this share of its rows (qo_iscan_cost ()), so that it competes by its
 *	 LIMIT cost with the other scans of its node and drives the nested loops above it at that cost. The plan
 *	 that reads it whole, as a nested loop inner, a hash or merge join input or a sort input, charges it whole
 *	 again (QO_PLAN_VARIABLE_CPU_COST_WHOLE ()). An index join inner is read once per outer row and is not
 *	 discounted. For an ORDER BY the share is the query's (qo_orderby_limit_fraction ()); for a GROUP BY it is
 *	 the rows of the LIMIT groups (CBRD-27685) over the rows of the key range. An index skip scan and a loose
 *	 index scan do not stop at the LIMIT and are charged whole. A multi range optimization scan reads the LIMIT
 *	 rows of each of its key ranges.
 */
static double
qo_scan_limit_fraction (QO_PLAN * plan)
{
  QO_PLANNER *planner;
  QO_NODE_INDEX_ENTRY *ni_entry;
  double rows_per_group, rows, range_rows, filter_sel, group_prob, ranges;
  int sort_col;

  if (plan == NULL || plan->info == NULL || plan->plan_un.scan.index == NULL || !qo_is_interesting_order_scan (plan))
    {
      return 1.0;
    }

  /* an index skip scan and a loose index scan search the index for every prefix value whatever the LIMIT */
  if (qo_is_index_iss_scan (plan) || qo_is_index_loose_scan (plan))
    {
      return 1.0;
    }

  planner = plan->info->planner;
  if (planner == NULL || planner->sort_limit_costing || qo_scan_has_join_term (plan))
    {
      return 1.0;
    }

  if (qo_is_index_mro_scan (plan))
    {
      /* the key ranges are the values of the columns before the first sort column that the key range holds; the scan
       * reads each of them in the ORDER BY order until its rows cannot enter the LIMIT rows any more */
      ni_entry = plan->plan_un.scan.index;
      sort_col = ni_entry->head->first_sort_column;
      if (sort_col < 1 || sort_col > ni_entry->cum_stats.pkeys_size || ni_entry->cum_stats.pkeys[sort_col - 1] < 1
	  || QO_NODE_NCARD (plan->plan_un.scan.node) < 1)
	{
	  return 1.0;
	}
      ranges = plan->iscan_range_rows * ni_entry->cum_stats.pkeys[sort_col - 1]
	/ (double) QO_NODE_NCARD (plan->plan_un.scan.node);
      qo_price_limit_guess (plan->info->env);
      rows = MAX (1.0, ranges) * qo_limit_rows (plan->info->env);
      return MIN (1.0, rows / MAX (1.0, (plan->info)->cardinality));
    }

  if ((planner->orderby_limit_fraction < 1.0 || plan->info->env->limit_guessed)
      && qo_plan_is_orderby_skip_candidate (plan))
    {
      /* a guessed LIMIT also prices the scan when its share comes out whole: a smaller LIMIT would discount it */
      qo_price_limit_guess (plan->info->env);
      if (planner->orderby_limit_fraction < 1.0)
	{
	  return planner->orderby_limit_fraction;
	}
    }

  if (planner->can_apply_limit_card && (plan->info->env->Nnodes == 1 || planner->limit_drive_costing))
    {
      /* without an ORDER BY every index scan that drives the query stops at the LIMIT (CBRD-29096). The estimated
       * rows count the terms left to the heap row, so the share reads LIMIT / selectivity rows of the key range, up to
       * the whole range when fewer than the LIMIT rows are expected to pass */
      qo_price_limit_guess (plan->info->env);
      return planner->unordered_limit_fraction;
    }

  if (planner->groupby_limit_groups > 0.0 && qo_plan_is_groupby_skip_candidate (plan))
    {
      rows_per_group = qo_groupby_skip_rows_per_group (plan, QO_ENV_PT_TREE (plan->info->env));
      if (rows_per_group < DBL_MAX)
	{
	  qo_price_limit_guess (plan->info->env);
	  /* the rows of the key range read for the LIMIT groups: rows_per_group counts the rows of a group before
	   * the filters, and a group is one of the LIMIT only when a row of it passes them */
	  range_rows = MAX (1.0, plan->iscan_range_rows);
	  filter_sel = MIN (1.0, (plan->info)->cardinality / range_rows);
	  group_prob = 1.0 - pow (1.0 - filter_sel, MAX (1.0, rows_per_group));
	  rows = planner->groupby_limit_groups * rows_per_group / MAX (group_prob, 1.0 / range_rows);
	  return MIN (1.0, rows / range_rows);
	}
    }

  return 1.0;
}

/*
 * qo_groupby_limit_groups () - groups a GROUP BY query reads before its LIMIT stops the scan
 *   return: LIMIT plus offset, GUESSED_BIND_LIMIT_CARD for a host variable, or 0 when the query reads every group
 *   env(in):
 *
 * Note: the LIMIT of a GROUP BY becomes a groupby_num () term of HAVING (pt_limit_to_numbering_expr ()), or an
 *	 orderby_num () term when the ORDER BY it came with was covered by the GROUP BY and removed; both stop the
 *	 scan once the groups are taken. Another HAVING term leaves unknown how many groups qualify, so such a query
 *	 does not count (CBRD-27685).
 */
static double
qo_groupby_limit_groups (QO_ENV * env)
{
  PARSER_CONTEXT *parser;
  PT_NODE *tree, *group_by, *term;
  DB_VALUE limit_val;
  double groups;

  if (env == NULL || (tree = QO_ENV_PT_TREE (env)) == NULL || (parser = QO_ENV_PARSER (env)) == NULL
      || !PT_IS_SELECT (tree))
    {
      return 0.0;
    }

  group_by = tree->info.query.q.select.group_by;
  if (group_by == NULL || group_by->flag.with_rollup || tree->info.query.limit == NULL
      || tree->info.query.order_by != NULL || tree->info.query.all_distinct == PT_DISTINCT
      || tree->info.query.q.select.connect_by != NULL || pt_has_analytic (parser, tree))
    {
      return 0.0;
    }

  for (term = tree->info.query.q.select.having; term != NULL; term = term->next)
    {
      if (!qo_is_groupby_limit_term (term))
	{
	  return 0.0;
	}
    }

  if (pt_get_query_limit_value (parser, tree, &limit_val, true) != NO_ERROR)
    {
      return 0.0;
    }
  if (DB_IS_NULL (&limit_val))
    {
      env->limit_guessed = true;
      return GUESSED_BIND_LIMIT_CARD;
    }

  groups = (double) db_get_bigint (&limit_val);
  pr_clear_value (&limit_val);
  return MAX (groups, 0.0);
}

/*
 * qo_is_groupby_limit_term () - is a HAVING term a bound of groupby_num () that a LIMIT was rewritten to
 *   return: true or false
 *   term(in):
 *
 * Note: besides the term of the GROUP BY's own LIMIT (PT_EXPR_INFO_GROUPBYNUM_LIMIT), an ORDER BY the GROUP BY covers
 *	 hands its orderby_num () bound to HAVING as a groupby_num () bound (qo_reduce_order_by_for ())
 */
static bool
qo_is_groupby_limit_term (PT_NODE * term)
{
  PT_NODE *arg1, *arg2;

  if (term == NULL || term->node_type != PT_EXPR || term->or_next != NULL)
    {
      return false;
    }

  if (PT_EXPR_INFO_IS_FLAGED (term, PT_EXPR_INFO_GROUPBYNUM_LIMIT))
    {
      return true;
    }

  arg1 = term->info.expr.arg1;
  arg2 = term->info.expr.arg2;
  switch (term->info.expr.op)
    {
    case PT_AND:
      /* LIMIT offset, count: groupby_num () > offset AND groupby_num () <= offset + count */
      return qo_is_groupby_limit_term (arg1) && qo_is_groupby_limit_term (arg2);

    case PT_LE:
    case PT_LT:
    case PT_GT:
    case PT_GE:
      return (arg1 != NULL && arg1->node_type == PT_FUNCTION
	      && arg1->info.function.function_type == PT_GROUPBY_NUM
	      && (PT_IS_CONST (arg2)
		  || (arg2 != NULL && arg2->node_type == PT_EXPR && arg2->info.expr.op == PT_PLUS
		      && PT_IS_CONST (arg2->info.expr.arg1) && PT_IS_CONST (arg2->info.expr.arg2))));

    default:
      return false;
    }
}

/*
 * qo_groupby_skip_driving_scan () - the scan whose order a plan skips the GROUP BY in
 *   return: the plan itself when it is a scan; the outermost scan of a chain of nested-loop joins, which emit the rows
 *	     in that scan's order unless an inner reads a class hierarchy or a partitioned class; NULL otherwise
 *   plan(in):
 *
 * Note: a join skips the GROUP BY with or without a LIMIT (CBRD-27187). With a LIMIT it also stops at the LIMIT
 *	 groups and is priced so (qo_plan_is_groupby_limit_join ()); without one it is priced as a whole join that
 *	 saves the GROUP BY sort the other plans pay (qo_top_plan_new ()).
 */
static QO_PLAN *
qo_groupby_skip_driving_scan (QO_PLAN * plan)
{
  QO_PLAN *inner;
  BITSET_ITERATOR iter;
  int i;

  while (plan->plan_type == QO_PLANTYPE_JOIN && QO_IS_NL_JOIN (plan))
    {
      /* an inner that reads a class hierarchy or the partitions of a class reads them as scan blocks one after
       * another, each over the whole outer scan (qexec_next_scan_block_iterations ()): the rows of a group do not
       * come together */
      inner = plan->plan_un.join.inner;
      for (i = bitset_iterate (&(inner->info->nodes), &iter); i != -1; i = bitset_next_member (&iter))
	{
	  if (QO_NODE_IS_CLASS_HIERARCHY (QO_ENV_NODE (plan->info->env, i)))
	    {
	      return NULL;
	    }
	}
      plan = plan->plan_un.join.outer;
    }

  return (plan->plan_type == QO_PLANTYPE_SCAN) ? plan : NULL;
}

/*
 * qo_plan_is_groupby_skip_candidate () - can a scan below a join drive a GROUP BY skip of the join
 *   return: true or false
 *   plan(in): a scan of one node of the join
 *
 * Note: the checks of qo_top_plan_new () that a scan plan answers by itself; the top plan decides.
 */
static bool
qo_plan_is_groupby_skip_candidate (QO_PLAN * plan)
{
  QO_ENV *env;
  PARSER_CONTEXT *parser;
  PT_NODE *tree, *group_by, *group_sort_list, *entity;
  bool is_index_w_prefix = false, groupby_skip = false;
  int t;

  if (plan == NULL || plan->plan_type != QO_PLANTYPE_SCAN || plan->info == NULL || !qo_is_interesting_order_scan (plan))
    {
      return false;
    }

  env = plan->info->env;
  parser = QO_ENV_PARSER (env);
  tree = QO_ENV_PT_TREE (env);
  group_by = tree->info.query.q.select.group_by;

  /* if we have rollup, we do not skip the group by */
  if (group_by == NULL || group_by->flag.with_rollup)
    {
      return false;
    }

  /* In RIGHT OUTER JOIN, all leading tables are used as null-supplying, so skip GROUP BY cannot be applied
   * (as qo_plan_is_orderby_skip_candidate ()). */
  if (qo_is_iscan_from_groupby (plan))
    {
      for (entity = QO_NODE_ENTITY_SPEC (plan->plan_un.scan.node)->next; entity != NULL; entity = entity->next)
	{
	  if (entity->info.spec.join_type == PT_JOIN_RIGHT_OUTER)
	    {
	      return false;
	    }
	}
    }

  for (t = 0; t < (signed) plan->info->planner->T; t++)
    {
      if (QO_TERM_CLASS (&plan->info->planner->term[t]) == QO_TC_TOTALLY_AFTER_JOIN)
	{
	  return false;		/* an inst_num () is evaluated before the GROUP BY */
	}
    }

  group_sort_list = qo_plan_compute_iscan_sort_list (plan, group_by, &is_index_w_prefix, false);
  if (group_sort_list == NULL)
    {
      return false;
    }

  /* ascending only: qo_top_plan_new () tries a descending scan for a plan that is a scan itself, not for a join */
  if (!is_index_w_prefix && qo_plan_order_iss_direction (plan) != PT_HINT_INDEX_SS_DESC)
    {
      groupby_skip = pt_sort_spec_cover_groupby (parser, group_sort_list, group_by, tree);
    }

  parser_free_node (parser, group_sort_list);
  return groupby_skip;
}

/*
 * qo_plan_is_groupby_limit_join () - does a nested-loop join stop where its GROUP BY skip takes the LIMIT groups
 *   return: true or false
 *   plan(in): the join
 *   rows_per_group(out): rows of the driving scan per group, from its index statistics
 */
static bool
qo_plan_is_groupby_limit_join (QO_PLAN * plan, double *rows_per_group)
{
  QO_PLAN *driving;

  if (plan->plan_type != QO_PLANTYPE_JOIN || !QO_IS_NL_JOIN (plan) || !QO_PLAN_HAS_LIMIT (plan)
      || plan->info->planner->groupby_limit_groups <= 0.0)
    {
      return false;
    }

  driving = qo_groupby_skip_driving_scan (plan);
  if (driving == NULL || driving->plan_un.scan.index == NULL || !qo_plan_is_groupby_skip_candidate (driving))
    {
      return false;
    }

  *rows_per_group = qo_groupby_skip_rows_per_group (driving, QO_ENV_PT_TREE (plan->info->env));
  return *rows_per_group < DBL_MAX;
}

/*
 * qo_mackert_lohman_pages () - distinct pages that N random probes touch in a T-page object
 *   return: estimated page count
 *   T(in): object size in pages
 *   N(in): number of probed rows (probes x rows per probe)
 *
 * Note: Mackert-Lohman approximation through a b-page buffer. Used for the repeated-probe
 *	 saturation of a nested loop's inner index scan: both the heap side and the leaf side
 *	 revisit the same pages across probes, so each side saturates near its own object size
 *	 (T = heap pages resp. index pages) instead of accruing per probe forever.
 */
static double
qo_mackert_lohman_pages (double T, double N)
{
  /* effective cache: the larger of cost_effective_cache_pages and the server's
   * data_buffer_pages (QO_EFFECTIVE_CACHE_PAGES), so b is never below the buffer's lower
   * bound and the T > b branch never divides by zero. */
  double b = QO_EFFECTIVE_CACHE_PAGES;
  double lim, pages_fetched;

  T = MAX (1.0, T);
  if (T <= b)
    {
      pages_fetched = (2.0 * T * N) / (2.0 * T + N);
      if (pages_fetched > T)
	{
	  pages_fetched = T;
	}
    }
  else
    {
      lim = (2.0 * T * b) / (2.0 * T - b);
      if (N <= lim)
	{
	  pages_fetched = (2.0 * T * N) / (2.0 * T + N);
	}
      else
	{
	  pages_fetched = b + (N - lim) * (T - b) / T;
	}
    }
  return pages_fetched;
}

/*
 * qo_plan_select_hint () - the hint bits of the select a plan belongs to
 *   return: the hints, PT_HINT_NONE when unavailable
 *   plan(in):
 */
static PT_HINT_ENUM
qo_plan_select_hint (QO_PLAN * plan)
{
  PT_NODE *tree;

  if (plan == NULL || plan->info == NULL || plan->info->env == NULL)
    {
      return PT_HINT_NONE;
    }

  tree = QO_ENV_PT_TREE (plan->info->env);
  return (tree != NULL && PT_IS_SELECT (tree)) ? tree->info.query.q.select.hint : PT_HINT_NONE;
}

/*
 * qo_plan_list_pages () - estimated pages of the list file a plan's result is materialized into
 *   return: cardinality * projected size / page size (as qo_hjoin_cost () sizes its inputs)
 *   plan(in):
 */
static double
qo_plan_list_pages (QO_PLAN * plan)
{
  if (plan == NULL || plan->info == NULL)
    {
      return 0.0;
    }

  return plan->info->cardinality * (double) plan->info->projected_size / (double) IO_PAGESIZE;
}

/*
 * qo_parallel_cost_divisor () - divisor for the work of a join the executor runs in parallel
 *   return: QO_PARALLEL_COST_DIVISOR capped by parallelism / 2, or 1 when no discount applies
 *   join(in): the join plan being costed
 *
 * Note: the degree is the PARALLEL(n) hint when given -- the executor then uses n and ignores
 *	 parallelism (compute_parallel_degree ()) -- else parallelism; a degree up to 2 turns the
 *	 discount off (at most 2x with 2 workers, hence the cap degree / 2), so PARALLEL(0|1)
 *	 does. So does a query block the executor runs serially whatever the plan
 *	 (qo_query_serial_level () QO_SERIAL_ALL), and a LIMIT that the joins can stop at
 *	 (can_apply_limit_card): such a query ends before workers pay off, and the LIMIT-aware
 *	 nested-loop costing decides those plans. A LIMIT above a GROUP BY or ORDER BY does not
 *	 stop the joins and keeps the discount.
 */
static double
qo_parallel_cost_divisor (QO_PLAN * join)
{
  PT_NODE *tree;
  double degree = (double) prm_get_integer_value (PRM_ID_PARALLELISM);
  double divisor, rows_per_group;

  if (join->info == NULL || join->info->planner == NULL || join->info->env == NULL)
    {
      return 1.0;
    }

  if (qo_query_serial_level (join->info->env) == QO_SERIAL_ALL)
    {
      return 1.0;
    }

  tree = QO_ENV_PT_TREE (join->info->env);
  if (tree != NULL && PT_IS_SELECT (tree))
    {
      if (tree->info.query.q.select.hint & PT_HINT_PARALLEL)
	{
	  degree = (double) tree->info.query.q.select.num_parallel_threads;
	}
    }

  divisor = MIN (QO_PARALLEL_COST_DIVISOR, degree / 2.0);
  if (divisor <= 1.0 || (QO_PLAN_HAS_LIMIT (join) && join->info->planner->can_apply_limit_card))
    {
      return 1.0;
    }

  /* a GROUP BY skip that stops at the LIMIT groups scans serially (scan_check_parallel_scan_possible ()) */
  if (join->plan_type == QO_PLANTYPE_JOIN && qo_plan_is_groupby_limit_join (join, &rows_per_group))
    {
      return 1.0;
    }

  return divisor;
}

/*
 * qo_skip_subquery () - parser_walk_tree pre-function that does not descend into a subquery
 *   (a subquery is planned with its own environment)
 */
static PT_NODE *
qo_skip_subquery (PARSER_CONTEXT * parser, PT_NODE * tree, void *arg, int *continue_walk)
{
  if (tree != NULL && PT_IS_QUERY (tree))
    {
      *continue_walk = PT_LIST_WALK;
    }

  return tree;
}

/*
 * qo_check_session_state_expr () - parser_walk_tree callback looking for a session variable
 *   return:
 *   parser(in):
 *   tree(in):
 *   arg(in/out): bool *, set when such a node is found
 *   continue_walk(in/out):
 */
static PT_NODE *
qo_check_session_state_expr (PARSER_CONTEXT * parser, PT_NODE * tree, void *arg, int *continue_walk)
{
  bool *found = (bool *) arg;

  if (tree != NULL && tree->node_type == PT_EXPR)
    {
      switch (tree->info.expr.op)
	{
	case PT_DEFINE_VARIABLE:
	case PT_EVALUATE_VARIABLE:
	  *found = true;
	  *continue_walk = PT_STOP_WALK;
	  break;
	default:
	  break;
	}
    }

  return tree;
}

/*
 * qo_check_serial_subquery () - parser_walk_tree pre-function that does not descend into a subquery
 *   but looks for a session variable anywhere in it
 *   return:
 *   parser(in):
 *   tree(in):
 *   arg(in/out): bool *, set when such a node is found
 *   continue_walk(in/out):
 *
 * Note: the executor keeps the scan serial for these in a subquery (SESSION_STATE_ACCESS,
 *	 px_scan_checker.cpp), and for a fixed-seed RAND, DRAND, RANDOM or DRANDOM in a correlated one
 *	 (FIXED_SEED_RAND), not for the other expressions of qo_check_serial_block_expr ().
 */
static PT_NODE *
qo_check_serial_subquery (PARSER_CONTEXT * parser, PT_NODE * tree, void *arg, int *continue_walk)
{
  bool *found = (bool *) arg;

  if (tree != NULL && PT_IS_QUERY (tree))
    {
      (void) parser_walk_leaves (parser, tree, NULL, NULL, qo_check_session_state_expr, found);
      *continue_walk = *found ? PT_STOP_WALK : PT_LIST_WALK;
    }

  return tree;
}

/*
 * qo_check_serial_block_expr () - parser_walk_tree callback looking for an expression of the
 *   select list or WHERE clause that keeps the executor from running the block in parallel
 *   return:
 *   parser(in):
 *   tree(in):
 *   arg(in/out): bool *, set when such a node is found
 *   continue_walk(in/out):
 *
 * Note: the PT counterparts of what scan_check_parallel_scan_possible () rejects in the XASL
 *	 (px_scan_checker.cpp): a method or a stored procedure without PARALLEL_ENABLE (TYPE_SP,
 *	 qo_check_method_call_parallel_eligibility ()), a serial NEXT_VALUE / CURRENT_VALUE /
 *	 serial_current_value_by_oid () and a session variable (the ARITH_TYPE opcodes T_NEXT_VALUE,
 *	 T_CURRENT_VALUE, T_CURRENT_VALUE_BY_OID, T_EVALUATE_VARIABLE, T_DEFINE_VARIABLE), a RAND,
 *	 DRAND, RANDOM or DRANDOM call whose seed is fixed in the statement (is_fixed_seed_rand ()), a
 *	 path expression and an object column (TYPE_ATTR_ID of DB_TYPE_OBJECT / DB_TYPE_OID). In the
 *	 select list the executor blocks the scan for all of these but the method call
 *	 (qo_check_serial_select_list_expr ()).
 */
static PT_NODE *
qo_check_serial_block_expr (PARSER_CONTEXT * parser, PT_NODE * tree, void *arg, int *continue_walk)
{
  bool *found = (bool *) arg;

  *continue_walk = PT_CONTINUE_WALK;
  if (tree == NULL)
    {
      return tree;
    }

  switch (tree->node_type)
    {
    case PT_METHOD_CALL:
      (void) qo_check_method_call_parallel_eligibility (parser, tree, found, continue_walk);
      break;

    case PT_EXPR:
      switch (tree->info.expr.op)
	{
	case PT_DEFINE_VARIABLE:
	case PT_EVALUATE_VARIABLE:
	  *found = true;
	  break;
	case PT_RAND:
	case PT_DRAND:
	case PT_RANDOM:
	case PT_DRANDOM:
	  /* a seed fixed in the statement keeps one generator for the call, which each worker's copy would start
	   * again (CBRD-28149); a seed that may change from row to row reseeds on every evaluation */
	  if (tree->info.expr.arg1 != NULL && pt_is_fixed_in_statement (parser, tree->info.expr.arg1))
	    {
	      *found = true;
	    }
	  break;
	default:
	  if (qo_expr_op_may_wait (tree->info.expr.op))
	    {
	      /* a serial and the statistics functions */
	      *found = true;
	    }
	  break;
	}
      break;

    case PT_DOT_:
      *found = true;
      break;

    case PT_FUNCTION:
      if (tree->info.function.function_type == F_CLASS_OF)
	{
	  /* reads the object's heap page */
	  *found = true;
	}
      break;

    case PT_NAME:
      if (tree->type_enum == PT_TYPE_OBJECT)
	{
	  *found = true;
	}
      break;

    default:
      break;
    }

  if (*found)
    {
      *continue_walk = PT_STOP_WALK;
    }

  return tree;
}

/*
 * qo_check_serial_select_list_expr () - qo_check_serial_block_expr () for the select list
 *   return:
 *   parser(in):
 *   tree(in):
 *   arg(in/out): bool *, set when such a node is found
 *   continue_walk(in/out):
 *
 * Note: a method or a stored procedure without PARALLEL_ENABLE in the output list does not
 *	 block the parallel scan: the executor only gathers the rows to the main thread to
 *	 evaluate it (TYPE_SP of an outptr_list sets CANNOT_LIST_MERGE, not CANNOT_PARALLEL_SCAN).
 *	 Its arguments are still checked.
 */
static PT_NODE *
qo_check_serial_select_list_expr (PARSER_CONTEXT * parser, PT_NODE * tree, void *arg, int *continue_walk)
{
  if (tree != NULL && tree->node_type == PT_METHOD_CALL)
    {
      *continue_walk = PT_CONTINUE_WALK;
      return tree;
    }

  return qo_check_serial_block_expr (parser, tree, arg, continue_walk);
}

/*
 * qo_check_hjoin_term_expr () - qo_check_serial_block_expr () for a hash join term
 *   return:
 *   parser(in):
 *   tree(in):
 *   arg(in/out): bool *, set when such a node is found
 *   continue_walk(in/out):
 *
 * Note: a serial is updated under a system operation and through the serial cache,
 *	 so the parallel probe workers may evaluate NEXT_VALUE and CURRENT_VALUE.
 *	 serial_current_value_by_oid () stays blocked as in qo_check_serial_block_expr (): only the
 *	 db_serial and information_schema.tables view specs call it, in their select lists.
 */
static PT_NODE *
qo_check_hjoin_term_expr (PARSER_CONTEXT * parser, PT_NODE * tree, void *arg, int *continue_walk)
{
  if (tree != NULL && tree->node_type == PT_EXPR
      && (tree->info.expr.op == PT_NEXT_VALUE || tree->info.expr.op == PT_CURRENT_VALUE))
    {
      *continue_walk = PT_CONTINUE_WALK;
      return tree;
    }

  return qo_check_serial_block_expr (parser, tree, arg, continue_walk);
}

/*
 * qo_query_serial_level () - what the executor runs serially in this query block whatever the plan
 *   return: QO_SERIAL_NONE, QO_SERIAL_SCANS (no scan, so no nested-loop block, runs in parallel;
 *	     a hash join keeps its own decision) or QO_SERIAL_ALL (nothing runs in parallel)
 *   env(in):
 *
 * Note: computed once per environment. Mirrors, at the parse tree the optimizer has, the
 *	 conditions under which the executor's checks on the XASL keep the block serial; they run
 *	 only after the plan is chosen, so the optimizer cannot call them. Keep the two in sync.
 *	 QO_SERIAL_ALL:
 *	 - SA mode, which has no worker pool;
 *	 - a query planned by pt_to_merge_xasl (), the USING source included: MERGE executes under
 *	   a system operation (is_under_system_operation ());
 *	 - the recursive part of a CTE, a correlated subquery and a CONNECT BY query, which
 *	   scan_check_parallel_scan_possible () (px_scan_checker.cpp) serializes with what they nest
 *	   (CTE_PROC recursive_part, dptr, CONNECTBY_PROC).
 *	 QO_SERIAL_SCANS, where scan_check_parallel_scan_possible () blocks the block's scans:
 *	 - the source query of UPDATE / DELETE (UPDATE_PROC, DELETE_PROC) and SELECT ... FOR UPDATE;
 *	 - a select list or WHERE clause holding one of the expressions of
 *	   qo_check_serial_block_expr () (T_EVALUATE_VARIABLE, T_DEFINE_VARIABLE, T_NEXT_VALUE,
 *	   T_CURRENT_VALUE, T_CURRENT_VALUE_BY_OID, a fixed-seed RAND, DRAND, RANDOM or DRANDOM, an
 *	   attribute of DB_TYPE_OBJECT), a WHERE clause
 *	   holding a method or a stored procedure without PARALLEL_ENABLE (TYPE_SP), or a path
 *	   expression;
 *	 - a subquery of the select list or WHERE clause holding a session variable anywhere
 *	   (SESSION_STATE_ACCESS).
 *	 Rarer cases stay costed as parallel: an uncorrelated scalar subquery used as is in a
 *	 select list, a session variable in a subquery of another clause (HAVING, GROUP BY,
 *	 ORDER BY, a join condition), a derived table inside the recursive part of a CTE (planned
 *	 with its own environment before the part), an ALL superclass scan, a system catalog scan,
 *	 a fixed-seed RAND, DRAND, RANDOM or DRANDOM in a correlated subquery (FIXED_SEED_RAND).
 */
static int
qo_query_serial_level (QO_ENV * env)
{
  PARSER_CONTEXT *parser = QO_ENV_PARSER (env);
  PT_NODE *tree = QO_ENV_PT_TREE (env);
  int level = QO_SERIAL_NONE;
  bool found = false;

  if (env->serial_level >= 0)
    {
      return env->serial_level;
    }

#if defined (SA_MODE)
  /* no worker pool */
  (void) parser;
  (void) tree;
  (void) found;
  level = QO_SERIAL_ALL;
#else /* SA_MODE */
  if (parser != NULL && parser->flag.is_generating_merge_xasl)
    {
      level = QO_SERIAL_ALL;
    }
  else if (tree != NULL && PT_IS_SELECT (tree))
    {
      if (PT_SELECT_INFO_IS_FLAGED (tree, PT_SELECT_INFO_IS_MERGE_QUERY)
	  || tree->info.query.is_subquery == PT_IS_CTE_REC_SUBQUERY || tree->info.query.correlation_level > 0
	  || tree->info.query.q.select.connect_by != NULL)
	{
	  level = QO_SERIAL_ALL;
	}
      else if (PT_SELECT_INFO_IS_FLAGED (tree, PT_SELECT_INFO_IS_UPD_DEL_QUERY | PT_SELECT_INFO_FOR_UPDATE))
	{
	  level = QO_SERIAL_SCANS;
	}
      else
	{
	  PT_NODE *spec;

	  /* a path expression is resolved into path entities of its FROM spec */
	  for (spec = tree->info.query.q.select.from; spec != NULL && !found; spec = spec->next)
	    {
	      if (spec->node_type == PT_SPEC && spec->info.spec.path_entities != NULL)
		{
		  found = true;
		}
	    }

	  if (!found)
	    {
	      (void) parser_walk_tree (parser, tree->info.query.q.select.list, qo_check_serial_subquery, &found,
				       qo_check_serial_select_list_expr, &found);
	    }
	  if (!found)
	    {
	      (void) parser_walk_tree (parser, tree->info.query.q.select.where, qo_check_serial_subquery, &found,
				       qo_check_serial_block_expr, &found);
	    }

	  level = found ? QO_SERIAL_SCANS : QO_SERIAL_NONE;
	}
    }
#endif /* SA_MODE */

  env->serial_level = level;
  return level;
}

/*
 * qo_check_groupby_skip_serial_agg () - parser_walk_tree callback looking for what keeps a GROUP BY skip serial
 *   return:
 *   parser(in):
 *   tree(in):
 *   arg(in/out): bool *, set when such a node is found
 *   continue_walk(in/out):
 *
 * Note: the PT counterparts of what is_groupby_skip_parallel () (px_scan_checker.cpp) rejects: groupby_num (),
 *	 a DISTINCT aggregate and an aggregate whose partial results the leader cannot combine
 *	 (is_combinable_function ()). Keep the two in sync.
 */
static PT_NODE *
qo_check_groupby_skip_serial_agg (PARSER_CONTEXT * parser, PT_NODE * tree, void *arg, int *continue_walk)
{
  bool *found = (bool *) arg;

  *continue_walk = PT_CONTINUE_WALK;
  if (tree == NULL || !pt_is_aggregate_function (parser, tree))
    {
      return tree;
    }

  switch (tree->info.function.function_type)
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
      if (tree->info.function.all_or_distinct == PT_DISTINCT)
	{
	  *found = true;
	}
      break;

    default:
      *found = true;
      break;
    }

  if (*found)
    {
      *continue_walk = PT_STOP_WALK;
    }

  return tree;
}

/*
 * qo_groupby_skip_runs_parallel () - does the executor split a GROUP BY skip scan among parallel workers
 *   return: true or false
 *   scan(in): a full index scan read for the GROUP BY order (QO_SCANMETHOD_INDEX_GROUPBY_SCAN)
 *
 * Note: such a scan is kept only to skip the GROUP BY (qo_check_plan_on_info ()). Whether the skip runs in parallel
 *	 is decided after the plan is chosen, by qo_apply_parallel_index_scan_threshold () and is_groupby_skip_parallel ()
 *	 (px_scan_checker.cpp); this mirrors both before (CBRD-27187). Keep them in sync. A GROUP BY that stops at its
 *	 LIMIT, which runs serially, gets no discount from qo_parallel_cost_divisor ().
 */
static bool
qo_groupby_skip_runs_parallel (QO_PLAN * scan)
{
  QO_ENV *env;
  PT_NODE *tree;
  QO_ATTR_CUM_STATS *cum_stats;
  QO_TERM *termp;
  BITSET_ITERATOR iter;
  double sel;
  bool found = false;
  int t;

  if (scan->info == NULL || (env = scan->info->env) == NULL || (tree = QO_ENV_PT_TREE (env)) == NULL
      || !PT_IS_SELECT (tree) || scan->plan_un.scan.index == NULL)
    {
      return false;
    }

  /* a PARALLEL hint bypasses the size checks of qo_apply_parallel_index_scan_threshold () */
  if (!(tree->info.query.q.select.hint & PT_HINT_PARALLEL))
    {
      cum_stats = &scan->plan_un.scan.index->cum_stats;
      if (!cum_stats->is_indexed || cum_stats->pages <= 0)
	{
	  return false;
	}

      if (qo_is_index_covering_scan (scan)
	  && qo_groupby_skip_rows_per_group (scan, tree) < QO_PARALLEL_GROUPBY_SKIP_MIN_ROWS_PER_GROUP)
	{
	  return false;
	}

      sel = 1.0;
      for (t = bitset_iterate (&(scan->plan_un.scan.terms), &iter); t != -1; t = bitset_next_member (&iter))
	{
	  termp = QO_ENV_TERM (env, t);
	  if (!QO_TERM_IS_FLAGED (termp, QO_TERM_SEL_FROM_HISTOGRAM))
	    {
	      return false;
	    }
	  sel *= QO_TERM_SELECTIVITY (termp);
	}

      if (ceil (MIN (sel, 1.0) * (double) cum_stats->pages)
	  < (double) prm_get_integer_value (PRM_ID_PARALLEL_INDEX_SCAN_PAGE_THRESHOLD))
	{
	  return false;
	}
    }

  (void) parser_walk_tree (QO_ENV_PARSER (env), tree->info.query.q.select.list, qo_skip_subquery, NULL,
			   qo_check_groupby_skip_serial_agg, &found);
  if (!found)
    {
      (void) parser_walk_tree (QO_ENV_PARSER (env), tree->info.query.q.select.having, qo_skip_subquery, NULL,
			       qo_check_groupby_skip_serial_agg, &found);
    }

  return !found;
}

/*
 * qo_check_order_bound_agg () - parser_walk_tree callback looking for an aggregate whose result depends on the order
 *				  of its input rows
 *   return:
 *   parser(in):
 *   tree(in):
 *   arg(in/out): bool *, set when such an aggregate is found
 *   continue_walk(in/out):
 *
 * Note: the PT counterpart of is_order_free_function () (px_scan_checker.cpp). Keep the two in sync.
 */
static PT_NODE *
qo_check_order_bound_agg (PARSER_CONTEXT * parser, PT_NODE * tree, void *arg, int *continue_walk)
{
  bool *found = (bool *) arg;

  *continue_walk = PT_CONTINUE_WALK;
  if (tree == NULL || !pt_is_aggregate_function (parser, tree))
    {
      return tree;
    }

  switch (tree->info.function.function_type)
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
      break;

    default:
      *found = true;
      *continue_walk = PT_STOP_WALK;
      break;
    }

  return tree;
}

/*
 * qo_query_reads_list_in_order () - does this query block read the rows of the lists it scans in their order
 *   return: true or false
 *   env(in):
 *
 * Note: computed once per environment. Mirrors, at the parse tree, the block side of what keeps the scan of an ordered
 *	 list serial in px_scan_checker.cpp: the block ignores the order of its input when it only aggregates with
 *	 is_input_order_free () aggregates, when its own ORDER BY sorts its output (sorts_own_output), or when it is
 *	 DISTINCT, and has no ROWNUM. A block that only forwards the rows to a reader that ignores their order is
 *	 taken as reading in order: who reads the block is not known here. Keep the two in sync.
 */
static bool
qo_query_reads_list_in_order (QO_ENV * env)
{
  PARSER_CONTEXT *parser = QO_ENV_PARSER (env);
  PT_NODE *tree = QO_ENV_PT_TREE (env);
  bool in_order = true;
  bool found = false;

  if (env->reads_list_in_order >= 0)
    {
      return env->reads_list_in_order != 0;
    }

  if (tree != NULL && PT_IS_SELECT (tree) && tree->info.query.q.select.group_by == NULL
      && !pt_has_inst_num (parser, tree->info.query.q.select.list)
      && !pt_has_inst_num (parser, tree->info.query.q.select.where)
      && (tree->info.query.limit == NULL || tree->info.query.order_by != NULL))
    {
      if (tree->info.query.order_by != NULL)
	{
	  in_order = pt_has_analytic (parser, tree);
	}
      else if (PT_SELECT_INFO_IS_FLAGED (tree, PT_SELECT_INFO_HAS_AGG) && !pt_has_analytic (parser, tree))
	{
	  (void) parser_walk_tree (parser, tree->info.query.q.select.list, qo_skip_subquery, NULL,
				   qo_check_order_bound_agg, &found);
	  if (!found)
	    {
	      (void) parser_walk_tree (parser, tree->info.query.q.select.having, qo_skip_subquery, NULL,
				       qo_check_order_bound_agg, &found);
	    }
	  in_order = found;
	}
      else if (tree->info.query.all_distinct == PT_DISTINCT && !pt_has_analytic (parser, tree))
	{
	  in_order = false;
	}
    }

  env->reads_list_in_order = in_order ? 1 : 0;
  return in_order;
}

/*
 * qo_scan_runs_parallel () - does the executor split this scan among parallel workers
 *   return: true for a heap scan of at least parallel_scan_page_threshold pages, and for a full index scan read for
 *	     the GROUP BY order that the GROUP BY skip runs in parallel (qo_groupby_skip_runs_parallel ())
 *   scan(in):
 *
 * Note: other index scans are treated as serial. parallel_scan_page_threshold is a server-only
 *	 parameter, so a CS client always sees its default (256) here while SA mode reads
 *	 cubrid.conf; test_mode lowers only the server's copy (prm_tune_parameters (),
 *	 SERVER_MODE). Do not give it PRM_FOR_CLIENT / PRM_FORCE_SERVER: plan choices must not
 *	 follow test_mode.
 */
static bool
qo_scan_runs_parallel (QO_PLAN * scan)
{
  return (scan->plan_type == QO_PLANTYPE_SCAN
	  && !(qo_plan_select_hint (scan) & PT_HINT_NO_PARALLEL_SCAN)
	  && (scan->info == NULL || qo_query_serial_level (scan->info->env) == QO_SERIAL_NONE)
	  && ((qo_is_seq_scan (scan)
	       && ((double) QO_NODE_TCARD (scan->plan_un.scan.node)
		   >= (double) prm_get_integer_value (PRM_ID_PARALLEL_SCAN_PAGE_THRESHOLD))
	       && !(QO_NODE_ORDERED_LIST (scan->plan_un.scan.node) && scan->info != NULL
		    && qo_query_reads_list_in_order (scan->info->env)))
	      || (qo_is_iscan_from_groupby (scan) && qo_groupby_skip_runs_parallel (scan))));
}

/*
 * qo_plan_drives_parallel () - would a nested-loop chain driven by this plan run in parallel
 *   return: true if the executor splits the driving scan of the chain among workers
 *   plan(in): the outer of a nested loop
 *
 * Note: the executor parallelizes a nested-loop chain by splitting its driving (outermost)
 *	 scan among workers, each running the whole chain, so the answer is inherited: a heap scan
 *	 by its own size and the rows it returns (QO_PARALLEL_DRIVE_MIN_ROWS), a nested loop by its
 *	 own parallel_driven, and a hash join, merge join
 *	 or sort -- whose result is materialized into a list file that the chain then scans -- by
 *	 the estimated size of that list.
 */
static bool
qo_plan_drives_parallel (QO_PLAN * plan)
{
  if (plan == NULL || plan->info == NULL || qo_query_serial_level (plan->info->env) != QO_SERIAL_NONE)
    {
      return false;
    }

  if (plan->plan_type == QO_PLANTYPE_SCAN)
    {
      /* the scan itself still runs in parallel (qo_scan_runs_parallel ()), but the chain gains only if its rows
       * spread over the workers */
      return qo_scan_runs_parallel (plan) && plan->info->cardinality >= QO_PARALLEL_DRIVE_MIN_ROWS;
    }

  if (plan->plan_type == QO_PLANTYPE_JOIN && QO_IS_NL_JOIN (plan))
    {
      return plan->parallel_driven;
    }

  return (!(qo_plan_select_hint (plan) & PT_HINT_NO_PARALLEL_SCAN)
	  && qo_plan_list_pages (plan) >= (double) prm_get_integer_value (PRM_ID_PARALLEL_SCAN_PAGE_THRESHOLD));
}

/*
 * qo_hjoin_side_runs_parallel () - would the executor run this build side of a hash join in parallel
 *   return: true when the side's parallel path is taken
 *   plan(in): the hash join plan
 *   divisor(in): qo_parallel_cost_divisor () of the plan
 *   spills(in): the build input exceeds the in-memory limit (the partitioned path)
 *   build_pages(in), probe_pages(in): estimated pages of the build and probe input lists
 *
 * Note: decided afresh for every hash join, whatever its inputs did. parallel_opt_use, set by
 *	 qo_join_new () before the join is costed, already folds in NO_PARALLEL_HASH_JOIN,
 *	 PARALLEL(0|1), a MERGE query and a join predicate calling a non-PARALLEL_ENABLE method.
 *	 The cost keeps the two paths of the hash join that wrote both inputs to list files,
 *	 so that the plans it chose stay: a partitioned join ran build and probe in parallel
 *	 when the larger input list reached parallel_hash_join_page_threshold, an in-memory one
 *	 only the probe, when the probe list did. The threshold is the parameter's default (see
 *	 qo_scan_runs_parallel ()).
 */
static bool
qo_hjoin_side_runs_parallel (QO_PLAN * plan, double divisor, bool spills, double build_pages, double probe_pages)
{
  double threshold = (double) prm_get_integer_value (PRM_ID_PARALLEL_HASH_JOIN_PAGE_THRESHOLD);

  if (divisor <= 1.0
      || (plan->parallel_opt_use != PLAN_PARALLEL_OPT_USE && plan->parallel_opt_use != PLAN_PARALLEL_OPT_CAN_USE))
    {
      return false;
    }

  return (spills ? MAX (build_pages, probe_pages) : probe_pages) >= threshold;
}

/*
 * qo_join_input_factor () - multiplier for the variable cost of a hash join input
 *   return: 1 / divisor when the input is a heap scan the executor parallelizes, else 1
 *   input(in): the outer or inner of a hash join (whose inputs are read once)
 *   divisor(in):
 *
 * Note: scan plans keep their serial cost (the access paths of one table are compared at
 *	 serial cost, and the same scan plan may serve as a per-row nested-loop inner), so the
 *	 discount of a parallel input scan is applied by the join that consumes it. Join inputs
 *	 already carry their own discounts.
 */
static double
qo_join_input_factor (QO_PLAN * input, double divisor)
{
  return (divisor > 1.0 && qo_scan_runs_parallel (input)) ? 1.0 / divisor : 1.0;
}

/*
 * qo_node_partition_key () - the partition key column of a partitioned table, when the partition expression is the
 *	column itself
 *   return: the column name, or NULL
 *   node(in):
 *   partitions(out): the partition count, or NULL
 */
static const char *
qo_node_partition_key (QO_NODE * node, int *partitions)
{
  SM_PARTITION *partition;
  DB_VALUE *attr_name;
  DB_VALUE part_count;
  const char *key_name;
  int key_len;

  if (!QO_NODE_IS_CLASS_PARTITIONED (node))
    {
      return NULL;
    }

  partition = QO_NODE_INFO_SMCLASS (node)->partition;
  if (partition->values == NULL || setobj_get_element_ptr (partition->values->set, 0, &attr_name) != NO_ERROR
      || set_get_element_nocopy (partition->values, 1, &part_count) != NO_ERROR || DB_IS_NULL (attr_name)
      || DB_IS_NULL (&part_count) || (key_name = db_get_string (attr_name)) == NULL)
    {
      return NULL;
    }
  if (partitions != NULL)
    {
      *partitions = MAX (1, db_get_int (&part_count));
    }

  /* the partition expression is kept as "SELECT [key] FROM ..." */
  key_len = (int) strlen (key_name);
  if (partition->expr == NULL || strncmp (partition->expr, "SELECT [", 8) != 0
      || intl_identifier_ncasecmp (partition->expr + 8, key_name, key_len) != 0
      || strncmp (partition->expr + 8 + key_len, "] FROM", 6) != 0)
    {
      return NULL;
    }

  return key_name;
}

/*
 * qo_nl_inner_prunes_per_row () - whether a join term prunes a partitioned NL inner to its partition for each outer row
 *   return: bool
 *   node(in): the inner node, a partitioned table
 *   outer_nodes(in): the nodes of the outer
 *   terms(in): the terms the inner scan evaluates
 *
 * Note: an equality of the partition key and an outer column of the same type picks one partition per outer row
 *	 (partition_prune_spec_for_row ()). The partition expression must be the key column itself. Only integer and
 *	 date / time keys: a hash partition hashes the outer value as it is, and a string under another collation, a
 *	 NUMERIC of another scale or a float zero of the other sign would hash apart from the key it is equal to
 *	 (CBRD-27866).
 */
bool
qo_nl_inner_prunes_per_row (QO_NODE * node, BITSET * outer_nodes, BITSET * terms)
{
  QO_ENV *env = QO_NODE_ENV (node);
  QO_TERM *term;
  PT_NODE *expr, *key, *other;
  const char *key_name;
  UINTPTR spec_id;
  BITSET_ITERATOR bi;
  int t;

  key_name = qo_node_partition_key (node, NULL);
  if (key_name == NULL)
    {
      return false;
    }

  spec_id = QO_NODE_ENTITY_SPEC (node)->info.spec.id;
  for (t = bitset_iterate (terms, &bi); t != -1; t = bitset_next_member (&bi))
    {
      term = QO_ENV_TERM (env, t);
      expr = QO_TERM_PT_EXPR (term);
      if (expr == NULL || expr->node_type != PT_EXPR || expr->info.expr.op != PT_EQ
	  || !bitset_intersects (&(QO_TERM_NODES (term)), outer_nodes))
	{
	  continue;
	}

      key = expr->info.expr.arg1;
      other = expr->info.expr.arg2;
      if (key == NULL || key->node_type != PT_NAME || key->info.name.spec_id != spec_id)
	{
	  key = expr->info.expr.arg2;
	  other = expr->info.expr.arg1;
	}
      if (key == NULL || key->node_type != PT_NAME || key->info.name.spec_id != spec_id
	  || intl_identifier_casecmp (key->info.name.original, key_name) != 0 || other == NULL
	  || other->node_type != PT_NAME || other->info.name.spec_id == spec_id || other->type_enum != key->type_enum)
	{
	  continue;
	}

      switch (key->type_enum)
	{
	case PT_TYPE_SMALLINT:
	case PT_TYPE_INTEGER:
	case PT_TYPE_BIGINT:
	case PT_TYPE_DATE:
	case PT_TYPE_TIME:
	case PT_TYPE_DATETIME:
	case PT_TYPE_TIMESTAMP:
	  return true;
	default:
	  break;
	}
    }

  return false;
}

/*
 * qo_nl_inner_partitions () - the partitions a nested-loop inner scan of the node probes for an outer key
 *   return: the partition count of a partitioned table, 1 for any other table or one a constant prunes,
 *	     0 for one a join term prunes per outer row
 *   planp(in): the nested-loop join
 *   node(in): the inner node
 *
 * Note: the inner walks its partitions per outer row (CBRD-27866). A constant term on the partition key prunes them
 *	 when the scan is opened, and a join term on it prunes them for each outer row
 *	 (qo_nl_inner_prunes_per_row ()); which ones is not known here, so the scan is then taken to read one.
 */
static int
qo_nl_inner_partitions (QO_PLAN * planp, QO_NODE * node)
{
  QO_ENV *env = QO_NODE_ENV (node);
  QO_PLAN *inner = planp->plan_un.join.inner;
  QO_TERM *term;
  QO_SEGMENT *seg;
  BITSET scan_terms;
  BITSET_ITERATOR bi, si;
  const char *key_name;
  int partitions = 1, t, s;
  bool prunes;

  key_name = qo_node_partition_key (node, &partitions);
  if (!QO_NODE_IS_CLASS_PARTITIONED (node) || partitions <= 1)
    {
      return 1;
    }

  if (key_name != NULL)
    {
      for (t = bitset_iterate (&(QO_NODE_SARGS (node)), &bi); t != -1; t = bitset_next_member (&bi))
	{
	  term = QO_ENV_TERM (env, t);
	  for (s = bitset_iterate (&(QO_TERM_SEGS (term)), &si); s != -1; s = bitset_next_member (&si))
	    {
	      seg = QO_ENV_SEG (env, s);
	      if (QO_SEG_HEAD (seg) == node && QO_SEG_NAME (seg) != NULL
		  && !intl_identifier_casecmp (QO_SEG_NAME (seg), key_name))
		{
		  return 1;
		}
	    }
	}
    }

  /* the terms on the inner node; read them from info->terms, not join_terms, which the temporary plan of
   * qo_find_best_nljoin_inner_plan_on_info () leaves uninitialized */
  bitset_init (&scan_terms, env);
  for (t = bitset_iterate (&(planp->info->terms), &bi); t != -1; t = bitset_next_member (&bi))
    {
      if (BITSET_MEMBER (QO_TERM_NODES (QO_ENV_TERM (env, t)), QO_NODE_IDX (node)))
	{
	  bitset_add (&scan_terms, t);
	}
    }
  bitset_union (&scan_terms, &(inner->sarged_terms));
  bitset_union (&scan_terms, &(inner->plan_un.scan.terms));
  bitset_union (&scan_terms, &(inner->plan_un.scan.kf_terms));
  prunes = qo_nl_inner_prunes_per_row (node, &(planp->plan_un.join.outer->info->nodes), &scan_terms);
  bitset_delset (&scan_terms);

  return prunes ? 0 : partitions;
}

/*
 * qo_outer_seg_ndv () - distinct values of a column among the rows of its table an outer holds
 *   return: the estimate, 0 without statistics
 *   env(in):
 *   seg(in): a column of a table in the outer
 *   outer_nodes(in): the tables of the outer
 *   rows(in): the outer rows
 */
static double
qo_outer_seg_ndv (QO_ENV * env, QO_SEGMENT * seg, BITSET * outer_nodes, double rows)
{
  QO_NODE *node = QO_SEG_HEAD (seg);
  double seg_ndv = qo_seg_ndv (seg);
  double node_rows;

  if (seg_ndv <= 0.0 || QO_NODE_NCARD (node) <= 0)
    {
      return 0.0;
    }

  node_rows = qo_node_rows_in_join (env, node, outer_nodes, rows);
  if (node_rows <= 0.0)
    {
      return 0.0;
    }

  return qo_estimate_ndv ((double) QO_NODE_NCARD (node), node_rows, seg_ndv);
}

/*
 * qo_nl_outer_key_ndv () - the number of distinct memoize keys among the outer rows of a nested-loop join
 *   return: the estimate, at most rows; rows when it cannot be estimated or the inner is not memoized
 *   planp(in): the nested-loop join
 *   inner_node(in): the node the inner scans
 *   rows(in): the outer rows the inner is probed for
 *
 * Note: the memoize key of an NL inner is the outer columns of the terms the inner evaluates. The memo of an inner
 *	 walked per outer row spans the walk of its partitions, so only a key it has not seen probes them again
 *	 (CBRD-27866). Each outer column counts with its NDV in the outer rows (qo_outer_seg_ndv ()), an equivalence
 *	 class once. The executor does not memoize a scan that locks the rows it reads (UPDATE / DELETE, FOR UPDATE),
 *	 nor with memoize_memory_limit = 0.
 */
static double
qo_nl_outer_key_ndv (QO_PLAN * planp, QO_NODE * inner_node, double rows)
{
  QO_ENV *env = planp->info->env;
  QO_PLAN *outer = planp->plan_un.join.outer;
  PT_NODE *tree = QO_ENV_PT_TREE (env);
  QO_TERM *term;
  QO_SEGMENT *seg;
  BITSET key_segs;
  BITSET_ITERATOR bi, si;
  double key_ndv = 1.0, seg_ndv;
  bool found = false;
  int t, s;

  if (prm_get_bigint_value (PRM_ID_MEMOIZE_MEMORY_LIMIT) <= 0
      || (tree != NULL && PT_IS_SELECT (tree)
	  && PT_SELECT_INFO_IS_FLAGED (tree, PT_SELECT_INFO_IS_UPD_DEL_QUERY | PT_SELECT_INFO_FOR_UPDATE)))
    {
      return rows;
    }

  /* the outer columns of the terms on the inner node; info->terms also holds the terms among the
   * outer nodes, which are not part of the key */
  bitset_init (&key_segs, env);
  for (t = bitset_iterate (&(planp->info->terms), &bi); t != -1; t = bitset_next_member (&bi))
    {
      term = QO_ENV_TERM (env, t);
      if (!BITSET_MEMBER (QO_TERM_NODES (term), QO_NODE_IDX (inner_node)))
	{
	  continue;
	}

      for (s = bitset_iterate (&(QO_TERM_SEGS (term)), &si); s != -1; s = bitset_next_member (&si))
	{
	  if (BITSET_MEMBER (outer->info->nodes, QO_NODE_IDX (QO_SEG_HEAD (QO_ENV_SEG (env, s)))))
	    {
	      bitset_add (&key_segs, s);
	    }
	}
    }

  for (s = bitset_iterate (&key_segs, &si); s != -1; s = bitset_next_member (&si))
    {
      seg_ndv = qo_outer_seg_ndv (env, QO_ENV_SEG (env, s), &(outer->info->nodes), rows);
      if (seg_ndv <= 0.0)
	{
	  /* no statistics */
	  found = false;
	  break;
	}

      /* columns of one equivalence class hold the same value in a row (x.k = o.k): count the class once,
       * with the fewest distinct values among its columns */
      seg = QO_ENV_SEG (env, s);
      if (QO_SEG_EQCLASS (seg) != NULL)
	{
	  BITSET_ITERATOR oi;
	  int o;
	  bool counted = false;

	  for (o = bitset_iterate (&key_segs, &oi); o != -1 && !counted; o = bitset_next_member (&oi))
	    {
	      QO_SEGMENT *other = QO_ENV_SEG (env, o);
	      double other_ndv;

	      if (o == s || QO_SEG_EQCLASS (other) != QO_SEG_EQCLASS (seg))
		{
		  continue;
		}
	      other_ndv = qo_outer_seg_ndv (env, other, &(outer->info->nodes), rows);
	      counted = (other_ndv > 0.0 && (other_ndv < seg_ndv || (other_ndv == seg_ndv && o < s)));
	    }
	  if (counted)
	    {
	      continue;
	    }
	}

      key_ndv *= seg_ndv;
      found = true;
    }
  bitset_delset (&key_segs);

  return found ? MIN (rows, MAX (1.0, key_ndv)) : rows;
}

/*
 * qo_nljoin_cost () -
 *   return:
 *   planp(in):
 */
static void
qo_nljoin_cost (QO_PLAN * planp)
{
  QO_PLAN *inner, *outer;
  double inner_io_cost, inner_cpu_cost, outer_io_cost, outer_cpu_cost;
  double guessed_result_cardinality, limit_val, outer_card, required_card, inner_scan_card, inner_fetch_rows;
  double divisor, rows_per_group, limit_rows;
  bool is_groupby_limit = false;

  inner = planp->plan_un.join.inner;

  /* for worst cost */
  if (inner->fixed_cpu_cost == QO_INFINITY || inner->fixed_io_cost == QO_INFINITY
      || inner->variable_cpu_cost == QO_INFINITY || inner->variable_io_cost == QO_INFINITY)
    {
      qo_worst_cost (planp);
      return;
    }

  outer = planp->plan_un.join.outer;

  /* for worst cost */
  if (outer->fixed_cpu_cost == QO_INFINITY || outer->fixed_io_cost == QO_INFINITY
      || outer->variable_cpu_cost == QO_INFINITY || outer->variable_io_cost == QO_INFINITY)
    {
      qo_worst_cost (planp);
      return;
    }

  /* CPU and IO costs which are fixed againt join */
  planp->fixed_cpu_cost = outer->fixed_cpu_cost + inner->fixed_cpu_cost;
  planp->fixed_io_cost = outer->fixed_io_cost + inner->fixed_io_cost;

  /* inner side CPU cost of nested-loop block join */
  if (outer->plan_type == QO_PLANTYPE_SORT && outer->plan_un.sort.sort_type == SORT_LIMIT)
    {
      /* cardinality of a SORT_LIMIT plan is given by the value of the query limit */
      guessed_result_cardinality = (double) db_get_bigint (&QO_ENV_LIMIT_VALUE (outer->info->env));
    }
  else if ((is_groupby_limit = qo_plan_is_groupby_limit_join (planp, &rows_per_group))
	   || (QO_PLAN_HAS_LIMIT (planp)
	       && (planp->info->planner->can_apply_limit_card || qo_plan_is_orderby_skip_candidate (planp))))
    {
      if (is_groupby_limit)
	{
	  /* a GROUP BY skip stops after the LIMIT groups (CBRD-27685): the outer rows of those groups, which the
	   * GROUP BY does not bound in rows */
	  limit_val = planp->info->planner->groupby_limit_groups * rows_per_group;
	  limit_rows = DBL_MAX;
	  qo_price_limit_guess (planp->info->env);
	}
      else
	{
	  if (QO_PLAN_HAS_CONSTANT_LIMIT (planp))
	    {
	      limit_val = (double) db_get_bigint (&QO_ENV_LIMIT_VALUE (planp->info->env));
	    }
	  else
	    {
	      limit_val = GUESSED_BIND_LIMIT_CARD;
	      planp->info->env->limit_guessed = true;
	      qo_price_limit_guess (planp->info->env);
	    }
	  limit_rows = limit_val;
	}

      if (!is_groupby_limit && planp->info->planner->orderby_limit_fraction < 1.0
	  && qo_plan_is_orderby_skip_candidate (planp))
	{
	  /* the join reads its outer in the ORDER BY order and stops at the LIMIT: the share of the outer rows the
	   * query reads (qo_orderby_limit_fraction (), CBRD-28111), the share its outer scan was charged for */
	  guessed_result_cardinality =
	    MAX (1.0, (outer->info)->cardinality * planp->info->planner->orderby_limit_fraction);
	  planp->limit_nljoin_guessed_card =
	    MAX (1.0, MIN (limit_rows, (planp->info)->cardinality * planp->info->planner->orderby_limit_fraction));
	}
      else if (outer->plan_type == QO_PLANTYPE_SCAN)
	{
	  /* outer rows required to satisfy the LIMIT; the outer scan cannot read more rows than it has */
	  required_card = MAX (limit_val / (outer->info)->hit_prob, 1.0);
	  guessed_result_cardinality = MIN (required_card, (outer->info)->cardinality);
	  /* rows this join emits (shown as card, handed to the next join level): the query stops at the
	   * LIMIT, and when the outer is exhausted first it is what the rows read actually produce
	   * (rows read * plan_card/outer_card). */
	  outer_card = ((outer->info)->cardinality == 0) ? 1 : (outer->info)->cardinality;
	  planp->limit_nljoin_guessed_card =
	    MAX (1.0, MIN (limit_rows, guessed_result_cardinality * ((planp->info)->cardinality / outer_card)));
	}
      else if (outer->plan_type == QO_PLANTYPE_JOIN)
	{
	  guessed_result_cardinality = outer->limit_nljoin_guessed_card;
	  outer_card = ((outer->info)->cardinality == 0) ? 1 : (outer->info)->cardinality;
	  /* result = outer_guessed * (inner_card * selectivity) = outer_guessed * (plan_card/outer_card),
	   * and never more than the LIMIT since the query stops there. */
	  planp->limit_nljoin_guessed_card =
	    MAX (1.0, MIN (limit_rows, guessed_result_cardinality * ((planp->info)->cardinality / outer_card)));
	}
      else
	{
	  /* won't come here */
	  guessed_result_cardinality = (outer->info)->cardinality;
	}
      guessed_result_cardinality = MAX (1.0, guessed_result_cardinality);
    }
  else
    {
      guessed_result_cardinality = (outer->info)->cardinality;
    }

  inner_scan_card = guessed_result_cardinality;
  inner_fetch_rows = guessed_result_cardinality * MAX (1.0, inner->iscan_index_rows);

  if (planp->plan_un.join.join_type == JOIN_INNER && planp->plan_un.join.join_method == QO_JOINMETHOD_IDX_JOIN
      && qo_plan_semi_anti_join_type (inner) != PT_JOIN_NONE && inner->iscan_range_rows > 0.0)
    {
      QO_ENV *env = planp->info->env;
      QO_TERM *term;
      BITSET_ITERATOR bi;
      double hit_prob = 1.0, head_factor, tail_factor;
      int i;

      /* the key range of an idx-join inner is the join term, so every row in it matches and the scan stops on
       * the first one it reads; an outer row whose key is absent from the index reads none at all.  The share of
       * outer rows the inner matches comes from the equality join terms, as hit_prob is the share the join emits */
      for (i = bitset_iterate (&(planp->info->terms), &bi); i != -1; i = bitset_next_member (&bi))
	{
	  term = QO_ENV_TERM (env, i);
	  if (qo_is_equi_join_term (term))
	    {
	      qo_get_term_hit_prob (term, outer->info, inner->info, env, &head_factor, &tail_factor);
	      hit_prob *= head_factor;
	    }
	}

      inner_scan_card = guessed_result_cardinality * hit_prob / inner->iscan_range_rows;
      inner_fetch_rows = guessed_result_cardinality * hit_prob;
    }

  /* iscan_descent_cpu is the per-probe root-to-leaf descent (zero for non-iscan inners):
   * the inner side really descends once per outer row, so it is charged here and only here --
   * see the publishing comment in qo_iscan_cost (). */
  inner_cpu_cost =
    inner_scan_card * QO_PLAN_VARIABLE_CPU_COST_WHOLE (inner) + guessed_result_cardinality * inner->iscan_descent_cpu;

  /* inner side IO cost of nested-loop block join */
  if (qo_is_iscan (inner))
    {
      /* Repeated index probes mostly revisit pages that earlier probes already pulled into the
       * buffer pool. Mackert-Lohman approximation: the total heap pages fetched by ALL probes
       * together saturates near the inner table size while it fits in the cache, instead of
       * charging every probe its full uncached page count. This replaces the flat
       * (1 - ISCAN_IO_HIT_RATIO) discount, which under-corrected small outers (a handful of
       * probes over a hot table are all cache hits) and thereby made hash join + full scan or
       * a bad leading order beat an actually-cheap NL re-probe. */
      double N, heap_fetched, leaf_fetched;
      double heap_io, leaf_io;

      /* probes x rows matching the index conditions per probe (BEFORE non-index filters --
       * those rows' pages are fetched regardless of whether the filter later rejects them).
       * Using the filtered join cardinality here under-counted the fetches of strongly-filtered
       * joins and made orders containing them look too cheap.  A SEMI / ANTI idx-join inner fetches
       * one row per matching outer row (inner_fetch_rows above). */
      N = inner_fetch_rows;

      /* Saturate the heap side and the leaf side separately, each against its own object size:
       * the heap share (iscan_heap_io, recorded by qo_iscan_cost) against the inner table's
       * pages, and the leaf/ISS share against the probed index's total pages. Leaf pages are
       * revisited across probes just like heap pages -- the index is smaller than the heap and
       * its upper levels are already on the fixed side, so it caches at least as well; leaving
       * the leaf share unsaturated made a covering index scan (all leaf, no heap) price above
       * the equivalent heap-fetching scan and grow linearly with the index width.  A covering
       * scan carries no heap share and no phantom page (qo_iscan_cost ()), so its per-probe IO
       * is the non-covering probe's minus the heap page -- never more.  Anything a later step
       * adds to variable_io_cost (e.g. subquery IO) stays per probe by design. */
      heap_io = MIN (inner->iscan_heap_io, QO_PLAN_VARIABLE_IO_COST_WHOLE (inner));
      leaf_io = QO_PLAN_VARIABLE_IO_COST_WHOLE (inner) - heap_io;

      /* Saturate in page space, then price: heap_io/leaf_io already carry the random unit
       * price (qo_iscan_cost ()), so the saturation ceilings get the same factor. Pricing
       * only one side of a MIN would move the saturation point instead of scaling the
       * cost. */
      heap_fetched =
	qo_mackert_lohman_pages ((double) QO_NODE_TCARD (inner->plan_un.scan.node), N) * QO_COST_RANDOM_PAGE;
      leaf_fetched =
	qo_mackert_lohman_pages ((double) inner->plan_un.scan.index->cum_stats.pages, N) * QO_COST_RANDOM_PAGE;

      inner_io_cost = MIN (inner_scan_card * heap_io, heap_fetched) + MIN (inner_scan_card * leaf_io, leaf_fetched);
    }
  else
    {
      /* if inner is seq scan, it is calculated by default card. */
      /* This prevents the worst plan if the cardinality is calculated to be less than the actual value. */
      inner_io_cost = (inner_scan_card + SSCAN_DEFAULT_CARD) * QO_PLAN_VARIABLE_IO_COST_WHOLE (inner);
    }

  /* outer side CPU and IO cost of nested-loop block join: an outer scan charged for the share of its rows it reads
   * before the LIMIT (qo_scan_limit_fraction ()) keeps that cost when this join skips the ORDER BY or the GROUP BY
   * in its order, or stops at a LIMIT without them, and is read whole by any other join (CBRD-28111, CBRD-29096) */
  if (outer->plan_type == QO_PLANTYPE_SCAN && outer->limit_scan_fraction < 1.0
      && !(is_groupby_limit || qo_plan_drives_limit_only (outer)
	   || (QO_PLAN_HAS_LIMIT (planp) && qo_plan_is_orderby_skip_candidate (planp))
	   || (qo_is_index_mro_scan (outer) && qo_plan_multi_range_opt (planp))))
    {
      outer_cpu_cost = QO_PLAN_VARIABLE_CPU_COST_WHOLE (outer);
      outer_io_cost = QO_PLAN_VARIABLE_IO_COST_WHOLE (outer);
    }
  else
    {
      outer_cpu_cost = outer->variable_cpu_cost;
      outer_io_cost = outer->variable_io_cost;
    }

  /* a partitioned inner walks its partitions per outer row (CBRD-27866): each outer key its memo has not seen
   * (qo_nl_outer_key_ndv ()) probes every partition the join does not prune (qo_nl_inner_partitions ()), and the
   * scan switches to each of them. The descent above counts one partition per outer row. */
  if (inner->plan_type == QO_PLANTYPE_SCAN && inner->iscan_descent_cpu > 0.0)
    {
      int partitions = qo_nl_inner_partitions (planp, inner->plan_un.scan.node);

      if (partitions > 1)
	{
	  double key_ndv = qo_nl_outer_key_ndv (planp, inner->plan_un.scan.node, guessed_result_cardinality);

	  inner_cpu_cost += key_ndv * (double) (partitions - 1) * inner->iscan_descent_cpu
	    * (1.0 + PARTITION_SWITCH_DESCENT_RATIO);
	}
      else if (partitions == 0)
	{
	  /* pruned per outer row: each key evaluates the partition expression and switches the scan to its
	   * partition. The descent above is priced on one partition's index, a level lower than the whole
	   * table's, while the pruning and the switch cost about that level: price them as one page step so
	   * the probe costs what a probe of the unpartitioned table does. */
	  double key_ndv = qo_nl_outer_key_ndv (planp, inner->plan_un.scan.node, guessed_result_cardinality);

	  inner_cpu_cost += key_ndv * BTREE_DESCENT_PAGE_OVERHEAD * QO_CPU_WEIGHT;
	}
    }

  /* parallel execution (CBRD-27474): the chain runs in parallel when its driving scan does and returns rows
   * enough to spread over the workers (qo_plan_drives_parallel ()); then the per-row inner work is divided.
   * The driving scan itself is divided when the outer is that scan (a nested-loop or materialized outer
   * already carries its own discount). */
  divisor = qo_parallel_cost_divisor (planp);
  planp->parallel_driven = (divisor > 1.0 && qo_plan_drives_parallel (outer));
  if (planp->parallel_driven)
    {
      inner_cpu_cost /= divisor;
      inner_io_cost /= divisor;
    }

  /* a driving heap scan the executor splits among workers runs in parallel whether or not it returns rows enough
   * for the chain to gain (CBRD-28121), as the input scan of a hash join does (qo_join_input_factor ()) */
  if (divisor > 1.0 && outer->plan_type == QO_PLANTYPE_SCAN && qo_scan_runs_parallel (outer))
    {
      outer_cpu_cost /= divisor;
      outer_io_cost /= divisor;
    }

  /* CPU and IO costs which are variable according to the join plan */
  planp->variable_cpu_cost = inner_cpu_cost + outer_cpu_cost;
  planp->variable_io_cost = inner_io_cost + outer_io_cost;

#if 0
  /* The cost of subqueries is already accounted for in the inner plan.
   * Therefore, this routine is unnecessary.
   * Moreover, since it applies only to NL joins, it unfairly penalizes NL.
   * This logic be removed.
   */
  {
    QO_ENV *env;
    int i;
    QO_SUBQUERY *subq;
    PT_NODE *query;
    double temp_cpu_cost, temp_io_cost;
    double subq_cpu_cost, subq_io_cost;
    BITSET_ITERATOR iter;

    /* Compute the costs for all of the subqueries. Each of the pinned subqueries is intended to be evaluated once for
     * each row produced by this plan; the cost of each such evaluation in the fixed cost of the subquery plus one trip
     * through the result, i.e.,
     *
     * QO_PLAN_FIXED_COST(subplan) + QO_PLAN_ACCESS_COST(subplan)
     *
     * The cost info for the subplan has (probably) been kept in the XASL of the subquery, reachable from the original
     * select node (preserve_info ()).
     */

    /* When computing the cost for a WORST_PLAN, we'll get in here without a backing info node; just work around it. */
    env = inner->info ? (inner->info)->env : NULL;
    subq_cpu_cost = subq_io_cost = 0.0;	/* init */

    for (i = bitset_iterate (&(inner->subqueries), &iter); i != -1; i = bitset_next_member (&iter))
      {
	subq = env ? &env->subqueries[i] : NULL;
	query = subq ? subq->node : NULL;
	qo_plan_compute_subquery_cost (query, &temp_cpu_cost, &temp_io_cost);
	subq_cpu_cost += temp_cpu_cost;
	subq_io_cost += temp_io_cost;
      }

    /* subq cost is already included in the inner. so add it for the cardinality excluded due to ISCAN_IO_HIT_RATIO. */
    planp->variable_cpu_cost += guessed_result_cardinality * ISCAN_IO_HIT_RATIO * subq_cpu_cost;
    planp->variable_io_cost += guessed_result_cardinality * ISCAN_IO_HIT_RATIO * subq_io_cost;	/* assume IO as # blocks */
  }
#endif

  /* a sort outer and a non-scan inner are built into list files once per join */
  {
    double io = 0.0, cpu = 0.0, outer_io = 0.0, outer_cpu = 0.0;

    if (planp->plan_un.join.join_type == JOIN_CSELECT)
      {
	qo_plan_uncover_cost (outer, false, &io, &cpu);
	qo_plan_uncover_cost (inner, false, &io, &cpu);
      }
    else
      {
	qo_plan_uncover_cost (outer, false, &io, &cpu);
	qo_plan_uncover_cost (outer, true, &outer_io, &outer_cpu);
	io -= outer_io;
	cpu -= outer_cpu;
	if (inner->plan_type != QO_PLANTYPE_SCAN && inner->plan_type != QO_PLANTYPE_FOLLOW)
	  {
	    qo_plan_uncover_cost (inner, false, &io, &cpu);
	  }
      }
    planp->fixed_io_cost += io;
    planp->fixed_cpu_cost += cpu;
  }

#if TEST_DUMP_PLAN_JOIN_COST
  fprintf (stdout, "\nNested Loop Cost: \n");
  fprintf (stdout, "  -    Fixed CPU Cost: %lf\n", planp->fixed_cpu_cost);
  fprintf (stdout, "  -    Fixed I/O Cost: %lf\n", planp->fixed_io_cost);
  fprintf (stdout, "  - Variable CPU Cost: %lf\n", planp->variable_cpu_cost);
  fprintf (stdout, "  - Variable I/O Cost: %lf\n", planp->variable_io_cost);
  fprintf (stdout, "  -    Total     Cost: %lf\n",
	   planp->fixed_cpu_cost + planp->fixed_io_cost + planp->variable_cpu_cost + planp->variable_io_cost);
  if (planp->vtbl != NULL)
    {
      // qo_plan_lite_print (planp, stdout, 0);
      qo_plan_fprint (planp, stdout, 0, NULL);
      fprintf (stdout, "\n");
    }
  fprintf (stdout, "\n");
#endif /* TEST_DUMP_PLAN_JOIN_COST */
}

/*
 * qo_mjoin_cost () -
 *   return:
 *   planp(in):
 */
static void
qo_mjoin_cost (QO_PLAN * planp)
{
  QO_PLAN *inner;
  QO_PLAN *outer;
  QO_ENV *env;
  double outer_cardinality = 0.0, inner_cardinality = 0.0;

  inner = planp->plan_un.join.inner;

  /* for worst cost */
  if (inner->fixed_cpu_cost == QO_INFINITY || inner->fixed_io_cost == QO_INFINITY
      || inner->variable_cpu_cost == QO_INFINITY || inner->variable_io_cost == QO_INFINITY)
    {
      qo_worst_cost (planp);
      return;
    }

  outer = planp->plan_un.join.outer;

  /* for worst cost */
  if (outer->fixed_cpu_cost == QO_INFINITY || outer->fixed_io_cost == QO_INFINITY
      || outer->variable_cpu_cost == QO_INFINITY || outer->variable_io_cost == QO_INFINITY)
    {
      qo_worst_cost (planp);
      return;
    }

  env = outer->info->env;
  if (outer->has_sort_limit)
    {
      outer_cardinality = (double) db_get_bigint (&QO_ENV_LIMIT_VALUE (env));
    }
  else
    {
      outer_cardinality = outer->info->cardinality;
    }

  if (inner->has_sort_limit)
    {
      inner_cardinality = (double) db_get_bigint (&QO_ENV_LIMIT_VALUE (env));
    }
  else
    {
      inner_cardinality = inner->info->cardinality;
    }

  /* CPU and IO costs which are fixed against join */
  planp->fixed_cpu_cost = outer->fixed_cpu_cost + inner->fixed_cpu_cost;
  planp->fixed_io_cost = outer->fixed_io_cost + inner->fixed_io_cost;
  /* CPU and IO costs which are variable according to the join plan */
  planp->variable_cpu_cost = QO_PLAN_VARIABLE_CPU_COST_WHOLE (outer) + QO_PLAN_VARIABLE_CPU_COST_WHOLE (inner);
  planp->variable_cpu_cost += (outer_cardinality + inner_cardinality) * QO_CPU_WEIGHT * MJ_CPU_OVERHEAD_FACTOR;
  /* merge cost */
  planp->variable_io_cost = QO_PLAN_VARIABLE_IO_COST_WHOLE (outer) + QO_PLAN_VARIABLE_IO_COST_WHOLE (inner);
  qo_plan_uncover_cost (outer, false, &planp->variable_io_cost, &planp->variable_cpu_cost);
  qo_plan_uncover_cost (inner, false, &planp->variable_io_cost, &planp->variable_cpu_cost);

  /* an input re-sorted although qo_sort_cost () charged nothing for it */
  if (planp->plan_un.join.outer_sort_uncharged)
    {
      planp->fixed_io_cost += qo_mjoin_input_sort_io_cost (outer);
    }
  if (planp->plan_un.join.inner_sort_uncharged)
    {
      planp->fixed_io_cost += qo_mjoin_input_sort_io_cost (inner);
    }

#if TEST_DUMP_PLAN_JOIN_COST
  fprintf (stdout, "\nSort Merge Cost: \n");
  fprintf (stdout, "  -    Fixed CPU Cost: %lf\n", planp->fixed_cpu_cost);
  fprintf (stdout, "  -    Fixed I/O Cost: %lf\n", planp->fixed_io_cost);
  fprintf (stdout, "  - Variable CPU Cost: %lf\n", planp->variable_cpu_cost);
  fprintf (stdout, "  - Variable I/O Cost: %lf\n", planp->variable_io_cost);
  fprintf (stdout, "  -    Total     Cost: %lf\n",
	   planp->fixed_cpu_cost + planp->fixed_io_cost + planp->variable_cpu_cost + planp->variable_io_cost);
  if (planp->vtbl != NULL)
    {
      // qo_plan_lite_print (planp, stdout, 0);
      qo_plan_fprint (planp, stdout, 0, NULL);
      fprintf (stdout, "\n");
    }
  fprintf (stdout, "\n");
#endif /* TEST_DUMP_PLAN_JOIN_COST */
}

/*
 * qo_hjoin_cost () -
 *   return:
 *   planp(in):
 */
static void
qo_hjoin_cost (QO_PLAN * plan_p)
{
  QO_PLAN *inner_plan_p, *outer_plan_p;
  double inner_cardinality, outer_cardinality;
  double inner_pages, outer_pages;
  double inner_build_cpu_cost, outer_build_cpu_cost;
  double inner_build_io_cost, outer_build_io_cost;
  double divisor, outer_factor, inner_factor;
  bool spills, inner_build_parallel, outer_build_parallel;

  inner_plan_p = plan_p->plan_un.join.inner;

  /* for worst cost */
  if ((inner_plan_p->fixed_cpu_cost == QO_INFINITY) || (inner_plan_p->fixed_io_cost == QO_INFINITY)
      || (inner_plan_p->variable_cpu_cost == QO_INFINITY) || (inner_plan_p->variable_io_cost == QO_INFINITY))
    {
      qo_worst_cost (plan_p);
      return;
    }

  outer_plan_p = plan_p->plan_un.join.outer;

  /* for worst cost */
  if ((outer_plan_p->fixed_cpu_cost == QO_INFINITY) || (outer_plan_p->fixed_io_cost == QO_INFINITY)
      || (outer_plan_p->variable_cpu_cost == QO_INFINITY) || (outer_plan_p->variable_io_cost == QO_INFINITY))
    {
      qo_worst_cost (plan_p);
      return;
    }

  inner_cardinality = inner_plan_p->info->cardinality;
  outer_cardinality = outer_plan_p->info->cardinality;

  inner_pages = inner_cardinality * (double) inner_plan_p->info->projected_size / (double) IO_PAGESIZE;
  outer_pages = outer_cardinality * (double) outer_plan_p->info->projected_size / (double) IO_PAGESIZE;
  inner_pages = MAX (1.0, inner_pages);
  outer_pages = MAX (1.0, outer_pages);

  /**
   * STEP 1: Sum up the fixed and variable costs from both the outer and inner.
   */
  plan_p->fixed_cpu_cost = outer_plan_p->fixed_cpu_cost + inner_plan_p->fixed_cpu_cost;
  plan_p->fixed_io_cost = outer_plan_p->fixed_io_cost + inner_plan_p->fixed_io_cost;

  /* parallel execution (CBRD-27474): each input is charged at its parallel cost
   * (qo_join_input_factor ()), and the build/probe work below is divided where the executor
   * runs it in parallel (qo_hjoin_side_runs_parallel ()) */
  divisor = qo_parallel_cost_divisor (plan_p);
  outer_factor = qo_join_input_factor (outer_plan_p, divisor);
  inner_factor = qo_join_input_factor (inner_plan_p, divisor);

  plan_p->variable_cpu_cost = QO_PLAN_VARIABLE_CPU_COST_WHOLE (outer_plan_p) * outer_factor
    + QO_PLAN_VARIABLE_CPU_COST_WHOLE (inner_plan_p) * inner_factor;
  plan_p->variable_io_cost = QO_PLAN_VARIABLE_IO_COST_WHOLE (outer_plan_p) * outer_factor
    + QO_PLAN_VARIABLE_IO_COST_WHOLE (inner_plan_p) * inner_factor;
  {
    double outer_io = 0.0, outer_cpu = 0.0, inner_io = 0.0, inner_cpu = 0.0;

    qo_plan_uncover_cost (outer_plan_p, false, &outer_io, &outer_cpu);
    qo_plan_uncover_cost (inner_plan_p, false, &inner_io, &inner_cpu);
    plan_p->variable_cpu_cost += outer_cpu * outer_factor + inner_cpu * inner_factor;
    plan_p->variable_io_cost += outer_io * outer_factor + inner_io * inner_factor;
  }

  /**
   * STEP 2: Calculate the cost when inner is used as build input.
   */
  inner_build_cpu_cost = (inner_cardinality * QO_CPU_WEIGHT * HJ_BUILD_CPU_OVERHEAD_FACTOR);
  inner_build_cpu_cost += (outer_cardinality * QO_CPU_WEIGHT * HJ_PROBE_CPU_OVERHEAD_FACTOR);
  inner_build_cpu_cost += HJ_MEM_ALLOC_CONSTANT;
  inner_build_io_cost = inner_pages * QO_COST_SEQ_PAGE;	/* build input is read in order */

  /**
   * STEP 3: Calculate the cost when outer is used as build input.
   */
  outer_build_cpu_cost = (inner_cardinality * QO_CPU_WEIGHT * HJ_PROBE_CPU_OVERHEAD_FACTOR);
  outer_build_cpu_cost += (outer_cardinality * QO_CPU_WEIGHT * HJ_BUILD_CPU_OVERHEAD_FACTOR);
  outer_build_cpu_cost += HJ_MEM_ALLOC_CONSTANT;
  outer_build_io_cost = outer_pages * QO_COST_SEQ_PAGE;

  /* Partitioned hash join, costed as the join that wrote both inputs to list files ran it, so that
   * the plans it chose stay: the join
   * partitions once the hash entries of the build input exceed mem_limit * PARTITION_FILL_FACTOR
   * (one decision for the join, made before the build side of an inner join is chosen). Both inputs are then read, hashed and
   * written once into partition files and each partition is read back once, in order. The
   * partition files are temporary list pages read through the page buffer, so only the pages
   * the buffer cannot hold reach the disk: twice (write and read back) the part of both inputs
   * above QO_EFFECTIVE_CACHE_PAGES, the cache the nested-loop probes also assume. Within a
   * partition the method (in-memory or hybrid) is chosen again; a hybrid partition's
   * fetches by position stay in its own, buffer-resident file and are not charged. */
  {
    UINT64 mem_limit = prm_get_bigint_value (PRM_ID_MAX_HASH_LIST_SCAN_SIZE);

    /* Per-entry size of that join: ~2 open-addressing slots (load factor) + one entry + a tuple
     * position. */
    UINT64 per_entry_size = 2 * sizeof (MHT_HLS_SLOT) + sizeof (MHT_HLS_ENTRY) + HJ_HASH_ENTRY_POS_SIZE;

    double build_cardinality;

    /* the side the partitions are sized by: the build side the join type fixes
     * (the inner of a LEFT OUTER, SEMI or ANTI join, the outer of a RIGHT OUTER join), else the smaller */
    if (plan_p->plan_un.join.join_type == JOIN_LEFT
	|| (plan_p->plan_un.join.join_type == JOIN_INNER && qo_plan_semi_anti_join_type (inner_plan_p) != PT_JOIN_NONE))
      {
	build_cardinality = inner_cardinality;
      }
    else if (plan_p->plan_un.join.join_type == JOIN_RIGHT)
      {
	build_cardinality = outer_cardinality;
      }
    else
      {
	build_cardinality = MIN (inner_cardinality, outer_cardinality);
      }

    spills = mem_limit > 0 && (build_cardinality * per_entry_size) > mem_limit * HJ_PARTITION_FILL_FACTOR;
    if (spills)
      {
	double split_cpu = (inner_cardinality + outer_cardinality) * QO_CPU_WEIGHT * HJ_SPLIT_CPU_OVERHEAD_FACTOR;
	double split_io = 2.0 * MAX (0.0, inner_pages + outer_pages - QO_EFFECTIVE_CACHE_PAGES) * QO_COST_SEQ_PAGE;

	inner_build_cpu_cost += split_cpu;
	inner_build_io_cost += split_io;
	outer_build_cpu_cost += split_cpu;
	outer_build_io_cost += split_io;
      }
  }

  /* parallel build/probe: whether the executor goes parallel follows its two paths
   * (qo_hjoin_side_runs_parallel ()); how much is gained is approximated, like the rest of the
   * parallel discount, by dividing the whole build/probe work -- an in-memory join actually
   * runs only the probe in parallel, its build being bounded by the in-memory limit */
  inner_build_parallel = qo_hjoin_side_runs_parallel (plan_p, divisor, spills, inner_pages, outer_pages);
  if (inner_build_parallel)
    {
      inner_build_cpu_cost /= divisor;
      inner_build_io_cost /= divisor;
    }

  outer_build_parallel = qo_hjoin_side_runs_parallel (plan_p, divisor, spills, outer_pages, inner_pages);
  if (outer_build_parallel)
    {
      outer_build_cpu_cost /= divisor;
      outer_build_io_cost /= divisor;
    }

  /**
   * STEP 4: Choose the lowest cost.
   */
  switch (plan_p->plan_un.join.join_type)
    {
    case JOIN_LEFT:
      plan_p->variable_cpu_cost += inner_build_cpu_cost;
      plan_p->variable_io_cost += inner_build_io_cost;
      plan_p->parallel_driven = inner_build_parallel;
      break;

    case JOIN_RIGHT:
      plan_p->variable_cpu_cost += outer_build_cpu_cost;
      plan_p->variable_io_cost += outer_build_io_cost;
      plan_p->parallel_driven = outer_build_parallel;
      break;

    case JOIN_INNER:
      if (qo_plan_semi_anti_join_type (inner_plan_p) != PT_JOIN_NONE)
	{
	  /* semi/anti always builds the inner side */
	  plan_p->variable_cpu_cost += inner_build_cpu_cost;
	  plan_p->variable_io_cost += inner_build_io_cost;
	  plan_p->parallel_driven = inner_build_parallel;
	}
      else if ((inner_build_cpu_cost + inner_build_io_cost) <= (outer_build_cpu_cost + outer_build_io_cost))
	{
	  plan_p->variable_cpu_cost += inner_build_cpu_cost;
	  plan_p->variable_io_cost += inner_build_io_cost;
	  plan_p->parallel_driven = inner_build_parallel;
	}
      else
	{
	  plan_p->variable_cpu_cost += outer_build_cpu_cost;
	  plan_p->variable_io_cost += outer_build_io_cost;
	  plan_p->parallel_driven = outer_build_parallel;
	}
      break;

    default:
      qo_worst_cost (plan_p);
      assert (false);
    }

#if TEST_DUMP_PLAN_JOIN_COST
  fprintf (stdout, "\nHash Join Cost: \n");
  fprintf (stdout, "  -    Fixed CPU Cost: %lf\n", plan_p->fixed_cpu_cost);
  fprintf (stdout, "  -    Fixed I/O Cost: %lf\n", plan_p->fixed_io_cost);
  fprintf (stdout, "  - Variable CPU Cost: %lf\n", plan_p->variable_cpu_cost);
  fprintf (stdout, "  - Variable I/O Cost: %lf\n", plan_p->variable_io_cost);
  fprintf (stdout, "  -    Total     Cost: %lf\n",
	   plan_p->fixed_cpu_cost + plan_p->fixed_io_cost + plan_p->variable_cpu_cost + plan_p->variable_io_cost);
  if (plan_p->vtbl != NULL)
    {
      // qo_plan_lite_print (plan_p, stdout, 0);
      qo_plan_fprint (plan_p, stdout, 0, NULL);
      fprintf (stdout, "\n");
    }
  fprintf (stdout, "\n");
#endif /* TEST_DUMP_PLAN_JOIN_COST */
}

/*
 * qo_hjoin_fprint () -
 *   return:
 *   plan(in):
 *   f(in):
 *   howfar(in):
 */
static void
qo_hjoin_fprint (QO_PLAN * plan, FILE * f, int howfar)
{
  switch (plan->plan_un.join.join_type)
    {
    case JOIN_INNER:
      {
	PT_JOIN_TYPE semi_anti = qo_plan_semi_anti_join_type (plan->plan_un.join.inner);
	if (semi_anti == PT_JOIN_SEMI)
	  {
	    fputs (" (semi join)", f);
	    break;
	  }
	if (semi_anti == PT_JOIN_ANTI)
	  {
	    fputs (" (anti join)", f);
	    break;
	  }
      }
      fputs (" (inner join)", f);
      break;

    case JOIN_LEFT:
      fputs (" (left outer join)", f);
      break;

    case JOIN_RIGHT:
      fputs (" (right outer join)", f);
      break;

    case JOIN_OUTER:
      /* Unsupported. */
      assert (false);
      fputs (" (full outer join)", f);
      break;

    case JOIN_CSELECT:
      /* Unsupported. */
      assert (false);
      fputs (" (cselect join)", f);
      break;

    case NO_JOIN:
    default:
      /* Impossible. */
      assert (false);
      fputs (" (unknown join type)", f);
      break;
    }

  if (!bitset_is_empty (&(plan->plan_un.join.join_terms)))
    {
      fprintf (f, "\n" INDENTED_TITLE_FMT, (int) howfar, ' ', "edge:");
      qo_termset_fprint ((plan->info)->env, &(plan->plan_un.join.join_terms), f);
    }

  qo_plan_fprint_internal (plan->plan_un.join.outer, f, howfar, "outer: ",
			   qo_plan_child_parallel_mark (plan, plan->plan_un.join.outer));
  qo_plan_fprint_internal (plan->plan_un.join.inner, f, howfar, "inner: ",
			   qo_plan_child_parallel_mark (plan, plan->plan_un.join.inner));
  qo_plan_print_outer_join_terms (plan, f, howfar);
}

/*
 * qo_follow_new () -
 *   return:
 *   info(in):
 *   head_plan(in):
 *   path_term(in):
 *   sarged_terms(in):
 *   pinned_subqueries(in):
 */
static QO_PLAN *
qo_follow_new (QO_INFO * info, QO_PLAN * head_plan, QO_TERM * path_term, BITSET * sarged_terms,
	       BITSET * pinned_subqueries)
{
  QO_PLAN *plan;

  plan = qo_plan_malloc (info->env);
  if (plan == NULL)
    {
      return NULL;
    }

  QO_ASSERT (info->env, head_plan != NULL);

  plan->info = info;
  plan->refcount = 0;
  plan->top_rooted = false;
  plan->well_rooted = head_plan->well_rooted;
  plan->iscan_sort_list = NULL;
  plan->analytic_eval_list = NULL;
  plan->plan_type = QO_PLANTYPE_FOLLOW;
  plan->vtbl = &qo_follow_plan_vtbl;
  plan->order = QO_UNORDERED;

  plan->plan_un.follow.head = qo_plan_add_ref (head_plan);
  plan->plan_un.follow.path = path_term;

  plan->multi_range_opt_use = PLAN_MULTI_RANGE_OPT_NO;
  plan->need_final_sort = head_plan->need_final_sort;

  bitset_assign (&(plan->sarged_terms), sarged_terms);
  bitset_remove (&(plan->sarged_terms), QO_TERM_IDX (path_term));

  bitset_assign (&(plan->subqueries), pinned_subqueries);

  bitset_union (&(plan->sarged_terms), &(QO_NODE_SARGS (QO_TERM_TAIL (path_term))));
  bitset_union (&(plan->subqueries), &(QO_NODE_SUBQUERIES (QO_TERM_TAIL (path_term))));

  qo_plan_compute_cost (plan);

  plan = qo_top_plan_new (plan);

  return plan;
}

/*
 * qo_follow_walk () -
 *   return:
 *   plan(in):
 *   child_fn(in):
 *   child_data(in):
 *   parent_fn(in):
 *   parent_data(in):
 */
static void
qo_follow_walk (QO_PLAN * plan, void (*child_fn) (QO_PLAN *, void *), void *child_data,
		void (*parent_fn) (QO_PLAN *, void *), void *parent_data)
{
  if (child_fn)
    {
      (*child_fn) (plan->plan_un.follow.head, child_data);
    }
  if (parent_fn)
    {
      (*parent_fn) (plan, parent_data);
    }
}

/*
 * qo_follow_fprint () -
 *   return:
 *   plan(in):
 *   f(in):
 *   howfar(in):
 */
static void
qo_follow_fprint (QO_PLAN * plan, FILE * f, int howfar)
{
  fprintf (f, "\n" INDENTED_TITLE_FMT, (int) howfar, ' ', "edge:");
  qo_term_fprint (plan->plan_un.follow.path, f);
  qo_plan_fprint (plan->plan_un.follow.head, f, howfar, "head: ");
}

/*
 * qo_follow_info () -
 *   return:
 *   plan(in):
 *   f(in):
 *   howfar(in):
 */
static void
qo_follow_info (QO_PLAN * plan, FILE * f, int howfar)
{
  char buf[257] = { '\0', };
  fprintf (f, "\n%*c%s(%s)", (int) howfar, ' ', (plan->vtbl)->info_string,
	   qo_term_string (plan->plan_un.follow.path, buf));
  qo_plan_lite_print (plan->plan_un.follow.head, f, howfar + INDENT_INCR);
}

/*
 * qo_follow_cost () -
 *   return:
 *   planp(in):
 */
static void
qo_follow_cost (QO_PLAN * planp)
{
  QO_PLAN *head;
  QO_NODE *tail;
  double cardinality, target_pages, fetch_ios;

  head = planp->plan_un.follow.head;

  /* for worst cost */
  if (head->fixed_cpu_cost == QO_INFINITY || head->fixed_io_cost == QO_INFINITY
      || head->variable_cpu_cost == QO_INFINITY || head->variable_io_cost == QO_INFINITY)
    {
      qo_worst_cost (planp);
      return;
    }

  cardinality = (planp->info)->cardinality;
  tail = QO_TERM_TAIL (planp->plan_un.follow.path);
  target_pages = (double) QO_NODE_TCARD (tail);

  if (cardinality < target_pages)
    {
      /* If we expect to fetch fewer objects than there are pages in the target class, just assume that each fetch will
       * touch a new page.
       */
      fetch_ios = cardinality;
    }
  else if (QO_EFFECTIVE_CACHE_PAGES >= target_pages)
    {
      /* We have more pointers to follow than pages in the target, but fewer target pages than buffer pages.  Assume
       * that the page buffering will limit the number of of page fetches to the number of target pages.
       */
      fetch_ios = target_pages;
    }
  else
    {
      fetch_ios = cardinality * (1.0 - QO_EFFECTIVE_CACHE_PAGES / target_pages);
    }

  planp->fixed_cpu_cost = head->fixed_cpu_cost;
  planp->fixed_io_cost = head->fixed_io_cost;
  planp->variable_cpu_cost = QO_PLAN_VARIABLE_CPU_COST_WHOLE (head) + (cardinality * (double) QO_CPU_WEIGHT);
  /* following an OID to its object is a random page read */
  planp->variable_io_cost = QO_PLAN_VARIABLE_IO_COST_WHOLE (head) + fetch_ios * QO_COST_RANDOM_PAGE;

#if TEST_DUMP_PLAN_FOLLOW_COST
  fprintf (stdout, "\nFollow Cost: \n");
  fprintf (stdout, "  -    Fixed CPU Cost: %lf\n", planp->fixed_cpu_cost);
  fprintf (stdout, "  -    Fixed I/O Cost: %lf\n", planp->fixed_io_cost);
  fprintf (stdout, "  - Variable CPU Cost: %lf\n", planp->variable_cpu_cost);
  fprintf (stdout, "  - Variable I/O Cost: %lf\n", planp->variable_io_cost);
  fprintf (stdout, "  -    Total     Cost: %lf\n",
	   planp->fixed_cpu_cost + planp->fixed_io_cost + planp->variable_cpu_cost + planp->variable_io_cost);
  if (planp->vtbl != NULL)
    {
      qo_plan_lite_print (planp, stdout, 0);
      fprintf (stdout, "\n");
    }
  fprintf (stdout, "\n");
#endif /* TEST_DUMP_PLAN_FOLLOW_COST */
}


/*
 * qo_cp_new () -
 *   return:
 *   info(in):
 *   outer(in):
 *   inner(in):
 *   sarged_terms(in):
 *   pinned_subqueries(in):
 */
static QO_PLAN *
qo_cp_new (QO_INFO * info, QO_PLAN * outer, QO_PLAN * inner, BITSET * sarged_terms, BITSET * pinned_subqueries)
{
  QO_PLAN *plan;
  BITSET empty_terms;

  bitset_init (&empty_terms, info->env);

  plan = qo_join_new (info, JOIN_INNER /* default */ ,
		      QO_JOINMETHOD_NL_JOIN, outer, inner, &empty_terms /* join_terms */ ,
		      &empty_terms /* duj_terms */ ,
		      &empty_terms /* afj_terms */ ,
		      sarged_terms, pinned_subqueries, &empty_terms /* hash_terms */ );

  bitset_delset (&empty_terms);

  return plan;
}


/*
 * qo_worst_new () -
 *   return:
 *   env(in):
 */
static QO_PLAN *
qo_worst_new (QO_ENV * env)
{
  QO_PLAN *plan;

  plan = qo_plan_malloc (env);
  if (plan == NULL)
    {
      return NULL;
    }

  plan->info = NULL;
  plan->refcount = 0;
  plan->top_rooted = true;
  plan->well_rooted = false;
  plan->iscan_sort_list = NULL;
  plan->analytic_eval_list = NULL;
  plan->order = QO_UNORDERED;
  plan->plan_type = QO_PLANTYPE_WORST;
  plan->vtbl = &qo_worst_plan_vtbl;

  plan->multi_range_opt_use = PLAN_MULTI_RANGE_OPT_NO;

  qo_plan_compute_cost (plan);

  return plan;
}

/*
 * qo_worst_fprint () -
 *   return:
 *   plan(in):
 *   f(in):
 *   howfar(in):
 */
static void
qo_worst_fprint (QO_PLAN * plan, FILE * f, int howfar)
{
}

/*
 * qo_worst_info () -
 *   return:
 *   plan(in):
 *   f(in):
 *   howfar(in):
 */
static void
qo_worst_info (QO_PLAN * plan, FILE * f, int howfar)
{
  fprintf (f, "\n%*c%s", (int) howfar, ' ', (plan->vtbl)->info_string);
}

/*
 * qo_worst_cost () -
 *   return:
 *   planp(in):
 */
static void
qo_worst_cost (QO_PLAN * planp)
{
  planp->fixed_cpu_cost = QO_INFINITY;
  planp->fixed_io_cost = QO_INFINITY;
  planp->variable_cpu_cost = QO_INFINITY;
  planp->variable_io_cost = QO_INFINITY;
  planp->use_iscan_descending = false;
}


/*
 * qo_zero_cost () -
 *   return:
 *   planp(in):
 */
static void
qo_zero_cost (QO_PLAN * planp)
{
  planp->fixed_cpu_cost = 0.0;
  planp->fixed_io_cost = 0.0;
  planp->variable_cpu_cost = 0.0;
  planp->variable_io_cost = 0.0;
}


/*
 * qo_plan_order_by () -
 *   return:
 *   plan(in):
 *   order(in):
 */
static QO_PLAN *
qo_plan_order_by (QO_PLAN * plan, QO_EQCLASS * order)
{
  if (plan == NULL || order == QO_UNORDERED || plan->order == order)
    {
      return plan;
    }
  else if (BITSET_MEMBER ((plan->info)->eqclasses, QO_EQCLASS_IDX (order)))
    {
      return qo_sort_new (plan, order, SORT_TEMP);
    }
  else
    {
      return (QO_PLAN *) NULL;
    }
}

/*
 * qo_plan_cmp_prefer_covering_index () - TODO
 *   return: one of {PLAN_COMP_UNK, PLAN_COMP_LT, PLAN_COMP_GT}
 *   scan_plan_p(in):
 *   sort_plan_p(in):
 */
static QO_PLAN_COMPARE_RESULT
qo_plan_cmp_prefer_covering_index (QO_PLAN * scan_plan_p, QO_PLAN * sort_plan_p)
{
  QO_PLAN *sort_subplan_p;

  assert (scan_plan_p->plan_type == QO_PLANTYPE_SCAN);
  assert (sort_plan_p->plan_type == QO_PLANTYPE_SORT);

  sort_subplan_p = sort_plan_p->plan_un.sort.subplan;

  if (!qo_is_interesting_order_scan (scan_plan_p) || !qo_is_interesting_order_scan (sort_subplan_p))
    {
      return PLAN_COMP_UNK;
    }

  if (qo_is_index_iss_scan (scan_plan_p) || qo_is_index_loose_scan (scan_plan_p))
    {
      return PLAN_COMP_UNK;
    }

  if (qo_is_index_iss_scan (sort_subplan_p) || qo_is_index_loose_scan (sort_subplan_p))
    {
      return PLAN_COMP_UNK;
    }

  if (qo_is_index_covering_scan (sort_subplan_p))
    {
      /* if the sort plan contains a index plan with segment covering, prefer it */
      if (qo_is_index_covering_scan (scan_plan_p))
	{
	  if (scan_plan_p->plan_un.scan.index->head == sort_subplan_p->plan_un.scan.index->head)
	    {
	      return PLAN_COMP_LT;
	    }
	}
      else
	{
	  if (!bitset_is_empty (&(sort_subplan_p->plan_un.scan.terms)))
	    {
	      /* prefer covering index scan with key-range */
	      return PLAN_COMP_GT;
	    }
	}
    }

  return PLAN_COMP_UNK;
}

/*
 * qo_plan_top_scan () - the scan plan under the top-level sort plans of a single class plan
 *   return: the scan plan, or NULL if the plan is not a top-level plan over a scan
 *   plan(in):
 */
static QO_PLAN *
qo_plan_top_scan (QO_PLAN * plan)
{
  if (plan == NULL || !plan->top_rooted)
    {
      return NULL;
    }

  while (plan->plan_type == QO_PLANTYPE_SORT && plan->plan_un.sort.sort_type != SORT_TEMP)
    {
      plan = plan->plan_un.sort.subplan;
    }

  return (plan->plan_type == QO_PLANTYPE_SCAN) ? plan : NULL;
}

/*
 * qo_analytic_sort_cost () - the cost of the analytic sort that a sequential scan leaves to the analytic evaluation
 *			      and that a QO_SCANMETHOD_INDEX_ANALYTIC_SCAN plan saves
 *   return: cost of sorting the rows of the scan
 *   plan(in): the scan plan
 *
 * Note: It is what qo_sort_cost () adds for a top-level (unordered) ORDER BY sort plan over the scan, so the analytic
 *   sort skip is weighed the same way as the ORDER BY skip.
 */
static double
qo_analytic_sort_cost (QO_PLAN * plan)
{
  double objects, pages;

  objects = (plan->info)->cardinality;
  pages = objects * (double) (plan->info)->projected_size / (double) IO_PAGESIZE;
  if (pages < 1.0)
    {
      pages = 1.0;
    }

  return TEMP_SETUP_COST + objects * (double) QO_CPU_WEIGHT + pages * QO_COST_SEQ_PAGE;
}

/*
 * qo_plan_cmp () -
 *   return: one of {PLAN_COMP_UNK, PLAN_COMP_LT, PLAN_COMP_EQ, PLAN_COMP_GT}
 *   a(in):
 *   b(in):
 */
static QO_PLAN_COMPARE_RESULT
qo_plan_cmp (QO_PLAN * a, QO_PLAN * b)
{
#if 1				/* TODO - do not delete me */
#define QO_PLAN_CMP_CHECK_COST(a, b)
#else
#define QO_PLAN_CMP_CHECK_COST(a, b) assert ((a) < ((b)*10));
#endif

#ifdef OLD_CODE
  if (QO_PLAN_FIXED_COST (a) <= QO_PLAN_FIXED_COST (b))
    {
      return QO_PLAN_ACCESS_COST (a) <= QO_PLAN_ACCESS_COST (b) ? a : b;
    }
  else
    {
      return QO_PLAN_ACCESS_COST (b) <= QO_PLAN_ACCESS_COST (a) ? b : a;
    }
#else /* OLD_CODE */
  double af, aa, bf, ba, ta, tb;
  QO_NODE *a_node, *b_node;
  QO_PLAN_COMPARE_RESULT temp_res;

  af = a->fixed_cpu_cost + a->fixed_io_cost;
  aa = a->variable_cpu_cost + a->variable_io_cost;
  bf = b->fixed_cpu_cost + b->fixed_io_cost;
  ba = b->variable_cpu_cost + b->variable_io_cost;

  /* Check if RBO is needed */
  ta = af + aa;
  tb = bf + ba;

  /* CBRD-27469: a sequential scan leaves the analytic sort to the analytic evaluation, which the analytic index scan
   * skips; add that sort to the sequential scan before comparing the two. */
  {
    QO_PLAN *a_scan = qo_plan_top_scan (a);
    QO_PLAN *b_scan = qo_plan_top_scan (b);

    if (a_scan != NULL && b_scan != NULL)
      {
	if (qo_is_iscan_from_analytic (a_scan) && qo_is_seq_scan (b_scan))
	  {
	    tb += qo_analytic_sort_cost (b_scan);
	  }
	else if (qo_is_iscan_from_analytic (b_scan) && qo_is_seq_scan (a_scan))
	  {
	    ta += qo_analytic_sort_cost (a_scan);
	  }
      }
  }

  if ((ta + RBO_CHECK_COST <= tb) && (ta * RBO_CHECK_RATIO <= tb))
    {
      return PLAN_COMP_LT;
    }
  else if ((ta > tb + RBO_CHECK_COST) && (ta > tb * RBO_CHECK_RATIO))
    {
      return PLAN_COMP_GT;
    }

  if (qo_is_sort_limit (a))
    {
      if (qo_is_sort_limit (b))
	{
	  /* compare subplans */
	  a = a->plan_un.sort.subplan;
	  b = b->plan_un.sort.subplan;
	}
      else if (a->plan_un.sort.subplan == b)
	{
	  /* a is a SORT-LIMIT plan over b */
	  QO_PLAN_CMP_CHECK_COST (af + aa, bf + ba);
	  return PLAN_COMP_LT;
	}
    }
  else if (qo_is_sort_limit (b) && a == b->plan_un.sort.subplan)
    {
      QO_PLAN_CMP_CHECK_COST (bf + ba, af + aa);
      return PLAN_COMP_GT;
    }

  /* skip out top-level sort plan */
  if (a->top_rooted && b->top_rooted)
    {
      /* skip out the same sort plan */
      while (a->plan_type == QO_PLANTYPE_SORT && b->plan_type == QO_PLANTYPE_SORT
	     && a->plan_un.sort.sort_type == b->plan_un.sort.sort_type)
	{
	  a = a->plan_un.sort.subplan;
	  b = b->plan_un.sort.subplan;
	}
    }
  else
    {
      if (a->top_rooted)
	{
	  while (a->plan_type == QO_PLANTYPE_SORT)
	    {
	      if (a->plan_un.sort.sort_type == SORT_TEMP)
		{
		  break;	/* is not top-level plan */
		}
	      a = a->plan_un.sort.subplan;
	    }
	}
      if (b->top_rooted)
	{
	  while (b->plan_type == QO_PLANTYPE_SORT)
	    {
	      if (b->plan_un.sort.sort_type == SORT_TEMP)
		{
		  break;	/* is top-level plan */
		}
	      b = b->plan_un.sort.subplan;
	    }
	}
    }

  if (a == b)
    {
      QO_PLAN_CMP_CHECK_COST (af + aa, bf + ba);
      QO_PLAN_CMP_CHECK_COST (bf + ba, af + aa);
      return PLAN_COMP_EQ;
    }

  /* check for superset of index */
  if (a->plan_type == QO_PLANTYPE_JOIN && QO_IS_NL_JOIN (a) && qo_is_iscan (a->plan_un.join.inner) &&
      b->plan_type == QO_PLANTYPE_JOIN && QO_IS_NL_JOIN (b) && qo_is_iscan (b->plan_un.join.inner))
    {
      temp_res = qo_plan_iscan_terms_cmp (a->plan_un.join.inner, b->plan_un.join.inner);
      if (temp_res == PLAN_COMP_LT)
	{
	  QO_PLAN_CMP_CHECK_COST (af + aa, bf + ba);
	  return PLAN_COMP_LT;
	}
      else if (temp_res == PLAN_COMP_GT)
	{
	  QO_PLAN_CMP_CHECK_COST (bf + ba, af + aa);
	  return PLAN_COMP_GT;
	}
    }

  if ((a->plan_type != QO_PLANTYPE_SCAN && a->plan_type != QO_PLANTYPE_SORT)
      || (b->plan_type != QO_PLANTYPE_SCAN && b->plan_type != QO_PLANTYPE_SORT))
    {
      /* there may be joins with multi range optimizations */
      temp_res = qo_multi_range_opt_plans_cmp (a, b);
      if (temp_res == PLAN_COMP_LT)
	{
	  QO_PLAN_CMP_CHECK_COST (af + aa, bf + ba);
	  return PLAN_COMP_LT;
	}
      else if (temp_res == PLAN_COMP_GT)
	{
	  QO_PLAN_CMP_CHECK_COST (bf + ba, af + aa);
	  return PLAN_COMP_GT;
	}
    }

  /* a order by skip plan is always preferred to a sort plan */
  if (a->plan_type == QO_PLANTYPE_SCAN && b->plan_type == QO_PLANTYPE_SORT)
    {
      /* prefer scan if it is multi range opt */
      if (qo_is_index_mro_scan (a))
	{
	  QO_PLAN_CMP_CHECK_COST (af + aa, bf + ba);
	  return PLAN_COMP_LT;
	}

      temp_res = qo_plan_cmp_prefer_covering_index (a, b);
      if (temp_res == PLAN_COMP_LT)
	{
	  QO_PLAN_CMP_CHECK_COST (af + aa, bf + ba);
	  return PLAN_COMP_LT;
	}
      else if (temp_res == PLAN_COMP_GT)
	{
	  QO_PLAN_CMP_CHECK_COST (bf + ba, af + aa);
	  return PLAN_COMP_GT;
	}

      if (a->plan_un.scan.index && a->plan_un.scan.index->head->groupby_skip)
	{
	  QO_PLAN_CMP_CHECK_COST (af + aa, bf + ba);
	  return PLAN_COMP_LT;
	}
      if (a->plan_un.scan.index && a->plan_un.scan.index->head->orderby_skip)
	{
	  QO_PLAN_CMP_CHECK_COST (af + aa, bf + ba);
	  return PLAN_COMP_LT;
	}

      if (qo_plan_is_orderby_skip_candidate (b->plan_un.sort.subplan))
	{
	  QO_PLAN_CMP_CHECK_COST (bf + ba, af + aa);
	  return PLAN_COMP_GT;
	}
    }

  if (b->plan_type == QO_PLANTYPE_SCAN && a->plan_type == QO_PLANTYPE_SORT)
    {
      /* prefer scan if it is multi range opt */
      if (qo_is_index_mro_scan (b))
	{
	  QO_PLAN_CMP_CHECK_COST (bf + ba, af + aa);
	  return PLAN_COMP_GT;
	}

      temp_res = qo_plan_cmp_prefer_covering_index (b, a);

      /* Since we swapped its position, we have to negate the comp result */
      if (temp_res == PLAN_COMP_LT)
	{
	  QO_PLAN_CMP_CHECK_COST (bf + ba, af + aa);
	  return PLAN_COMP_GT;
	}
      else if (temp_res == PLAN_COMP_GT)
	{
	  QO_PLAN_CMP_CHECK_COST (af + aa, bf + ba);
	  return PLAN_COMP_LT;
	}

      if (!qo_is_index_iss_scan (b) && !qo_is_index_loose_scan (b))
	{
	  if (b->plan_un.scan.index && b->plan_un.scan.index->head->groupby_skip)
	    {
	      QO_PLAN_CMP_CHECK_COST (bf + ba, af + aa);
	      return PLAN_COMP_GT;
	    }
	  if (b->plan_un.scan.index && b->plan_un.scan.index->head->orderby_skip)
	    {
	      QO_PLAN_CMP_CHECK_COST (bf + ba, af + aa);
	      return PLAN_COMP_GT;
	    }
	}

      if (qo_plan_is_orderby_skip_candidate (a->plan_un.sort.subplan))
	{
	  QO_PLAN_CMP_CHECK_COST (af + aa, bf + ba);
	  return PLAN_COMP_LT;
	}
    }

  if (a->plan_type == QO_PLANTYPE_SCAN && b->plan_type == QO_PLANTYPE_SCAN)
    {
      /* check multi range optimization */
      if (qo_is_index_mro_scan (a) && !qo_is_index_mro_scan (b))
	{
	  QO_PLAN_CMP_CHECK_COST (af + aa, bf + ba);
	  return PLAN_COMP_LT;
	}
      if (!qo_is_index_mro_scan (a) && qo_is_index_mro_scan (b))
	{
	  QO_PLAN_CMP_CHECK_COST (bf + ba, af + aa);
	  return PLAN_COMP_GT;
	}

      /* check covering index scan */
      if (qo_is_index_covering_scan (a) && qo_is_seq_scan (b))
	{
	  QO_PLAN_CMP_CHECK_COST (af + aa, bf + ba);
	  return PLAN_COMP_LT;
	}
      if (qo_is_index_covering_scan (b) && qo_is_seq_scan (a))
	{
	  QO_PLAN_CMP_CHECK_COST (bf + ba, af + aa);
	  return PLAN_COMP_GT;
	}

      /* check index scan */
      if ((qo_is_iscan (a) || qo_is_iscan_from_orderby (a) || qo_is_iscan_from_analytic (a)) && qo_is_seq_scan (b))
	{
	  QO_PLAN_CMP_CHECK_COST (af + aa, bf + ba);
	  return PLAN_COMP_LT;
	}
      if ((qo_is_iscan (b) || qo_is_iscan_from_orderby (b) || qo_is_iscan_from_analytic (b)) && qo_is_seq_scan (a))
	{
	  QO_PLAN_CMP_CHECK_COST (bf + ba, af + aa);
	  return PLAN_COMP_GT;
	}

      /* a plan does order by skip, the other does group by skip - prefer the group by skipping because it's done in
       * the final step
       */
      if (qo_is_interesting_order_scan (a) && qo_is_interesting_order_scan (b))
	{
	  if (!qo_is_index_iss_scan (a) && !qo_is_index_loose_scan (a) && !qo_is_index_iss_scan (b)
	      && !qo_is_index_loose_scan (b))
	    {
	      if (a->plan_un.scan.index->head->orderby_skip && b->plan_un.scan.index->head->groupby_skip)
		{
		  QO_PLAN_CMP_CHECK_COST (af + aa, bf + ba);
		  return PLAN_COMP_LT;
		}
	      else if (a->plan_un.scan.index->head->groupby_skip && b->plan_un.scan.index->head->orderby_skip)
		{
		  QO_PLAN_CMP_CHECK_COST (bf + ba, af + aa);
		  return PLAN_COMP_GT;
		}
	    }
	}
    }

  /* prefer order by skip plan over sort plan */
  if (a->plan_type == QO_PLANTYPE_JOIN && b->plan_type == QO_PLANTYPE_SORT)
    {
      if (qo_plan_is_orderby_skip_candidate (a->plan_un.join.outer))
	{
	  QO_PLAN_CMP_CHECK_COST (af + aa, bf + ba);
	  return PLAN_COMP_LT;
	}
    }
  else if (b->plan_type == QO_PLANTYPE_JOIN && a->plan_type == QO_PLANTYPE_SORT)
    {
      if (qo_plan_is_orderby_skip_candidate (b->plan_un.join.outer))
	{
	  QO_PLAN_CMP_CHECK_COST (bf + ba, af + aa);
	  return PLAN_COMP_GT;
	}
    }

  if (a->plan_type != QO_PLANTYPE_SCAN || b->plan_type != QO_PLANTYPE_SCAN)
    {				/* impossible case */
      goto cost_cmp;		/* give up */
    }

  a_node = a->plan_un.scan.node;
  b_node = b->plan_un.scan.node;

  /* check for empty spec */
  if (QO_NODE_NCARD (a_node) == 0 && QO_NODE_TCARD (a_node) == 0)
    {
      if (QO_NODE_NCARD (b_node) == 0 && QO_NODE_TCARD (b_node) == 0)
	{
	  goto cost_cmp;	/* give up */
	}

      QO_PLAN_CMP_CHECK_COST (af + aa, bf + ba);
      return PLAN_COMP_LT;
    }
  else if (QO_NODE_NCARD (b_node) == 0 && QO_NODE_TCARD (b_node) == 0)
    {
      QO_PLAN_CMP_CHECK_COST (bf + ba, af + aa);
      return PLAN_COMP_GT;
    }

  if (QO_NODE_IDX (a_node) != QO_NODE_IDX (b_node))
    {
      goto cost_cmp;		/* give up */
    }

  /* check for both index scan of the same spec */
  if (!qo_is_interesting_order_scan (a) || !qo_is_interesting_order_scan (b))
    {
      goto cost_cmp;		/* give up */
    }

  /* check multi range optimization */
  temp_res = qo_multi_range_opt_plans_cmp (a, b);
  if (temp_res == PLAN_COMP_LT)
    {
      QO_PLAN_CMP_CHECK_COST (af + aa, bf + ba);
      return PLAN_COMP_LT;
    }
  else if (temp_res == PLAN_COMP_GT)
    {
      QO_PLAN_CMP_CHECK_COST (bf + ba, af + aa);
      return PLAN_COMP_GT;
    }

  /* check index coverage */
  temp_res = qo_index_covering_plans_cmp (a, b);
  if (temp_res == PLAN_COMP_LT)
    {
      QO_PLAN_CMP_CHECK_COST (af + aa, bf + ba);
      return PLAN_COMP_LT;
    }
  else if (temp_res == PLAN_COMP_GT)
    {
      QO_PLAN_CMP_CHECK_COST (bf + ba, af + aa);
      return PLAN_COMP_GT;
    }

  /* check if one of the plans skips the order by, and if so, prefer it */
  temp_res = qo_order_by_skip_plans_cmp (a, b);
  if (temp_res == PLAN_COMP_LT)
    {
      QO_PLAN_CMP_CHECK_COST (af + aa, bf + ba);
      return PLAN_COMP_LT;
    }
  else if (temp_res == PLAN_COMP_GT)
    {
      QO_PLAN_CMP_CHECK_COST (bf + ba, af + aa);
      return PLAN_COMP_GT;
    }

  /* check if one of the plans skips the group by, and if so, prefer it */
  temp_res = qo_group_by_skip_plans_cmp (a, b);
  if (temp_res == PLAN_COMP_LT)
    {
      QO_PLAN_CMP_CHECK_COST (af + aa, bf + ba);
      return PLAN_COMP_LT;
    }
  else if (temp_res == PLAN_COMP_GT)
    {
      QO_PLAN_CMP_CHECK_COST (bf + ba, af + aa);
      return PLAN_COMP_GT;
    }

  if (QO_PLAN_HAS_LIMIT (a) && QO_PLAN_HAS_LIMIT (b))
    {
      if ((ta + RBO_CHECK_COST <= tb) && (ta * RBO_CHECK_RATIO <= tb))
	{
	  return PLAN_COMP_LT;
	}
      else if ((ta > tb + RBO_CHECK_COST) && (ta > tb * RBO_CHECK_RATIO))
	{
	  return PLAN_COMP_GT;
	}
    }

  /* iscan vs iscan index rule comparison */

  {
    QO_NODE_INDEX_ENTRY *a_ni, *b_ni;
    QO_INDEX_ENTRY *a_ent, *b_ent;
    QO_ATTR_CUM_STATS *a_cum, *b_cum;
    int a_range, b_range;	/* num iscan range terms */
    int a_filter, b_filter;	/* num iscan filter terms */
    int a_last, b_last;		/* the last partial-key indicator */
    INT64 a_keys, b_keys;	/* num keys */
    int a_pages, b_pages;	/* num access index pages */
    int a_leafs, b_leafs;	/* num access index leaf pages */
    int i;
    QO_TERM *term;

    /* index entry of spec 'a' */
    a_ni = a->plan_un.scan.index;
    a_ent = (a_ni)->head;
    a_cum = &(a_ni)->cum_stats;

    assert (a_cum->pkeys_size <= BTREE_STATS_PKEYS_NUM);
    for (i = 0; i < a_cum->pkeys_size; i++)
      {
	if (a_cum->pkeys[i] <= 0)
	  {
	    break;
	  }
      }
    a_last = i;

    /* index range terms */
    a_range = bitset_cardinality (&(a->plan_un.scan.terms));
    if (a_range > 0 && !(a->plan_un.scan.index_equi))
      {
	a_range--;		/* set the last equal range term */
      }

    /* index filter terms */
    a_filter = bitset_cardinality (&(a->plan_un.scan.kf_terms));

    /* index entry of spec 'b' */
    b_ni = b->plan_un.scan.index;
    b_ent = (b_ni)->head;
    b_cum = &(b_ni)->cum_stats;

    assert (b_cum->pkeys_size <= BTREE_STATS_PKEYS_NUM);
    for (i = 0; i < b_cum->pkeys_size; i++)
      {
	if (b_cum->pkeys[i] <= 0)
	  {
	    break;
	  }
      }
    b_last = i;

    /* index range terms */
    b_range = bitset_cardinality (&(b->plan_un.scan.terms));
    if (b_range > 0 && !(b->plan_un.scan.index_equi))
      {
	b_range--;		/* set the last equal range term */
      }

    /* index filter terms */
    b_filter = bitset_cardinality (&(b->plan_un.scan.kf_terms));

    /* STEP 1: take the smaller search condition */

    /* check for same index pointer */
    if (a_ent == b_ent)
      {
	/* check for search condition */
	if (a_range == b_range && a_filter == b_filter)
	  {
	    ;			/* go ahead */
	  }
	else if (a_range >= b_range && a_filter >= b_filter)
	  {
	    QO_PLAN_CMP_CHECK_COST (af + aa, bf + ba);
	    return PLAN_COMP_LT;
	  }
	else if (a_range <= b_range && a_filter <= b_filter)
	  {
	    QO_PLAN_CMP_CHECK_COST (bf + ba, af + aa);
	    return PLAN_COMP_GT;
	  }
      }

    /* STEP 2: check by index terms */

    temp_res = qo_plan_iscan_terms_cmp (a, b);
    if (temp_res == PLAN_COMP_LT)
      {
	QO_PLAN_CMP_CHECK_COST (af + aa, bf + ba);
	return PLAN_COMP_LT;
      }
    else if (temp_res == PLAN_COMP_GT)
      {
	QO_PLAN_CMP_CHECK_COST (bf + ba, af + aa);
	return PLAN_COMP_GT;
      }

    /* STEP 3: take the smaller access pages */

    if (a->variable_io_cost != b->variable_io_cost)
      {
	goto cost_cmp;		/* give up */
      }

    /* btree partial-key stats */
    if (a_range == a_ent->col_num)
      {
	a_keys = a_cum->keys;
      }
    else if (a_range > 0 && a_range < a_last)
      {
	if (qo_is_index_iss_scan (a))
	  {
	    a_keys = a_cum->pkeys[a_range];
	  }
	else
	  {
	    a_keys = a_cum->pkeys[a_range - 1];
	  }
      }
    else
      {				/* a_range == 0 */
	a_keys = 1;		/* init as full range */
	if (a_last > 0)
	  {
	    if (bitset_cardinality (&(a->plan_un.scan.terms)) > 0)
	      {
		term = QO_ENV_TERM ((a->info)->env, bitset_first_member (&(a->plan_un.scan.terms)));
		a_keys = (int) ceil (1.0 / QO_TERM_SELECTIVITY (term));
	      }
	    else
	      {
		a_keys = (int) ceil (1.0 / DEFAULT_SELECTIVITY);
	      }

	    a_keys = MIN (a_cum->pkeys[0], a_keys);
	  }
      }

    if (a_cum->leafs <= a_keys)
      {
	a_leafs = 1;
      }
    else if (a_keys == 0)
      {
	a_leafs = 0;
      }
    else
      {
	a_leafs = (int) ceil ((double) a_cum->leafs / a_keys);
      }

    /* btree access pages */
    a_pages = a_leafs + a_cum->height - 1;

    /* btree partial-key stats  */
    if (b_range == b_ent->col_num)
      {
	b_keys = b_cum->keys;
      }
    else if (b_range > 0 && b_range < b_last)
      {
	if (qo_is_index_iss_scan (b))
	  {
	    b_keys = b_cum->pkeys[b_range];
	  }
	else
	  {
	    b_keys = b_cum->pkeys[b_range - 1];
	  }
      }
    else
      {				/* b_range == 0 */
	b_keys = 1;		/* init as full range */
	if (b_last > 0)
	  {
	    if (bitset_cardinality (&(b->plan_un.scan.terms)) > 0)
	      {
		term = QO_ENV_TERM ((b->info)->env, bitset_first_member (&(b->plan_un.scan.terms)));
		b_keys = (int) ceil (1.0 / QO_TERM_SELECTIVITY (term));
	      }
	    else
	      {
		b_keys = (int) ceil (1.0 / DEFAULT_SELECTIVITY);
	      }

	    b_keys = MIN (b_cum->pkeys[0], b_keys);
	  }
      }

    if (b_cum->leafs <= b_keys)
      {
	b_leafs = 1;
      }
    else if (b_keys == 0)
      {
	b_leafs = 0;
      }
    else
      {
	b_leafs = (int) ceil ((double) b_cum->leafs / b_keys);
      }

    /* btree access pages */
    b_pages = b_leafs + b_cum->height - 1;

    if (a_pages < b_pages)
      {
	QO_PLAN_CMP_CHECK_COST (af + aa, bf + ba);
	return PLAN_COMP_LT;
      }
    else if (a_pages > b_pages)
      {
	QO_PLAN_CMP_CHECK_COST (bf + ba, af + aa);
	return PLAN_COMP_GT;
      }

    /* STEP 4: take the smaller index */
    if (a_cum->pages > a_cum->height && b_cum->pages > b_cum->height)
      {
	/* each index is big enough */
	if (a_cum->pages < b_cum->pages)
	  {
	    QO_PLAN_CMP_CHECK_COST (af + aa, bf + ba);
	    return PLAN_COMP_LT;
	  }
	else if (a_cum->pages > b_cum->pages)
	  {
	    QO_PLAN_CMP_CHECK_COST (bf + ba, af + aa);
	    return PLAN_COMP_GT;
	  }
      }

    /* STEP 5: take the smaller key range */
    if (a_keys > b_keys)
      {
	QO_PLAN_CMP_CHECK_COST (af + aa, bf + ba);
	return PLAN_COMP_LT;
      }
    else if (a_keys < b_keys)
      {
	QO_PLAN_CMP_CHECK_COST (bf + ba, af + aa);
	return PLAN_COMP_GT;
      }

    if (QO_COST_EQ (af, bf) && QO_COST_EQ (aa, ba))
      {
	if (a->plan_un.scan.index_equi == b->plan_un.scan.index_equi && qo_is_index_covering_scan (a)
	    && qo_is_index_covering_scan (b))
	  {
	    if (a_ent->col_num > b_ent->col_num)
	      {
		QO_PLAN_CMP_CHECK_COST (bf + ba, af + aa);
		return PLAN_COMP_GT;
	      }
	    else if (a_ent->col_num < b_ent->col_num)
	      {
		QO_PLAN_CMP_CHECK_COST (af + aa, bf + ba);
		return PLAN_COMP_LT;
	      }
	  }

	if (qo_is_index_mro_scan (a) && qo_is_index_mro_scan (b))
	  {
	    if (a_ent->col_num > b_ent->col_num)
	      {
		QO_PLAN_CMP_CHECK_COST (bf + ba, af + aa);
		return PLAN_COMP_GT;
	      }
	    else if (a_ent->col_num < b_ent->col_num)
	      {
		QO_PLAN_CMP_CHECK_COST (af + aa, bf + ba);
		return PLAN_COMP_LT;
	      }
	  }

	/* if both plans skip order by and same costs, take the larger one */
	if (!qo_is_index_iss_scan (a) && !qo_is_index_loose_scan (a) && !qo_is_index_iss_scan (b)
	    && !qo_is_index_loose_scan (b))
	  {
	    if (a_ent->orderby_skip && b_ent->orderby_skip)
	      {
		if (a_ent->col_num > b_ent->col_num)
		  {
		    QO_PLAN_CMP_CHECK_COST (af + aa, bf + ba);
		    return PLAN_COMP_LT;
		  }
		else if (a_ent->col_num < b_ent->col_num)
		  {
		    /* if the new plan has more columns, prefer it */
		    QO_PLAN_CMP_CHECK_COST (bf + ba, af + aa);
		    return PLAN_COMP_GT;
		  }
	      }
	  }

	/* if both plans skip group by and same costs, take the larger one */
	if (a_ent->groupby_skip && b_ent->groupby_skip)
	  {
	    if (a_ent->col_num > b_ent->col_num)
	      {
		QO_PLAN_CMP_CHECK_COST (af + aa, bf + ba);
		return PLAN_COMP_LT;
	      }
	    else if (a_ent->col_num < b_ent->col_num)
	      {
		/* if the new plan has more columns, prefer it */
		QO_PLAN_CMP_CHECK_COST (bf + ba, af + aa);
		return PLAN_COMP_GT;
	      }
	  }
      }
  }

cost_cmp:

  /* Compare by TOTAL cost with an epsilon tie: the old test demanded exact equality of both
   * the fixed and variable components, so two plans with the same total but a different
   * fixed/variable split satisfied "af + aa <= bf + ba" from BOTH argument orders -- the
   * comparison was asymmetric and the winner depended on which plan was visited first. */
  if (a == b || QO_COST_EQ (af + aa, bf + ba))
    {
      return PLAN_COMP_EQ;
    }
  if (af + aa < bf + ba)
    {
      QO_PLAN_CMP_CHECK_COST (af + aa, bf + ba);
      return PLAN_COMP_LT;
    }
  else
    {
      QO_PLAN_CMP_CHECK_COST (bf + ba, af + aa);
      return PLAN_COMP_GT;
    }

#endif /* OLD_CODE */
}

/*
 * qo_multi_range_opt_plans_cmp () - compare two plans in regard with multi
 *				     range optimizations
 *
 * return : compare result
 * a (in) : first plan
 * b (in) : second plan
 */
static QO_PLAN_COMPARE_RESULT
qo_multi_range_opt_plans_cmp (QO_PLAN * a, QO_PLAN * b)
{
  QO_PLAN_COMPARE_RESULT temp_res;

  /* if no plan uses multi range optimization, nothing to do here */
  if (!qo_plan_multi_range_opt (a) && !qo_plan_multi_range_opt (b))
    {
      return PLAN_COMP_UNK;
    }

  /* check if only one plan uses multi range optimization */
  if (qo_plan_multi_range_opt (a) && !qo_plan_multi_range_opt (b))
    {
      return PLAN_COMP_LT;
    }
  if (!qo_plan_multi_range_opt (a) && qo_plan_multi_range_opt (b))
    {
      return PLAN_COMP_GT;
    }

  /* at here, both plans use multi range optimization */

  if (a->plan_type == QO_PLANTYPE_JOIN && b->plan_type == QO_PLANTYPE_JOIN)
    {
      /* choose the plan where the optimized index scan is "outer-most" */
      int a_mro_join_idx = -1, b_mro_join_idx = -1;

      if (qo_find_subplan_using_multi_range_opt (a, NULL, &a_mro_join_idx) != NO_ERROR
	  || qo_find_subplan_using_multi_range_opt (b, NULL, &b_mro_join_idx) != NO_ERROR)
	{
	  assert (0);
	  return PLAN_COMP_UNK;
	}
      if (a_mro_join_idx < b_mro_join_idx)
	{
	  return PLAN_COMP_LT;
	}
      else if (a_mro_join_idx > b_mro_join_idx)
	{
	  return PLAN_COMP_GT;
	}
      else
	{
	  return PLAN_COMP_EQ;
	}
    }

  if (a->plan_type == QO_PLANTYPE_JOIN || b->plan_type == QO_PLANTYPE_JOIN)
    {
      /* one plan is join, the other is not join */
      return PLAN_COMP_UNK;
    }

  /* both plans must be optimized index scans */
  assert (qo_is_index_mro_scan (a));
  assert (qo_is_index_mro_scan (b));

  assert (bitset_cardinality (&(a->plan_un.scan.terms)) > 0);
  assert (bitset_cardinality (&(b->plan_un.scan.terms)) > 0);

  /* choose the plan that also covers all segments */
  temp_res = qo_index_covering_plans_cmp (a, b);
  if (temp_res == PLAN_COMP_LT || temp_res == PLAN_COMP_GT)
    {
      return temp_res;
    }

  return qo_plan_iscan_terms_cmp (a, b);
}

/*
 * qo_index_covering_plans_cmp () - compare 2 index scan plans by coverage
 *   return:  one of {PLAN_COMP_UNK, PLAN_COMP_LT, PLAN_COMP_EQ, PLAN_COMP_GT}
 *   a(in):
 *   b(in):
 */
static QO_PLAN_COMPARE_RESULT
qo_index_covering_plans_cmp (QO_PLAN * a, QO_PLAN * b)
{
  int a_range, b_range;		/* num iscan range terms */

  if (!qo_is_interesting_order_scan (a) || !qo_is_interesting_order_scan (b))
    {
      return PLAN_COMP_UNK;
    }

  assert (a->plan_un.scan.index->head != NULL);
  assert (b->plan_un.scan.index->head != NULL);

  if (qo_is_index_iss_scan (a) || qo_is_index_loose_scan (a))
    {
      return PLAN_COMP_UNK;
    }

  if (qo_is_index_iss_scan (b) || qo_is_index_loose_scan (b))
    {
      return PLAN_COMP_UNK;
    }

  a_range = bitset_cardinality (&(a->plan_un.scan.terms));
  b_range = bitset_cardinality (&(b->plan_un.scan.terms));

  assert (a_range >= 0);
  assert (b_range >= 0);

  if (qo_is_index_covering_scan (a))
    {
      if (qo_is_index_covering_scan (b))
	{
	  return qo_plan_iscan_terms_cmp (a, b);
	}
      else
	{
	  if (a_range >= b_range)
	    {
	      /* prefer covering index scan with key-range */
	      return PLAN_COMP_LT;
	    }
	}
    }
  else if (qo_is_index_covering_scan (b))
    {
      if (b_range >= a_range)
	{
	  /* prefer covering index scan with key-range */
	  return PLAN_COMP_GT;
	}
    }

  return PLAN_COMP_EQ;
}

/*
 * qo_plan_runs_parallel () - was this join costed as run in parallel (CBRD-27474)
 *   return: true for a parallel-driven nested loop or a parallel hash join
 *   plan(in):
 */
static bool
qo_plan_runs_parallel (QO_PLAN * plan)
{
  if (plan == NULL || plan->plan_type != QO_PLANTYPE_JOIN)
    {
      return false;
    }

  /* a parallel nested loop, or a hash join whose build/probe was costed as parallel */
  return (QO_IS_NL_JOIN (plan) || plan->plan_un.join.join_method == QO_JOINMETHOD_HASH_JOIN) && plan->parallel_driven;
}

/*
 * qo_plan_child_parallel_mark () - how the join consuming a child wants it printed
 *   return: QO_PARALLEL_MARK
 *   parent(in): a join plan
 *   child(in): its outer or inner
 *
 * Note: a parallel nested loop runs its whole chain -- the driving scan and every nested loop
 *	 above it -- in each worker, so the block is marked once, at its top. A hash join is
 *	 decided on its own (also when it drives a block), and a scan feeding a hash
 *	 join is a parallel unit of its own; a scan plan keeps its serial cost and may serve
 *	 several joins, so that marking is decided here, by the consumer.
 */
static QO_PARALLEL_MARK
qo_plan_child_parallel_mark (QO_PLAN * parent, QO_PLAN * child)
{
  if (child == NULL)
    {
      return QO_PARALLEL_MARK_NONE;
    }

  if (QO_IS_NL_JOIN (parent))
    {
      if (parent->parallel_driven && child == parent->plan_un.join.outer
	  && (child->plan_type == QO_PLANTYPE_SCAN || (child->plan_type == QO_PLANTYPE_JOIN && QO_IS_NL_JOIN (child))))
	{
	  return QO_PARALLEL_MARK_IN_BLOCK;
	}
      /* a driving heap scan the executor reads in parallel while its few rows keep the chain serial
       * (qo_plan_drives_parallel ()): its cost is divided in qo_nljoin_cost (), as a hash join input scan's is */
      if (child == parent->plan_un.join.outer && child->plan_type == QO_PLANTYPE_SCAN
	  && qo_join_input_factor (child, qo_parallel_cost_divisor (parent)) < 1.0)
	{
	  return QO_PARALLEL_MARK_SCAN;
	}
      return QO_PARALLEL_MARK_NONE;
    }

  if (child->plan_type == QO_PLANTYPE_SCAN && qo_join_input_factor (child, qo_parallel_cost_divisor (parent)) < 1.0)
    {
      return QO_PARALLEL_MARK_SCAN;
    }

  return QO_PARALLEL_MARK_NONE;
}

/*
 * qo_plan_fprint () -
 *   return:
 *   plan(in):
 *   f(in):
 *   howfar(in):
 *   title(in):
 */
static void
qo_plan_fprint (QO_PLAN * plan, FILE * f, int howfar, const char *title)
{
  qo_plan_fprint_internal (plan, f, howfar, title, QO_PARALLEL_MARK_NONE);
}

/*
 * qo_plan_fprint_internal () - qo_plan_fprint () for a node whose parallel scan the parent decided
 *   return:
 *   plan(in):
 *   f(in):
 *   howfar(in):
 *   title(in):
 *   mark(in): how the parent join wants this node printed (qo_plan_child_parallel_mark ())
 *
 * Note: a parallel unit -- the top nested loop of a parallel block, a parallel hash join, a
 *	 parallel input scan of a hash join -- is printed as "parallel <name>"; an input
 *	 scan with the cost the consuming join charged for it.
 */
static void
qo_plan_fprint_internal (QO_PLAN * plan, FILE * f, int howfar, const char *title, QO_PARALLEL_MARK mark)
{
  if (howfar < 0)
    {
      howfar = -howfar;
    }
  else
    {
      fputs ("\n", f);
      if (howfar)
	{
	  fprintf (f, INDENT_FMT, (int) howfar, ' ');
	}
    }

  if (title)
    {
      fprintf (f, TITLE_FMT, title);
    }

  if (mark == QO_PARALLEL_MARK_SCAN || (mark == QO_PARALLEL_MARK_NONE && qo_plan_runs_parallel (plan)))
    {
      fputs ("parallel ", f);
    }
  fputs ((plan->vtbl)->plan_string, f);

  {
    int title_len;

    title_len = title ? (int) strlen (title) : 0;
    howfar += (title_len + INDENT_INCR);
  }

  (*((plan->vtbl)->fprint_fn)) (plan, f, howfar);

  qo_plan_print_projected_segs (plan, f, howfar);
  qo_plan_print_sarged_terms (plan, f, howfar);
  qo_plan_print_subqueries (plan, f, howfar);
  qo_plan_print_sort_spec (plan, f, howfar);
  qo_plan_print_costs (plan, f, howfar, mark == QO_PARALLEL_MARK_SCAN);
  qo_plan_print_analytic_eval (plan, f, howfar);
}

/*
 * qo_plan_lite_print () -
 *   return:
 *   plan(in):
 *   f(in):
 *   howfar(in):
 */
void
qo_plan_lite_print (QO_PLAN * plan, FILE * f, int howfar)
{
  (*((plan->vtbl)->info_fn)) (plan, f, howfar);
}


/*
 * qo_plan_finalize () -
 *   return:
 *   plan(in):
 */
static QO_PLAN *
qo_plan_finalize (QO_PLAN * plan)
{
  return qo_plan_add_ref (plan);
}


/*
 * qo_plan_discard () -
 *   return:
 *   plan(in):
 */
void
qo_plan_discard (QO_PLAN * plan)
{
  if (plan)
    {
      QO_ENV *env;
      bool dump_enable;

      /*
       * Be sure to capture dump_enable *before* we free the env
       * structure!
       */
      env = (plan->info)->env;
      dump_enable = env->dump_enable;

      qo_plan_del_ref (plan);
      qo_env_free (env);

      if (dump_enable)
	{
	  qo_print_stats (stdout);
	}
    }
}


/*
 * qo_plan_walk () -
 *   return:
 *   plan(in):
 *   child_fn(in):
 *   child_data(in):
 *   parent_fn(in):
 *   parent_data(in):
 */
static void
qo_plan_walk (QO_PLAN * plan, void (*child_fn) (QO_PLAN *, void *), void *child_data,
	      void (*parent_fn) (QO_PLAN *, void *), void *parent_data)
{
  (*(plan->vtbl)->walk_fn) (plan, child_fn, child_data, parent_fn, parent_data);
}

/*
 * qo_plan_del_ref_func () -
 *   return:
 *   plan(in):
 */
static void
qo_plan_del_ref_func (QO_PLAN * plan, void *ignore)
{
  qo_plan_del_ref (plan);	/* use the macro */
}

/*
 * qo_plan_add_to_free_list () -
 *   return:
 *   plan(in):
 */
static void
qo_plan_add_to_free_list (QO_PLAN * plan, void *ignore)
{
  bitset_delset (&(plan->sarged_terms));
  bitset_delset (&(plan->subqueries));
  if (plan->iscan_sort_list)
    {
      parser_free_tree (QO_ENV_PARSER ((plan->info)->env), plan->iscan_sort_list);
    }

  if (qo_accumulating_plans)
    {
      memset ((void *) plan, 0, sizeof (*plan));
      plan->plan_un.free.link = qo_plan_free_list;
      qo_plan_free_list = plan;
    }
  else
    {
      ++qo_plans_demalloced;
      free_and_init (plan);
    }
  ++qo_plans_deallocated;
}

/*
 * qo_plan_free () -
 *   return:
 *   plan(in):
 */
static void
qo_plan_free (QO_PLAN * plan)
{
  if (plan->refcount != 0)
    {
#if defined(CUBRID_DEBUG)
      fprintf (stderr, "*** optimizer problem: plan refcount = %d ***\n", plan->refcount);
#endif /* CUBRID_DEBUG */
    }
  else
    {
      if ((plan->vtbl)->free_fn)
	{
	  (*(plan->vtbl)->free_fn) (plan);
	}

      qo_plan_walk (plan, qo_plan_del_ref_func, NULL, qo_plan_add_to_free_list, NULL);
    }
}

/*
 * qo_plans_init () -
 *   return:
 *   env(in):
 */
static void
qo_plans_init (QO_ENV * env)
{
  qo_plan_free_list = NULL;
  qo_plans_allocated = 0;
  qo_plans_deallocated = 0;
  qo_plans_malloced = 0;
  qo_plans_demalloced = 0;
  qo_accumulating_plans = false /* true */ ;
  qo_next_tmpfile = 0;
}

/*
 * qo_plans_teardown () -
 *   return:
 *   env(in):
 */
static void
qo_plans_teardown (QO_ENV * env)
{
  while (qo_plan_free_list)
    {
      QO_PLAN *plan = qo_plan_free_list;

      qo_plan_free_list = plan->plan_un.free.link;
      if (plan)
	{
	  free_and_init (plan);
	}
      ++qo_plans_demalloced;
    }
  qo_accumulating_plans = false;
}

/*
 * qo_plans_stats () -
 *   return:
 *   f(in):
 */
void
qo_plans_stats (FILE * f)
{
  fprintf (f, "%d/%d plans allocated/deallocated\n", qo_plans_allocated, qo_plans_deallocated);
  fprintf (f, "%d/%d plans malloced/demalloced\n", qo_plans_malloced, qo_plans_demalloced);
}

/*
 * qo_plan_dump_cost_params () - record the unit prices the plan was costed with
 *   return: nothing
 *   output(in): The stream the plan is being dumped to
 *
 * Note: one line, printed only when some cost_* parameter is off its default, so an untuned
 *	 configuration dumps exactly as before while a tuned session's dump says what its
 *	 costs were computed from -- without it a dump saved under one set of prices cannot be
 *	 compared with one saved under another. "Off its default" compares the current value
 *	 with the declared default rather than testing PRM_DIFFERENT, which system_parameter.c
 *	 maintains only for PRM_FOR_QRY_STRING parameters in CS mode. The float compare is
 *	 exact on purpose: both sides came out of the same parser from the same literal, so
 *	 this is an identity test, not arithmetic.
 */
static void
qo_plan_dump_cost_params (FILE * output)
{
  static const PARAM_ID cost_prm[] = {
    PRM_ID_COST_SEQ_PAGE, PRM_ID_COST_RANDOM_PAGE, PRM_ID_COST_CPU_TUPLES_PER_PAGE,
    PRM_ID_COST_EFFECTIVE_CACHE_PAGES, PRM_ID_COST_HEAP_FETCH_PER_OID
  };
  bool tuned = false;
  size_t i;

  for (i = 0; i < sizeof (cost_prm) / sizeof (cost_prm[0]); i++)
    {
      const SYSPRM_PARAM *prm = GET_PRM (cost_prm[i]);

      if (PRM_IS_FLOAT (prm) ? (PRM_GET_FLOAT (prm->value) != PRM_GET_FLOAT (prm->default_value))
	  : (PRM_GET_INT (prm->value) != PRM_GET_INT (prm->default_value)))
	{
	  tuned = true;
	  break;
	}
    }

  if (!tuned)
    {
      return;
    }

  fprintf (output,
	   "\nCost parameters: cost_seq_page %g, cost_random_page %g, cost_cpu_tuples_per_page %d,"
	   " cost_effective_cache_pages %d, cost_heap_fetch_per_oid %d\n", QO_COST_SEQ_PAGE, QO_COST_RANDOM_PAGE,
	   prm_get_integer_value (PRM_ID_COST_CPU_TUPLES_PER_PAGE),
	   prm_get_integer_value (PRM_ID_COST_EFFECTIVE_CACHE_PAGES),
	   prm_get_integer_value (PRM_ID_COST_HEAP_FETCH_PER_OID));
}

/*
 * qo_plan_dump () - Print a representation of the plan on the indicated
 *		     stream
 *   return: nothing
 *   plan(in): A pointer to a query optimizer plan
 *   output(in): The stream to dump the plan to
 */
void
qo_plan_dump (QO_PLAN * plan, FILE * output)
{
  int level;

  if (output == NULL)
    {
      output = stdout;
    }

  if (plan == NULL)
    {
      fputs ("\nNo optimized plan!\n", output);
      return;
    }

  qo_plan_dump_cost_params (output);

  qo_get_optimization_param (&level, QO_PARAM_LEVEL);
  if (DETAILED_DUMP (level))
    {
      qo_plan_fprint (plan, output, 0, NULL);
    }
  else if (SIMPLE_DUMP (level))
    {
      qo_plan_lite_print (plan, output, 0);
    }

  fputs ("\n", output);
}

/*
 * qo_plan_get_cost_fn
 *
 * arguments:
 *	plan_name: The name of a particular plan type.
 *
 * returns/side-effects: nothing
 *
 * description: Retrieve the current cost function for the named plan.
 */

int
qo_plan_get_cost_fn (const char *plan_name)
{
  int n = DIM (all_vtbls);
  int i = 0;
  int cost = 'u';

  for (i = 0; i < n; i++)
    {
      if (intl_mbs_ncasecmp (plan_name, all_vtbls[i]->plan_string, strlen (all_vtbls[i]->plan_string)) == 0)
	{
	  if (all_vtbls[i]->cost_fn == &qo_zero_cost)
	    {
	      cost = '0';
	    }
	  else if (all_vtbls[i]->cost_fn == &qo_worst_cost)
	    {
	      cost = 'i';
	    }
	  else
	    {
	      cost = 'd';
	    }
	  break;
	}
    }

  return cost;
}

/*
 * qo_plan_set_cost_fn () - Changes the optimizer cost function for all plans
 *			    of the kind
 *   return: nothing
 *   plan_name(in): The name of a particular plan type
 *   fn(in): The new setting for the optimizer cost unction for the plan
 *
 * Note: Useful for testing different optimizer strategies and for forcing
 *	particular kinds of plans during testing
 */
const char *
qo_plan_set_cost_fn (const char *plan_name, int fn)
{
  int n = DIM (all_vtbls);
  int i = 0;

  for (i = 0; i < n; i++)
    {
      if (intl_mbs_ncasecmp (plan_name, all_vtbls[i]->plan_string, strlen (all_vtbls[i]->plan_string)) == 0)
	{
	  switch (fn)
	    {
	    case 0:
	    case '0':
	    case 'b':		/* best */
	    case 'B':		/* BEST */
	    case 'z':		/* zero */
	    case 'Z':		/* ZERO */
	      all_vtbls[i]->cost_fn = &qo_zero_cost;
	      break;

	    case 1:
	    case '1':
	    case 'i':		/* infinite */
	    case 'I':		/* INFINITE */
	    case 'w':		/* worst */
	    case 'W':		/* WORST */
	      all_vtbls[i]->cost_fn = &qo_worst_cost;
	      break;

	    default:
	      all_vtbls[i]->cost_fn = all_vtbls[i]->default_cost;
	      break;
	    }
	  return all_vtbls[i]->plan_string;
	}
    }

  return NULL;

}				/* qo_plan_set_cost_fn */

/*
 * qo_init_planvec () -
 *   return:
 *   planvec(in):
 */
static void
qo_init_planvec (QO_PLANVEC * planvec)
{
  int i;

  planvec->overflow = false;
  planvec->nplans = 0;

  for (i = 0; i < NPLANS; ++i)
    {
      planvec->plan[i] = (QO_PLAN *) NULL;
    }
}

/*
 * qo_uninit_planvec () -
 *   return:
 *   planvec(in):
 */
static void
qo_uninit_planvec (QO_PLANVEC * planvec)
{
  int i;

  for (i = 0; i < planvec->nplans; ++i)
    {
      qo_plan_del_ref (planvec->plan[i]);
    }

  planvec->overflow = false;
  planvec->nplans = 0;
}

/*
 * qo_dump_planvec () -
 *   return:
 *   planvec(in):
 *   f(in):
 *   indent(in):
 */
static void
qo_dump_planvec (QO_PLANVEC * planvec, FILE * f, int indent)
{
  int i;
  int positive_indent = indent < 0 ? -indent : indent;

  if (planvec->overflow)
    {
      fputs ("(overflowed) ", f);
    }

  for (i = 0; i < planvec->nplans; ++i)
    {
      qo_plan_fprint (planvec->plan[i], f, indent, NULL);
      fputs ("\n\n", f);
      indent = positive_indent;
    }
}

/*
 * qo_check_planvec () -
 *   return: one of {PLAN_COMP_LT, PLAN_COMP_EQ, PLAN_COMP_GT}
 *   planvec(in):
 *   plan(in):
 */
static QO_PLAN_COMPARE_RESULT
qo_check_planvec (QO_PLANVEC * planvec, QO_PLAN * plan)
{
  /*
   * Check whether the new plan is definitely better than any of the
   * others.  Keep it if it is, or if it is incomparable and we still
   * have room in the planvec.  Return true if we keep the plan, false
   * if not.
   */
  int i;
  int already_retained;
  QO_PLAN_COMPARE_RESULT cmp;
  int num_eq;

  if (plan == NULL)
    {
      /* There is no new plan to be compared. */
      return PLAN_COMP_LT;
    }

  /* init */
  already_retained = 0;
  num_eq = 0;

  for (i = 0; i < planvec->nplans; i++)
    {
      cmp = qo_plan_cmp_parallel_drive (planvec->plan[i], plan, qo_plan_cmp (planvec->plan[i], plan));
      cmp = qo_plan_cmp_list_input (planvec->plan[i], plan, cmp);
      if (cmp != PLAN_COMP_EQ
	  && qo_plan_drives_groupby_skip_only (planvec->plan[i]) != qo_plan_drives_groupby_skip_only (plan))
	{
	  /* a plan that only a GROUP BY skip of the joins above can use and a plan that any join can use do not
	   * replace each other (qo_plan_drives_groupby_skip_only ()) */
	  cmp = PLAN_COMP_UNK;
	}

      /* cmp : PLAN_COMP_UNK, PLAN_COMP_LT, PLAN_COMP_EQ, PLAN_COMP_GT */
      if (cmp == PLAN_COMP_GT)
	{
	  /*
	   * The new plan is better than the previous one in the i'th
	   * slot.  Remove the old one, and if we haven't yet retained
	   * the new one, put it in the freshly-available slot.  If we
	   * have already retained the plan, pull the last element down
	   * from the end of the planvec and stuff it in this slot, and
	   * then check this slot all over again.  Don't forget to NULL
	   * out the old last element.
	   */
	  if (already_retained)
	    {
	      planvec->nplans--;
	      qo_plan_del_ref (planvec->plan[i]);
	      planvec->plan[i] = (i < planvec->nplans) ? planvec->plan[planvec->nplans] : NULL;
	      planvec->plan[planvec->nplans] = NULL;
	      /*
	       * Back up `i' so that we examine this slot again.
	       */
	      i--;
	    }
	  else
	    {
	      (void) qo_plan_add_ref (plan);
	      qo_plan_del_ref (planvec->plan[i]);
	      planvec->plan[i] = plan;
	    }
	  already_retained = 1;
	}
      else if (cmp == PLAN_COMP_EQ)
	{
	  /* found equal cost plan already found */
	  num_eq++;
	}
      else if (cmp == PLAN_COMP_LT)
	{
	  /*
	   * The new plan is worse than some plan that we already have.
	   * There is no point in checking any others; give up and get
	   * out.
	   */
	  return PLAN_COMP_LT;
	}
    }

  /*
   * Ok, we've looked at all of the current plans.  It's possible to
   * get here and still not have retained the new plan if it couldn't
   * be determined whether it was definitely better or worse than any
   * of the plans we're already holding (or if we're not holding any).
   * Try to add it to the vector of plans.
   */
  if (!already_retained && !num_eq)
    {				/* all is PLAN_COMP_UNK */

      if (i < NPLANS)
	{
	  planvec->nplans++;
	  (void) qo_plan_add_ref (plan);
	  qo_plan_del_ref (planvec->plan[i]);
	  planvec->plan[i] = plan;
	  already_retained = 1;
	}
      else
	{
	  int best_vc_pid, best_tc_pid;
	  int worst_vc_pid, worst_tc_pid;
	  double vc, tc, p_vc, p_tc;
	  QO_PLAN *p;

	  /*
	   * We would like to keep this plan, but we're out of slots in
	   * the planvec.  For now, we just throw out one plan with the
	   * highest access cost.
	   */

	  /* STEP 1: found best plan */
	  best_vc_pid = best_tc_pid = -1;	/* init */

	  vc = plan->variable_cpu_cost + plan->variable_io_cost;
	  tc = plan->fixed_cpu_cost + plan->fixed_io_cost + vc;

	  for (i = 0; i < planvec->nplans; i++)
	    {
	      p = planvec->plan[i];
	      p_vc = p->variable_cpu_cost + p->variable_io_cost;
	      p_tc = p->fixed_cpu_cost + p->fixed_io_cost + p_vc;

	      if (p_vc < vc)
		{		/* found best variable cost plan */
		  best_vc_pid = i;
		  vc = p_vc;	/* save best variable cost */
		}

	      if (p_tc < tc)
		{		/* found best total cost plan */
		  best_tc_pid = i;
		  tc = p_tc;	/* save best total cost */
		}
	    }

	  /* STEP 2: found worst plan */
	  worst_vc_pid = worst_tc_pid = -1;	/* init */

	  vc = plan->variable_cpu_cost + plan->variable_io_cost;
	  tc = plan->fixed_cpu_cost + plan->fixed_io_cost + vc;

	  for (i = 0; i < planvec->nplans; i++)
	    {
	      p = planvec->plan[i];
	      p_vc = p->variable_cpu_cost + p->variable_io_cost;
	      p_tc = p->fixed_cpu_cost + p->fixed_io_cost + p_vc;

	      if (i != best_vc_pid && i != best_tc_pid)
		{
		  if (p_vc > vc)
		    {		/* found worst variable cost plan */
		      worst_vc_pid = i;
		      vc = p_vc;	/* save worst variable cost */
		    }

		  if (p_tc > tc)
		    {		/* found worst total cost plan */
		      worst_tc_pid = i;
		      tc = p_tc;	/* save worst total cost */
		    }
		}
	    }

	  if (worst_tc_pid != -1)
	    {			/* release worst total cost plan */
	      (void) qo_plan_add_ref (plan);
	      qo_plan_del_ref (planvec->plan[worst_tc_pid]);
	      planvec->plan[worst_tc_pid] = plan;
	      already_retained = 1;
	    }
	  else if (worst_vc_pid != -1)
	    {			/* release worst variable cost plan */
	      (void) qo_plan_add_ref (plan);
	      qo_plan_del_ref (planvec->plan[worst_vc_pid]);
	      planvec->plan[worst_vc_pid] = plan;
	      already_retained = 1;
	    }
	  else
	    {
	      /*
	       * The new plan is worse than some plan that we already have.
	       * There is no point in checking any others; give up and get
	       * out.
	       */
	      return PLAN_COMP_LT;
	    }
	}
    }

  if (already_retained)
    {
      return PLAN_COMP_GT;
    }
  else if (num_eq)
    {
      return PLAN_COMP_EQ;
    }

  return cmp;
}

/*
 * qo_cmp_planvec () -
 *   return: one of {PLAN_COMP_UNK, PLAN_COMP_LT, PLAN_COMP_EQ, PLAN_COMP_GT}
 *   planvec(in):
 *   plan(in):
 */
static QO_PLAN_COMPARE_RESULT
qo_cmp_planvec (QO_PLANVEC * planvec, QO_PLAN * plan)
{
  int i;
  QO_PLAN_COMPARE_RESULT cmp;

  cmp = PLAN_COMP_UNK;		/* init */

  for (i = 0; i < planvec->nplans; i++)
    {
      cmp = qo_plan_cmp (planvec->plan[i], plan);
      if (cmp != PLAN_COMP_UNK)
	{
	  return cmp;
	}
    }

  /* at here, all is PLAN_COMP_UNK */

  return cmp;
}

/*
 * qo_plan_cmp_parallel_drive () - keep a plan that can drive a parallel nested-loop block
 *   return: cmp, or PLAN_COMP_UNK when the cheaper plan cannot drive one and the other can
 *   a(in), b(in): two plans of the same info
 *   cmp(in): qo_plan_cmp (a, b)
 *
 * Note: a nested loop whose outer drives in parallel has all its inner probes discounted
 *	 (qo_nljoin_cost ()), so whether a plan can drive is worth something only to the joins
 *	 built on it later, like an order. A cheaper plan that cannot drive therefore does not
 *	 replace a dearer one that can: both stay in the planvec, and qo_examine_nl_join () also
 *	 tries the latter as an outer (qo_find_best_parallel_driving_plan_on_info ()). The best
 *	 plan of the info is still the cheapest (qo_find_best_plan_on_planvec ()).
 */
static QO_PLAN_COMPARE_RESULT
qo_plan_cmp_parallel_drive (QO_PLAN * a, QO_PLAN * b, QO_PLAN_COMPARE_RESULT cmp)
{
  bool a_drives, b_drives;
  double a_cost, b_cost;

  if (cmp != PLAN_COMP_LT && cmp != PLAN_COMP_GT)
    {
      return cmp;
    }

  a_drives = qo_plan_drives_parallel (a);
  b_drives = qo_plan_drives_parallel (b);
  if (a_drives == b_drives || qo_parallel_cost_divisor (a) <= 1.0)
    {
      return cmp;
    }

  /* only a decision taken on cost: qo_plan_cmp () also prefers a dearer plan on other grounds
   * (an order-by skip under a LIMIT, a covering index), and keeping the cheaper one beside it
   * would let qo_find_best_plan_on_planvec (), which compares cost alone, overturn that */
  a_cost = a->fixed_cpu_cost + a->fixed_io_cost + a->variable_cpu_cost + a->variable_io_cost;
  b_cost = b->fixed_cpu_cost + b->fixed_io_cost + b->variable_cpu_cost + b->variable_io_cost;
  if ((cmp == PLAN_COMP_LT) ? (a_cost >= b_cost) : (b_cost >= a_cost))
    {
      return cmp;
    }

  /* LT: a is the cheaper */
  return ((cmp == PLAN_COMP_LT) ? a_drives : b_drives) ? cmp : PLAN_COMP_UNK;
}

/*
 * qo_plan_cmp_list_input () - keep a plan that is cheaper as the input of a list file
 *   return: cmp, or PLAN_COMP_UNK when the other plan is the cheaper one once both are read through a list file
 *   a(in), b(in): two plans of the same info
 *   cmp(in): qo_plan_cmp (a, b)
 *
 * Note: a covered function index scan pays its heap fetches only under a list file (qo_plan_uncover_cost ()), so
 *	 both plans stay in the planvec and the joins reading their inputs through list files choose by
 *	 qo_plan_list_input_cost () (qo_find_best_list_input_on_info ()).
 */
static QO_PLAN_COMPARE_RESULT
qo_plan_cmp_list_input (QO_PLAN * a, QO_PLAN * b, QO_PLAN_COMPARE_RESULT cmp)
{
  double a_cost, b_cost;

  if (cmp != PLAN_COMP_LT && cmp != PLAN_COMP_GT)
    {
      return cmp;
    }

  /* only a decision taken on cost, as in qo_plan_cmp_parallel_drive () */
  a_cost = a->fixed_cpu_cost + a->fixed_io_cost + a->variable_cpu_cost + a->variable_io_cost;
  b_cost = b->fixed_cpu_cost + b->fixed_io_cost + b->variable_cpu_cost + b->variable_io_cost;
  if ((cmp == PLAN_COMP_LT) ? (a_cost > b_cost) : (b_cost > a_cost))
    {
      return cmp;
    }

  a_cost = qo_plan_list_input_cost (a);
  b_cost = qo_plan_list_input_cost (b);
  if ((cmp == PLAN_COMP_LT) ? (a_cost <= b_cost) : (b_cost <= a_cost))
    {
      return cmp;
    }

  return PLAN_COMP_UNK;
}

/*
 * qo_find_best_list_input_on_info () - the cheapest plan of an info read through a list file
 *   return: plan
 *   info(in): info
 *   order(in): order of the plan
 */
static QO_PLAN *
qo_find_best_list_input_on_info (QO_INFO * info, QO_EQCLASS * order)
{
  QO_PLANVEC *pv;
  QO_PLAN *plan, *best_plan, *sort_plan;
  double cost, best_cost;
  int i;

  best_plan = qo_find_best_plan_on_info (info, order, 1.0);
  if (best_plan == NULL)
    {
      return NULL;
    }

  if (order != QO_UNORDERED && !info->is_distinct)
    {
      /* the cheapest unordered input sorted may beat the ordered plans, the way qo_find_best_plan_on_info () sorts
       * the cheapest unordered plan when no ordered one is kept */
      plan = qo_find_best_list_input_on_info (info, QO_UNORDERED);
      if (plan != NULL && plan != qo_find_best_plan_on_planvec (&info->best_no_order, 1.0))
	{
	  sort_plan = qo_sort_new (plan, order, SORT_TEMP);
	  if (sort_plan != NULL && qo_check_planvec (&info->planvec[QO_EQCLASS_IDX (order)], sort_plan) != PLAN_COMP_GT)
	    {
	      qo_plan_release (sort_plan);
	    }
	}
    }

  pv = (order == QO_UNORDERED) ? &info->best_no_order : &info->planvec[QO_EQCLASS_IDX (order)];
  best_cost = qo_plan_list_input_cost (best_plan);
  for (i = 0; i < pv->nplans; i++)
    {
      plan = pv->plan[i];
      if (qo_plan_drives_groupby_skip_only (plan) != qo_plan_drives_groupby_skip_only (best_plan))
	{
	  continue;
	}
      cost = qo_plan_list_input_cost (plan);
      if (cost < best_cost)
	{
	  best_plan = plan;
	  best_cost = cost;
	}
    }
  if (order == QO_UNORDERED && info->planner != NULL && info->planner->bitmap_heap_pass
      && !qo_plan_saves_sort (best_plan))
    {
      for (i = 0, pv = &info->best_bitmap; i < pv->nplans; i++)
	{
	  cost = qo_plan_list_input_cost (pv->plan[i]);
	  if (cost < best_cost || (cost == best_cost && !qo_plan_has_bitmap_heap (best_plan)))
	    {
	      best_plan = pv->plan[i];
	      best_cost = cost;
	    }
	}
    }

  return best_plan;
}

/*
 * qo_find_best_parallel_driving_plan_on_info () - the cheapest unordered plan that can drive
 *						   a parallel nested-loop block
 *   return: the plan, or NULL when none of the kept plans can
 *   info(in):
 */
static QO_PLAN *
qo_find_best_parallel_driving_plan_on_info (QO_INFO * info)
{
  QO_PLANVEC *pv = &info->best_no_order;
  QO_PLAN *best_plan = NULL;
  double best_cost = 0.0, cost;
  bool bitmap = false;
  int i;

  for (;;)
    {
      for (i = 0; i < pv->nplans; i++)
	{
	  if (!qo_plan_drives_parallel (pv->plan[i]))
	    {
	      continue;
	    }

	  cost = pv->plan[i]->fixed_cpu_cost + pv->plan[i]->fixed_io_cost + pv->plan[i]->variable_cpu_cost
	    + pv->plan[i]->variable_io_cost;
	  /* an equal cost goes to the bitmap, as in qo_find_best_plan_on_info () */
	  if (best_plan == NULL || cost < best_cost || (bitmap && cost == best_cost))
	    {
	      best_plan = pv->plan[i];
	      best_cost = cost;
	    }
	}
      if (bitmap || info->planner == NULL || !info->planner->bitmap_heap_pass)
	{
	  break;
	}
      /* the pass that joins from the plans with a bitmap heap scan: those drive a parallel block too */
      pv = &info->best_bitmap;
      bitmap = true;
    }

  return best_plan;
}

/*
 * qo_plan_drives_groupby_skip_only () - is a plan of a part of the join kept only to drive a GROUP BY skip
 *   return: true when the outermost scan of its nested loops reads a whole index for the GROUP BY order
 *	     (QO_SCANMETHOD_INDEX_GROUPBY_SCAN kept by qo_check_plan_on_info ())
 *   plan(in):
 *
 * Note: such a plan is worth something only as the outer of the nested loops above it, which skip the GROUP BY
 *	 (CBRD-27685, CBRD-27187). Like a plan that drives a parallel block (qo_plan_cmp_parallel_drive ()), it is kept
 *	 beside the others instead of replacing them, is not the best plan of its info, and the nested-loop joins also
 *	 try it as their outer (qo_find_groupby_skip_outer_on_info ()), as does the cartesian product of the partitions
 *	 (qo_combine_partitions ()). The top plan is compared as any other.
 */
static bool
qo_plan_drives_groupby_skip_only (QO_PLAN * plan)
{
  if (plan == NULL || plan->top_rooted || plan->info == NULL)
    {
      return false;
    }

  while (plan->plan_type == QO_PLANTYPE_JOIN && QO_IS_NL_JOIN (plan))
    {
      plan = plan->plan_un.join.outer;
    }

  return qo_is_iscan_from_groupby (plan);
}

/*
 * qo_find_groupby_skip_outer_on_info () - the cheapest unordered plan kept only to drive a GROUP BY skip
 *   return: the plan, or NULL when none is kept
 *   info(in):
 */
static QO_PLAN *
qo_find_groupby_skip_outer_on_info (QO_INFO * info)
{
  QO_PLANVEC *pv = &info->best_no_order;
  QO_PLAN *best_plan = NULL;
  double best_cost = 0.0, cost;
  int i;

  for (i = 0; i < pv->nplans; i++)
    {
      if (!qo_plan_drives_groupby_skip_only (pv->plan[i]))
	{
	  continue;
	}

      cost = pv->plan[i]->fixed_cpu_cost + pv->plan[i]->fixed_io_cost + pv->plan[i]->variable_cpu_cost
	+ pv->plan[i]->variable_io_cost;
      if (best_plan == NULL || cost < best_cost)
	{
	  best_plan = pv->plan[i];
	  best_cost = cost;
	}
    }

  return best_plan;
}

/*
 * qo_plan_drives_limit_only () - is a plan of a join charged for the rows it reads before a LIMIT without ORDER BY
 *   return: true when the outermost scan of its nested loops is one of qo_generate_limit_drive_scan ()
 *   plan(in):
 *
 * Note: CBRD-29096. The cost of such a plan holds only as the outer of the nested loops above it, which stop at the
 *	 LIMIT; a hash or merge join, a sort and a nested loop inner read it whole. A plan of a part of the join is
 *	 therefore kept apart from the others (limit_drive_plan), which compete as if there were no such plan, and only
 *	 the index joins try it as their outer: a probe by key bounds what an outer row that finds no match costs. A
 *	 plan of the whole join is compared as any other.
 */
static bool
qo_plan_drives_limit_only (QO_PLAN * plan)
{
  while (plan->plan_type == QO_PLANTYPE_JOIN && QO_IS_NL_JOIN (plan))
    {
      plan = plan->plan_un.join.outer;
    }

  return plan->plan_type == QO_PLANTYPE_SCAN && plan->limit_scan_fraction < 1.0 && plan->info != NULL
    && plan->info->env->Nnodes > 1 && plan->info->planner->can_apply_limit_card;
}

/*
 * qo_check_limit_drive_plan_on_info () - keep the cheapest plan that only a LIMIT without ORDER BY can drive
 *   return: 1 when the plan is kept, 0 when it is released
 *   info(in): info of a part of the join
 *   plan(in): a plan of qo_plan_drives_limit_only ()
 */
static int
qo_check_limit_drive_plan_on_info (QO_INFO * info, QO_PLAN * plan)
{
  QO_PLAN *kept = info->limit_drive_plan;
  QO_INFO *best_info = info->planner->best_info;

  if ((best_info != NULL && qo_cmp_planvec (&best_info->best_no_order, plan) == PLAN_COMP_LT)
      || (kept != NULL
	  && (kept->fixed_cpu_cost + kept->fixed_io_cost + kept->variable_cpu_cost + kept->variable_io_cost
	      <= plan->fixed_cpu_cost + plan->fixed_io_cost + plan->variable_cpu_cost + plan->variable_io_cost)))
    {
      qo_plan_release (plan);
      return 0;
    }

  (void) qo_plan_add_ref (plan);
  qo_plan_del_ref (kept);
  info->limit_drive_plan = plan;
  info->join_unit = info->planner->join_unit;

  return 1;
}

/*
 * qo_find_best_plan_on_planvec () -
 *   return:
 *   planvec(in):
 *   n(in):
 */
static QO_PLAN *
qo_find_best_plan_on_planvec (QO_PLANVEC * planvec, double n)
{
  int i;
  QO_PLAN *best_plan, *plan;
  double fixed, variable, best_cost, cost;

  /* While initializing the cost to QO_INFINITY and starting the loop at i = 0 might look equivalent to this, it
   * actually loses if all of the elements in the vector have cost QO_INFINITY, because the comparison never succeeds
   * and we never make plan non-NULL.  This is very bad for those callers above who believe that we're returning
   * something useful.
   */

  if (planvec->nplans == 0)
    {
      return NULL;
    }

  best_plan = planvec->plan[0];
  fixed = best_plan->fixed_cpu_cost + best_plan->fixed_io_cost;
  variable = best_plan->variable_cpu_cost + best_plan->variable_io_cost;
  best_cost = fixed + (n * variable);
  for (i = 1; i < planvec->nplans; i++)
    {
      plan = planvec->plan[i];
      fixed = plan->fixed_cpu_cost + plan->fixed_io_cost;
      variable = plan->variable_cpu_cost + plan->variable_io_cost;
      cost = fixed + (n * variable);

      /* a plan that only a GROUP BY skip can use is not the best while another is kept (CBRD-27685) */
      if (qo_plan_drives_groupby_skip_only (best_plan) != qo_plan_drives_groupby_skip_only (plan))
	{
	  if (qo_plan_drives_groupby_skip_only (plan))
	    {
	      continue;
	    }
	}
      else if (cost >= best_cost)
	{
	  continue;
	}

      best_plan = plan;
      best_cost = cost;
    }

  return best_plan;
}

/*
 * An Info node is associated with a combination of join expressions, and
 * holds plans for producing the result described by that combination.
 * At any time, the node holds the best plans we have yet encountered for
 * producing the result in any of the interesting orders (including the
 * best way we know of when order is not a concern).  Of course, for many
 * join combinations, it will be impossible to produce a result in a
 * given order (i.e., when that order is based on an attribute of a
 * relation that doesn't participate in the particular combination).  In
 * these cases we simply record a NULL plan for that order.
 */

/*
 * qo_info_nodes_init () -
 *   return:
 *   env(in):
 */
static void
qo_info_nodes_init (QO_ENV * env)
{
  infos_allocated = 0;
  infos_deallocated = 0;
}

/*
 * qo_alloc_info () -
 *   return:
 *   planner(in):
 *   nodes(in):
 *   terms(in):
 *   eqclasses(in):
 *   cardinality(in):
 *   total_rows(in):
 */
static QO_INFO *
qo_alloc_info (QO_PLANNER * planner, BITSET * nodes, BITSET * terms, BITSET * eqclasses, double cardinality,
	       double total_rows)
{
  QO_INFO *info;
  int i;
  int EQ;

  info = (QO_INFO *) malloc (sizeof (QO_INFO));
  if (info == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (QO_INFO));
      return NULL;
    }

  i = 0;
  EQ = planner->EQ;

  info->env = planner->env;
  info->planner = planner;

  bitset_init (&(info->nodes), planner->env);
  bitset_init (&(info->terms), planner->env);
  bitset_init (&(info->eqclasses), planner->env);
  bitset_init (&(info->projected_segs), planner->env);

  bitset_assign (&info->nodes, nodes);
  bitset_assign (&info->terms, terms);
  bitset_assign (&info->eqclasses, eqclasses);
  qo_compute_projected_segs (planner, nodes, terms, &info->projected_segs);
  info->projected_size = qo_compute_projected_size (planner, &info->projected_segs);
  info->cardinality = cardinality;
  info->scan_rows = cardinality;	/* after iscan_cost, sscan_cost. it'll be replaced accurately */
  info->total_rows = total_rows;
  info->group_rows = cardinality;	/* it is recalculated in qo_sort_new() */
  info->hit_prob = 1.0;
  info->is_distinct = false;

  qo_init_planvec (&info->best_no_order);
  qo_init_planvec (&info->best_bitmap);
  info->limit_drive_plan = NULL;

  /*
   * Set aside an array for ordered plans.  Each element of the array
   * holds a plan that is ordered according to the corresponding
   * equivalence class.
   *
   * If this malloc() fails, we'll lose the memory pointed to by
   * info.  I'll take the chance.
   */
  info->planvec = NULL;
  if (EQ > 0)
    {
      info->planvec = (QO_PLANVEC *) malloc (sizeof (QO_PLANVEC) * EQ);
      if (info->planvec == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (QO_PLANVEC) * EQ);
	  free_and_init (info);
	  return NULL;
	}
    }

  for (i = 0; i < EQ; ++i)
    {
      qo_init_planvec (&info->planvec[i]);
    }

  info->join_unit = planner->join_unit;	/* init */

  info->detached = false;

  infos_allocated++;

  /* insert into the head of alloced info list */
  info->next = planner->info_list;
  planner->info_list = info;

  return info;
}

/*
 * qo_free_info () -
 *   return:
 *   info(in):
 */
static void
qo_free_info (QO_INFO * info)
{
  if (info == NULL)
    {
      return;
    }

  qo_detach_info (info);

  bitset_delset (&(info->nodes));
  bitset_delset (&(info->terms));
  bitset_delset (&(info->eqclasses));
  bitset_delset (&(info->projected_segs));

  free_and_init (info);

  infos_deallocated++;
}

/*
 * qo_detach_info () -
 *   return:
 *   info(in):
 */
static void
qo_detach_info (QO_INFO * info)
{
  /*
   * If the node hasn't already been detached, detach it now and give
   * up references to all plans that are no longer needed.
   */
  if (!info->detached)
    {
      int i;
      int EQ = info->planner->EQ;

      for (i = 0; i < EQ; ++i)
	{
	  qo_uninit_planvec (&info->planvec[i]);
	}
      free_and_init (info->planvec);
      info->detached = true;

      qo_uninit_planvec (&info->best_no_order);
      qo_uninit_planvec (&info->best_bitmap);
      qo_plan_del_ref (info->limit_drive_plan);
      info->limit_drive_plan = NULL;
    }
}

/*
 * qo_check_new_best_plan_on_info () -
 *   return:
 *   info(in):
 *   plan(in):
 */
static bool
qo_check_new_best_plan_on_info (QO_INFO * info, QO_PLAN * plan)
{
  QO_PLAN_COMPARE_RESULT cmp;
  QO_EQCLASS *order;

  order = plan->order;
  if (order && bitset_is_empty (&(QO_EQCLASS_SEGS (order))))
    {
      /* Then this "equivalence class" is a phony fabricated especially for a complex merge term. skip out */
      cmp = PLAN_COMP_LT;
    }
  else
    {
      cmp = qo_check_planvec (&info->best_no_order, plan);

      if (cmp == PLAN_COMP_GT)
	{
	  if (plan->plan_type != QO_PLANTYPE_SORT || plan->plan_un.sort.sort_type != SORT_LIMIT)
	    {
	      int i, EQ;
	      QO_PLAN *new_plan, *sort_plan, *best_plan;
	      QO_ENV *env;
	      QO_PLAN_COMPARE_RESULT new_cmp;

	      env = info->env;

	      EQ = info->planner->EQ;
	      best_plan = qo_find_best_plan_on_planvec (&info->best_no_order, 1.0);
	      if (QO_ENV_USE_SORT_LIMIT (env) == QO_SL_USE && !best_plan->has_sort_limit
		  && bitset_is_equivalent (&QO_ENV_SORT_LIMIT_NODES (env), &info->nodes))
		{
		  /* generate a SORT_LIMIT plan over this plan */
		  sort_plan = qo_sort_new (best_plan, QO_UNORDERED, SORT_LIMIT);
		  if (sort_plan != NULL)
		    {
		      if (qo_check_plan_on_info (info, sort_plan) > 0)
			{
			  best_plan = sort_plan;
			}
		    }
		}
	      /*
	       * Check to see if any of the ordered solutions can be made
	       * cheaper by sorting this new plan.
	       */
	      for (i = 0; i < EQ; i++)
		{
		  order = &info->planner->eqclass[i];

		  new_plan = qo_plan_order_by (best_plan, order);
		  if (new_plan)
		    {
		      new_cmp = qo_check_planvec (&info->planvec[i], new_plan);
		      if (new_cmp == PLAN_COMP_LT || new_cmp == PLAN_COMP_EQ)
			{
			  qo_plan_release (new_plan);
			}
		    }
		}
	    }
	}
    }

  if (cmp == PLAN_COMP_LT || cmp == PLAN_COMP_EQ)
    {
      qo_plan_release (plan);
      return false;
    }

  return true;
}

/*
 * qo_check_plan_on_info () -
 *   return:
 *   info(in):
 *   plan(in):
 */
static int
qo_check_plan_on_info (QO_INFO * info, QO_PLAN * plan)
{
  QO_INFO *best_info;
  QO_EQCLASS *plan_order;
  QO_PLAN_COMPARE_RESULT cmp;
  bool found_new_best;

  if (info == NULL || plan == NULL)
    {
      return 0;
    }

  /* init */
  found_new_best = false;
  best_info = info->planner->best_info;
  plan_order = plan->order;

  /* if the plan is of type QO_SCANMETHOD_INDEX_ORDERBY_SCAN but it doesn't skip the orderby, we release the plan. */
  if (qo_is_iscan_from_orderby (plan)
      && !(plan->top_rooted ? plan->plan_un.scan.index->head->orderby_skip : qo_plan_is_orderby_skip_candidate (plan)))
    {
      qo_plan_release (plan);
      return 0;
    }

  /* if the plan is of type QO_SCANMETHOD_INDEX_GRUOPBY_SCAN but it doesn't skip the groupby, we release the plan.
   * Below a join it is kept when it can drive the join's GROUP BY skip (CBRD-27685, CBRD-27187). */
  if (qo_is_iscan_from_groupby (plan) && !plan->plan_un.scan.index->head->groupby_skip
      && (plan->top_rooted || !qo_plan_is_groupby_skip_candidate (plan)))
    {
      qo_plan_release (plan);
      return 0;
    }

  if (qo_plan_has_bitmap_heap (plan))
    {
      /* kept apart from the plans every position can run, whatever its order: its bitmap scan gives none */
      if ((best_info != NULL
	   && (qo_cmp_planvec (&best_info->best_no_order, plan) == PLAN_COMP_LT
	       || qo_cmp_planvec (&best_info->best_bitmap, plan) == PLAN_COMP_LT))
	  || qo_check_planvec (&info->best_bitmap, plan) != PLAN_COMP_GT)
	{
	  qo_plan_release (plan);
	  return 0;
	}
      info->join_unit = info->planner->join_unit;
      return 1;
    }

  if (bitset_cardinality (&(info->nodes)) < info->env->Nnodes && qo_plan_drives_limit_only (plan))
    {
      return qo_check_limit_drive_plan_on_info (info, plan);
    }

  /*
   * If the cost of the new Plan already exceeds the cost of the best
   * known solution with the same order, there is no point in
   * remembering the new plan.
   */
  if (best_info)
    {
      cmp =
	qo_cmp_planvec (plan_order ==
			QO_UNORDERED ? &best_info->best_no_order : &best_info->planvec[QO_EQCLASS_IDX (plan_order)],
			plan);
      /* cmp : PLAN_COMP_UNK, PLAN_COMP_LT, PLAN_COMP_EQ, PLAN_COMP_GT */
      if (cmp == PLAN_COMP_LT || cmp == PLAN_COMP_EQ)
	{
	  qo_plan_release (plan);
	  return 0;
	}
    }

  /*
   * The only time we will keep an unordered plan is if it is cheaper
   * than any other plan we have seen so far (ordered or unordered).
   * Only ordered plans are kept in the _plan vector.
   */
  if (plan_order == QO_UNORDERED)
    {
      found_new_best = qo_check_new_best_plan_on_info (info, plan);
    }
  else
    {
      /*
       * If we get here, we are dealing with an ordered plan.  Check
       * whether we already have memo-ized a plan for this particular scan
       * order.  If so, see if this new plan is an improvement.
       */

      cmp = qo_check_planvec (&info->planvec[QO_EQCLASS_IDX (plan_order)], plan);
      if (cmp == PLAN_COMP_GT)
	{
	  (void) qo_check_new_best_plan_on_info (info, plan);
	  found_new_best = true;
	}
      else
	{
	  qo_plan_release (plan);
	  return 0;
	}
    }

  if (found_new_best != true)
    {
      return 0;
    }

  /* save the last join level; used for cache */
  info->join_unit = info->planner->join_unit;

  return 1;
}

/*
 * qo_find_best_nljoin_inner_plan_on_info () -
 *   return:
 *   outer(in):
 *   info(in):
 *   join_type(in):
 *   idx_join_plan_n(in):
 */
static QO_PLAN *
qo_find_best_nljoin_inner_plan_on_info (QO_PLAN * outer, QO_INFO * info, JOIN_TYPE join_type, int idx_join_plan_n)
{
  QO_PLANVEC *pv;
  QO_PLAN *temp, *best_plan, *inner;
  double temp_cost, best_cost;
  int i;

  /* init */
  best_plan = NULL;
  best_cost = 0;

  /* alloc temporary nl-join plan */
  temp = qo_plan_malloc (info->env);
  if (temp == NULL)
    {
      return NULL;
    }

  temp->info = info;
  temp->refcount = 0;
  temp->top_rooted = false;
  temp->well_rooted = false;
  temp->iscan_sort_list = NULL;
  temp->analytic_eval_list = NULL;
  temp->plan_type = QO_PLANTYPE_JOIN;
  temp->plan_un.join.join_type = join_type;	/* set nl-join type */
  temp->plan_un.join.join_method = QO_JOINMETHOD_NL_JOIN;
  temp->plan_un.join.outer = outer;	/* set outer */

  temp->multi_range_opt_use = PLAN_MULTI_RANGE_OPT_NO;

  for (i = 0, pv = &info->best_no_order; i < pv->nplans; i++)
    {
      inner = pv->plan[i];	/* set inner */

      /* if already found idx-join, then exclude sequential inner */
      if (idx_join_plan_n > 0)
	{
	  if (qo_is_seq_scan (inner) || inner->has_sort_limit)
	    {
	      continue;
	    }
	}

      temp->plan_un.join.inner = inner;
      qo_nljoin_cost (temp);
      temp_cost = temp->fixed_cpu_cost + temp->fixed_io_cost + temp->variable_cpu_cost + temp->variable_io_cost;
      if (best_plan == NULL || temp_cost < best_cost)
	{
	  /* save new best inner */
	  best_cost = temp_cost;
	  best_plan = inner;
	}
    }

  /* free temp plan */
  temp->plan_un.join.outer = NULL;
  temp->plan_un.join.inner = NULL;

  qo_plan_add_to_free_list (temp, NULL);

  return best_plan;
}

/*
 * qo_find_best_plan_on_info () -
 *   return:
 *   info(in):
 *   order(in):
 *   n(in):
 */
static QO_PLAN *
qo_find_best_plan_on_info (QO_INFO * info, QO_EQCLASS * order, double n)
{
  QO_PLANVEC *pv;

  if (order == QO_UNORDERED)
    {
      pv = &info->best_no_order;
      if (info->planner != NULL && info->planner->bitmap_heap_pass && info->best_bitmap.nplans > 0)
	{
	  /* an equal cost goes to the bitmap: its scans were made because they are the cheaper */
	  QO_PLAN *plan = qo_find_best_plan_on_planvec (pv, n);
	  QO_PLAN *bitmap_plan = qo_find_best_plan_on_planvec (&info->best_bitmap, n);

	  if (plan == NULL)
	    {
	      /* every other plan of this join cost more than the best plan of the whole join and was dropped */
	      return bitmap_plan;
	    }

	  return (!qo_plan_saves_sort (plan)
		  && ((bitmap_plan->fixed_cpu_cost + bitmap_plan->fixed_io_cost
		       + n * (bitmap_plan->variable_cpu_cost + bitmap_plan->variable_io_cost))
		      <= (plan->fixed_cpu_cost + plan->fixed_io_cost
			  + n * (plan->variable_cpu_cost + plan->variable_io_cost)))) ? bitmap_plan : plan;
	}
    }
  else
    {
      int order_idx = QO_EQCLASS_IDX (order);
      if (info->planvec[order_idx].nplans == 0)
	{
	  QO_PLAN *planp;

	  planp = qo_find_best_plan_on_planvec (&info->best_no_order, n);
	  if (planp == NULL && info->planner != NULL && info->planner->bitmap_heap_pass)
	    {
	      planp = qo_find_best_plan_on_planvec (&info->best_bitmap, n);
	    }
	  if (planp == NULL)
	    {
	      return NULL;
	    }
	  if (info->is_distinct)
	    {
	      /* qo_sort_new () would skip the DISTINCT plan below it and the removal with it */
	      assert (planp->plan_type == QO_PLANTYPE_SORT && planp->plan_un.sort.sort_type == SORT_DISTINCT);
	      planp = qo_distinct_new (planp->plan_un.sort.subplan, info, order);
	    }
	  else
	    {
	      planp = qo_sort_new (planp, order, SORT_TEMP);
	    }

	  qo_check_planvec (&info->planvec[order_idx], planp);
	}
      pv = &info->planvec[order_idx];
    }

  return qo_find_best_plan_on_planvec (pv, n);
}

/*
 * qo_join_hint_common_to_nodes () - the join hints every node of the info carries
 *   return: the hints common to all the nodes
 *   info(in): the side that is to be the inner of the join
 *
 * Note: a join hint names the table that is the inner of the join.  When the inner is already a join of several
 *       tables, a hint applies to it only when it names all of them; a hint without a table is on every node.
 *       For a single node this is the hint of that node.
 */
static PT_HINT_ENUM
qo_join_hint_common_to_nodes (QO_INFO * info)
{
  BITSET_ITERATOR iter;
  int i;
  PT_HINT_ENUM hint = ~((PT_HINT_ENUM) 0);

  for (i = bitset_iterate (&(info->nodes), &iter); i != -1; i = bitset_next_member (&iter))
    {
      hint &= QO_NODE_HINT (QO_ENV_NODE (info->env, i));
    }

  return hint;
}

/*
 * qo_lenient_join_hint () - whether a join method hint that cannot be applied to a join is ignored for that join
 *   return: true on the retry made after the optimization failed with every hint applied as written
 *   env(in):
 *
 * Note: the first optimization applies the join method hints strictly: a join that cannot be made the hinted way is
 *       left without a plan, so a join order where it happens is not chosen and the hints are kept as before.  Only
 *       when no plan is found that way, xasl_generation.c retries with this set, so that such a hint is ignored for
 *       that join alone instead of dropping every hint of the query (LEADING included).
 */
static bool
qo_lenient_join_hint (QO_ENV * env)
{
  return PT_SELECT_INFO_IS_FLAGED (QO_ENV_PT_TREE (env), PT_SELECT_INFO_LENIENT_JOIN_HINT) != 0;
}

/*
 * qo_node_idx_join_possible () - whether any join order could make an idx-join of the node
 *   return: false when no usable index of the node has a term on its first key column, nor may be read by an index
 *	     skip scan
 *   node(in):
 *
 * Note: an over-approximation of qo_generate_join_index_scan (): an index scan needs a term on the first key column.
 *       Used where the join orders are chosen before the joins are examined (qo_get_distinct_info_ahead ()).
 */
static bool
qo_node_idx_join_possible (QO_NODE * node)
{
  QO_NODE_INDEX *node_index = QO_NODE_INDEXES (node);
  QO_INDEX_ENTRY *index_entry;
  BITSET_ITERATOR iter;
  int i, t;

  for (i = 0; node_index != NULL && i < QO_NI_N (node_index); i++)
    {
      index_entry = QO_NI_ENTRY (node_index, i)->head;
      if (index_entry->force < 0 || index_entry->nsegs <= 0)
	{
	  continue;
	}

      if (index_entry->iss_eligible && index_entry->nsegs > 1
	  && (index_entry->iss_by_hint
	      || qo_iss_groups_are_large (node, &(QO_NI_ENTRY (node_index, i)->cum_stats), 1, 1.0)))
	{
	  /* the key range of an index skip scan inner starts after the first column (qo_iss_join_start_col ()) */
	  return true;
	}

      for (t = bitset_iterate (&(index_entry->seg_equal_terms[0]), &iter); t != -1; t = bitset_next_member (&iter))
	{
	  if (QO_TERM_CLASS (QO_ENV_TERM (QO_NODE_ENV (node), t)) != QO_TC_DUMMY_JOIN)
	    {
	      return true;
	    }
	}
      for (t = bitset_iterate (&(index_entry->seg_other_terms[0]), &iter); t != -1; t = bitset_next_member (&iter))
	{
	  if (QO_TERM_CLASS (QO_ENV_TERM (QO_NODE_ENV (node), t)) != QO_TC_DUMMY_JOIN)
	    {
	      return true;
	    }
	}
    }

  return false;
}

/*
 * qo_examine_idx_join () -
 *   return:
 *   info(in):
 *   join_type(in):
 *   outer(in):
 *   inner(in):
 *   afj_terms(in):
 *   sarged_terms(in):
 *   pinned_subqueries(in):
 *   hash_terms(in): the mergeable terms of this join; a merge join or a hash join is made only from them
 *   idx_join_cand(out): the number of idx-join plans built for the hinted side (the inner, or the outer operand of a
 *                       right outer join, whose sides are swapped below), see qo_examine_correlated_index ()
 */
static int
qo_examine_idx_join (QO_INFO * info, JOIN_TYPE join_type, QO_INFO * outer, QO_INFO * inner, BITSET * afj_terms,
		     BITSET * sarged_terms, BITSET * pinned_subqueries, BITSET * hash_terms, int *idx_join_cand)
{
  int n = 0;
  QO_NODE *inner_node;

  /* check for right outer join; */
  if (join_type == JOIN_RIGHT)
    {
      if (bitset_cardinality (&(outer->nodes)) != 1)
	{			/* not single class spec */
	  /* inner of correlated index join should be plain class access */
	  goto exit;
	}

      inner_node = QO_ENV_NODE (outer->env, bitset_first_member (&(outer->nodes)));
      if (QO_NODE_HINT (inner_node) & PT_HINT_ORDERED)
	{
	  /* join hint: force join left-to-right; skip idx-join because, these are only support left outer join */
	  goto exit;
	}
    }
  else
    {
      inner_node = QO_ENV_NODE (inner->env, bitset_first_member (&(inner->nodes)));
    }

  /* inner is single class spec */
  if (QO_NODE_HINT (inner_node) & (PT_HINT_USE_IDX | PT_HINT_USE_NL))
    {
      /* join hint: force idx-join */
    }
  else if ((QO_NODE_HINT (inner_node) & PT_HINT_USE_MERGE)
	   && (!qo_lenient_join_hint (info->env) || !bitset_is_empty (hash_terms)))
    {
      /* join hint: force merge-join; skip idx-join.  A merge join is examined only when the join has a mergeable
       * term: on the lenient retry (qo_lenient_join_hint ()) a hint without one is ignored for this join, instead of
       * leaving the join without a plan, which fails the optimization and drops every hint of the query. */
      goto exit;
    }
  else if (!(QO_NODE_HINT (inner_node) & PT_HINT_NO_USE_HASH) && (QO_NODE_HINT (inner_node) & PT_HINT_USE_HASH)
	   && (!qo_lenient_join_hint (info->env) || qo_can_hash_terms (info->env, hash_terms)))
    {
      /* join hint: force hash-join; skip idx-join. On the lenient retry the hint is ignored for a join whose terms
       * qo_can_hash_terms () refuses, as USE_MERGE is for a join without a mergeable term */
      goto exit;
    }
  else
    {
      /* fall through */
    }

  /* check whether we can build a nested loop join with a correlated index scan. That is, is the inner term a scan of a
   * single node, and can this join term be used as an index with respect to that node? If so, we can build a special
   * kind of plan to exploit that.
   */
  if (join_type == JOIN_RIGHT)
    {
      /* if right outer join, select outer plan from the inner node and inner plan from the outer node, and do left
       * outer join
       */
      n = qo_examine_correlated_index (info, JOIN_LEFT, inner, outer, afj_terms, sarged_terms, pinned_subqueries,
				       idx_join_cand);
    }
  else
    {
      n = qo_examine_correlated_index (info, join_type, outer, inner, afj_terms, sarged_terms, pinned_subqueries,
				       idx_join_cand);
    }

exit:

  return n;
}

/*
 * qo_prepare_distinct_info () - for every SEMI JOIN inner that may be joined the other way round, build the info
 *      and the plan that read it once with the duplicates removed, and hang them on the planner
 *   return: nothing
 *   planner(in):
 *
 * Note: a SEMI JOIN returns an outer row once however many inner rows match it, which is why its inner is
 *       searched once per outer row and is kept behind the side it is joined to (QO_NODE_SEMI_ANTI_DEP_SET).  With
 *       one row left per distinct join value that reason is gone -- an ordinary join over those rows returns
 *       the same result -- and the inner may come first.  The join order search lets such an inner ahead of
 *       the side it depends on in that form only (qo_get_distinct_info_ahead ()); this is where the form is made
 *       ready, once, before the search starts.  It wins when reading the inner out once is cheaper than
 *       searching it for every outer row, a small or empty inner most plainly.  ANTI JOIN has no such form.
 *
 *       merge join a SEMI JOIN inner in that form only and never an ANTI JOIN inner, so USE_MERGE on a SEMI/ANTI JOIN
 *       inner left without it is dropped here: it would leave the node no plan.  USE_HASH stays: a hash join takes a
 *       SEMI/ANTI JOIN inner as it is.
 */
static void
qo_prepare_distinct_info (QO_PLANNER * planner)
{
  QO_ENV *env = planner->env;
  QO_NODE *node;
  QO_INFO *node_info, *distinct_info;
  QO_PLAN *node_plan, *distinct_plan;
  QO_TERM *term;
  QO_SEGMENT *seg;
  BITSET_ITERATOR si;
  double distinct_rows;
  bool ndv_known, eligible;
  int i, t, sg;

  if (planner->distinct_info == NULL)
    {
      return;
    }

  /* A hint that fixes the join order rules the other way round out -- the same thing qo_examine_nl_join () and
   * qo_examine_idx_join () do where they swap the two sides.  ORDERED and LEADING are read from the statement
   * because they hold for the whole query; only the hints that can differ per table are stamped on the node
   * (add_hint ()). */
  if (QO_ENV_PT_TREE (env)->info.query.q.select.hint & (PT_HINT_ORDERED | PT_HINT_LEADING))
    {
      goto exit;
    }

  for (i = 0; i < (signed) planner->N; i++)
    {
      node = &planner->node[i];
      if (QO_NODE_PT_JOIN_TYPE (node) != PT_JOIN_SEMI)
	{
	  continue;
	}

      /* Every condition joining this node to another must be an equality between plain columns, or there is no
       * key to remove the duplicates on.  The distinct-value counts of this node's side of those equalities say
       * how many rows are left; where they are missing, charge the file with every row the node holds, which is
       * the most the removal can leave and keeps an inner that is small or empty worth reading out. */
      distinct_rows = 1.0;
      ndv_known = true;
      eligible = true;
      for (t = 0; t < (signed) planner->T && eligible; t++)
	{
	  bool has_own_seg = false;

	  term = &planner->term[t];
	  if (!BITSET_MEMBER (QO_TERM_NODES (term), QO_NODE_IDX (node))
	      || bitset_cardinality (&(QO_TERM_NODES (term))) < 2)
	    {
	      continue;		/* a condition on this node alone stays on its scan */
	    }
	  /* qo_is_equi_join_term () wants a plain column on both sides.  QO_TERM_MERGEABLE_EDGE is not enough: it
	   * is set for any '=' (expr_is_mergable ()), so UPPER (t2.name) = UPPER (t1.name) carries it too, while
	   * the file removes duplicates by the column t2.name itself -- 'abc' and 'ABC' would both stay and an
	   * outer row would match twice.  Only a column equated as it is pins the file to one row per outer row, and
	   * only when both sides are of one type: compared in a wider type (INT as FLOAT) two of its values can be
	   * equal. */
	  if (QO_TERM_CLASS (term) != QO_TC_JOIN || !qo_is_equi_join_term (term)
	      || !pt_check_same_datatype (QO_ENV_PARSER (env), QO_TERM_PT_EXPR (term)->info.expr.arg1,
					  QO_TERM_PT_EXPR (term)->info.expr.arg2))
	    {
	      eligible = false;
	      break;
	    }

	  for (sg = bitset_iterate (&(QO_TERM_SEGS (term)), &si); sg != -1; sg = bitset_next_member (&si))
	    {
	      seg = QO_ENV_SEG (env, sg);
	      if (QO_NODE_IDX (QO_SEG_HEAD (seg)) != QO_NODE_IDX (node))
		{
		  continue;
		}
	      if (QO_SEG_INFO (seg) == NULL || QO_SEG_INFO (seg)->ndv <= 0)
		{
		  ndv_known = false;
		}
	      else
		{
		  distinct_rows *= (double) QO_SEG_INFO (seg)->ndv;
		}
	      has_own_seg = true;
	    }
	  if (!has_own_seg)
	    {
	      eligible = false;
	    }
	}
      if (!eligible)
	{
	  continue;
	}

      node_info = planner->node_info[QO_NODE_IDX (node)];
      node_plan = qo_find_best_plan_on_info (node_info, QO_UNORDERED, 1.0);
      if (node_plan == NULL)
	{
	  continue;
	}

      /* the columns are taken as independent, which can put the product above the rows there are to draw from */
      distinct_rows = MAX (1.0, ndv_known ? MIN (distinct_rows, node_info->cardinality) : node_info->cardinality);

      /* This side read with the duplicates removed holds fewer rows than the side itself, so it needs an info of
       * its own to say so and to own the plan that reads it that way.  node_info keeps the rows and the plans of
       * the side joined as a SEMI JOIN inner in the usual way, which every other use of the node still needs. */
      distinct_info =
	qo_alloc_info (planner, &(node_info->nodes), &(node_info->terms), &(node_info->eqclasses), distinct_rows,
		       node_info->total_rows);
      if (distinct_info == NULL)
	{
	  continue;
	}

      distinct_plan = qo_distinct_new (node_plan, distinct_info, QO_UNORDERED);
      if (distinct_plan == NULL)
	{
	  continue;
	}
      if (qo_check_planvec (&distinct_info->best_no_order, distinct_plan) != PLAN_COMP_GT)
	{
	  qo_plan_release (distinct_plan);
	  continue;
	}

      distinct_info->is_distinct = true;
      planner->distinct_info[QO_NODE_IDX (node)] = distinct_info;
    }

exit:
  for (i = 0; i < (signed) planner->N; i++)
    {
      node = &planner->node[i];
      if (QO_NODE_IS_SEMI_ANTI_JOIN (node) && planner->distinct_info[i] == NULL)
	{
	  QO_NODE_HINT (node) = (PT_HINT_ENUM) (QO_NODE_HINT (node) & ~PT_HINT_USE_MERGE);
	}
    }
}

/*
 * qo_get_distinct_info_ahead () - get a DISTINCT input for a SEMI node placed before its dependencies
 *   return: the node's DISTINCT info if needed and available, NULL otherwise
 *   planner(in):
 *   node(in): the node about to be placed
 *   visited_nodes(in): the nodes already placed before it
 *
 * Note: only a SEMI node with a DISTINCT alternative may precede its SEMI/ANTI dependencies, and only after all
 *       outer join nodes are placed and when no join method hint names the node. The other dependencies are checked by
 *       qo_node_can_be_placed (). When the SEMI/ANTI dependencies are already satisfied, qo_get_node_info ()
 *       returns node_info to retain ordinary SEMI execution.
 */
static QO_INFO *
qo_get_distinct_info_ahead (QO_PLANNER * planner, QO_NODE * node, BITSET * visited_nodes)
{
  QO_NODE *outer_node;
  PT_HINT_ENUM join_hint;
  int i;

  if (QO_NODE_PT_JOIN_TYPE (node) != PT_JOIN_SEMI || planner->distinct_info == NULL
      || bitset_subset (visited_nodes, &(QO_NODE_SEMI_ANTI_DEP_SET (node))))
    {
      return NULL;
    }

  /* a join method hint on the node says how to join it as the inner, which it is not when placed first.  On the
   * lenient retry a USE_IDX that no join order could apply is ignored here too (qo_lenient_join_hint ()). */
  join_hint = QO_NODE_HINT (node) & (PT_HINT_USE_NL | PT_HINT_USE_IDX | PT_HINT_USE_MERGE | PT_HINT_USE_HASH
				     | PT_HINT_NO_USE_HASH);
  if (join_hint == PT_HINT_USE_IDX && qo_lenient_join_hint (planner->env) && !qo_node_idx_join_possible (node))
    {
      join_hint = PT_HINT_NONE;
    }
  if (join_hint != PT_HINT_NONE)
    {
      return NULL;
    }

  /* an outer join node still to be placed has to come first: an ON term reading it, directly or through an INNER
   * JOIN node this node depends on, would be evaluated as that outer join's ON and keep its NULL-filled rows */
  for (i = 0; i < (signed) planner->N; i++)
    {
      outer_node = &planner->node[i];
      if (!BITSET_MEMBER (*visited_nodes, i) && QO_NODE_IS_OUTER_JOIN (outer_node))
	{
	  return NULL;
	}
    }

  return planner->distinct_info[QO_NODE_IDX (node)];
}

/*
 * qo_node_can_be_placed () - can the node be joined next to the nodes placed so far?
 *   return: bool
 *   planner(in):
 *   node(in): the node about to be placed
 *   visited_nodes(in): the nodes already placed; the node itself may be among them, as no node depends on itself
 *
 * Note: a node comes after the nodes it depends on (QO_NODE_DEP_SET), after the previous nodes of the outer joins
 *       it takes part in (QO_NODE_OUTER_DEP_SET) and after the nodes its SEMI/ANTI ON reads
 *       (QO_NODE_SEMI_ANTI_DEP_SET). Only the last is relaxed, for a SEMI node read with the duplicates removed.
 */
static bool
qo_node_can_be_placed (QO_PLANNER * planner, QO_NODE * node, BITSET * visited_nodes)
{
  if (!bitset_subset (visited_nodes, &(QO_NODE_DEP_SET (node)))
      || !bitset_subset (visited_nodes, &(QO_NODE_OUTER_DEP_SET (node))))
    {
      return false;
    }

  return bitset_subset (visited_nodes, &(QO_NODE_SEMI_ANTI_DEP_SET (node)))
    || qo_get_distinct_info_ahead (planner, node, visited_nodes) != NULL;
}

/*
 * qo_get_node_info () - get the info a node is joined with at its place in the join order
 *   return: the node's DISTINCT info when placed before its SEMI/ANTI dependencies, its node_info otherwise
 *   planner(in):
 *   node(in): the node about to be placed, or placed first
 *   visited_nodes(in): the nodes already placed
 */
static QO_INFO *
qo_get_node_info (QO_PLANNER * planner, QO_NODE * node, BITSET * visited_nodes)
{
  QO_INFO *info = qo_get_distinct_info_ahead (planner, node, visited_nodes);

  return (info != NULL) ? info : planner->node_info[QO_NODE_IDX (node)];
}

/*
 * qo_examine_nl_join () -
 *   return:
 *   info(in):
 *   join_type(in):
 *   outer(in):
 *   inner(in):
 *   nl_join_terms(in):
 *   duj_terms(in):
 *   afj_terms(in):
 *   sarged_terms(in):
 *   pinned_subqueries(in):
 *   idx_join_plan_n(in):
 *   idx_join_cand(in): the number of idx-join plans built for the hinted side (the inner, or the outer operand of a
 *                     right outer join); 0 when none, so that a USE_IDX hint on it cannot be applied to this join
 *   hash_terms(in): the mergeable terms of this join; a merge join or a hash join is made only from them
 */
static int
qo_examine_nl_join (QO_INFO * info, JOIN_TYPE join_type, QO_INFO * outer, QO_INFO * inner, BITSET * nl_join_terms,
		    BITSET * duj_terms, BITSET * afj_terms, BITSET * sarged_terms, BITSET * pinned_subqueries,
		    int idx_join_plan_n, int idx_join_cand, BITSET * hash_terms)
{
  int n = 0;
  QO_PLAN *outer_plan, *inner_plan;
  QO_NODE *inner_node;
  QO_INFO *inner_info;

  if (join_type == JOIN_RIGHT)
    {
      /* converse outer join type */
      join_type = JOIN_LEFT;

      if (bitset_intersects (sarged_terms, &(info->env->fake_terms)))
	{
	  goto exit;
	}

      {
	int t;
	QO_TERM *term;
	BITSET_ITERATOR iter;

	for (t = bitset_iterate (nl_join_terms, &iter); t != -1; t = bitset_next_member (&iter))
	  {
	    term = QO_ENV_TERM (info->env, t);
	    if (QO_TERM_CLASS (term) == QO_TC_DEP_LINK)
	      {
		goto exit;
	      }
	  }			/* for (t = ...) */
      }

      if (bitset_cardinality (&(outer->nodes)) == 1)
	{			/* single class spec */
	  inner_node = QO_ENV_NODE (outer->env, bitset_first_member (&(outer->nodes)));
	  if (QO_NODE_HINT (inner_node) & PT_HINT_ORDERED)
	    {
	      /* join hint: force join left-to-right; skip idx-join because, these are only support left outer join */
	      goto exit;
	    }

	  if (QO_NODE_HINT (inner_node) & PT_HINT_USE_NL)
	    {
	      /* join hint: force nl-join */
	    }
	  else if ((QO_NODE_HINT (inner_node) & PT_HINT_USE_IDX)
		   && (!qo_lenient_join_hint (info->env) || idx_join_cand > 0))
	    {
	      /* join hint: force idx-join; skip nl-join.  On the lenient retry a USE_IDX that no idx-join can be built
	       * for is ignored and the hints below decide, see qo_lenient_join_hint () */
	      goto exit;
	    }
	  else if ((QO_NODE_HINT (inner_node) & PT_HINT_USE_MERGE)
		   && (!qo_lenient_join_hint (info->env) || !bitset_is_empty (hash_terms)))
	    {
	      /* join hint: force merge-join; skip nl-join - unless ignored for a join without a mergeable term */
	      goto exit;
	    }
	  else if (!(QO_NODE_HINT (inner_node) & PT_HINT_NO_USE_HASH) && (QO_NODE_HINT (inner_node) & PT_HINT_USE_HASH)
		   && (!qo_lenient_join_hint (info->env) || qo_can_hash_terms (info->env, hash_terms)))
	    {
	      /* join hint: force hash-join; skip nl-join. On the lenient retry the hint is ignored for a join whose
	       * terms qo_can_hash_terms () refuses */
	      goto exit;
	    }
	  else
	    {
	      /* fall through */
	    }
	}
      else
	{
	  /* the side to be the inner is already a join: a hint applies to it when it names all of its tables, as in
	   * qo_examine_hash_join ().
	   *
	   * Only a hash join is forced from here, and only when qo_can_hash_terms () takes the terms. nl-join is kept
	   * for the other hints:
	   *   - idx-join needs a single class inner
	   *   - merge-join may not be possible for this join */
	  PT_HINT_ENUM hint = qo_join_hint_common_to_nodes (outer);

	  if (!(hint & (PT_HINT_NO_USE_HASH | PT_HINT_USE_NL)) && (hint & PT_HINT_USE_HASH)
	      && qo_can_hash_terms (info->env, hash_terms))
	    {
	      /* join hint: force hash-join; skip nl-join */
	      goto exit;
	    }
	}

      outer_plan = qo_find_best_plan_on_info (inner, QO_UNORDERED, 1.0);
      if (outer_plan == NULL)
	{
	  goto exit;
	}
      inner_info = outer;
      inner_plan = qo_find_best_nljoin_inner_plan_on_info (outer_plan, outer, join_type, idx_join_plan_n);
      if (inner_plan == NULL)
	{
	  goto outer_join_temp;
	}
    }
  else
    {
      /* At here, inner is single class spec */
      inner_node = QO_ENV_NODE (inner->env, bitset_first_member (&(inner->nodes)));
      if (QO_NODE_HINT (inner_node) & PT_HINT_USE_NL)
	{
	  /* join hint: force nl-join */
	}
      else if ((QO_NODE_HINT (inner_node) & PT_HINT_USE_IDX)
	       && (!qo_lenient_join_hint (info->env) || idx_join_cand > 0))
	{
	  /* join hint: force idx-join; skip nl-join.  On the lenient retry a USE_IDX that no idx-join can be built
	   * for is ignored and the hints below decide, see qo_lenient_join_hint () */
	  goto exit;
	}
      else if ((QO_NODE_HINT (inner_node) & PT_HINT_USE_MERGE)
	       && (!qo_lenient_join_hint (info->env) || !bitset_is_empty (hash_terms)))
	{
	  /* join hint: force merge-join; skip nl-join - unless ignored for a join without a mergeable term */
	  goto exit;
	}
      else if (!(QO_NODE_HINT (inner_node) & PT_HINT_NO_USE_HASH) && (QO_NODE_HINT (inner_node) & PT_HINT_USE_HASH)
	       && (!qo_lenient_join_hint (info->env) || qo_can_hash_terms (info->env, hash_terms)))
	{
	  /* join hint: force hash-join; skip nl-join. On the lenient retry the hint is ignored for a join whose terms
	   * qo_can_hash_terms () refuses */
	  goto exit;
	}
      else
	{
	  /* fall through */
	}

      outer_plan = qo_find_best_plan_on_info (outer, QO_UNORDERED, 1.0);
      if (outer_plan == NULL)
	{
	  goto exit;
	}
      inner_info = inner;
      inner_plan = qo_find_best_nljoin_inner_plan_on_info (outer_plan, inner, join_type, idx_join_plan_n);
      if (inner_plan == NULL)
	{
	  goto outer_join_temp;
	}
    }

#if 0				/* CHAINS_ONLY */
  /* If CHAINS_ONLY is defined, we want the optimizer constrained to produce only left-linear trees of joins, i.e., no
   * inner term can itself be a join or a follow.
   */

  if (inner_plan->plan_type != QO_PLANTYPE_SCAN)
    {
      if (inner_plan->plan_type == QO_PLANTYPE_SORT && inner_plan->order == QO_UNORDERED)
	{
	  /* inner has temporary list file plan; it's ok */
	  ;
	}
      else
	{
	  goto exit;
	}
    }
#endif /* CHAINS_ONLY */

#if 0				/* JOIN_FOLLOW_RESTRICTION */
  /* Under this restriction, we are not permitted to produce plans that have follow nodes sandwiched between joins.
   * Don't ask why.
   */

  if (outer_plan->plan_type == QO_PLANTYPE_FOLLOW && QO_PLAN_SUBJOINS (outer_plan))
    {
      goto exit;
    }
  if (inner_plan->plan_type == QO_PLANTYPE_FOLLOW && QO_PLAN_SUBJOINS (inner_plan))
    {
      goto exit;
    }
#endif /* JOIN_FOLLOW_RESTRICTION */

  /* look for the best nested loop solution we can find.  Since the subnodes are already keeping track of the
   * lowest-cost plan they have seen, we needn't do any search here to find the cheapest nested loop join we can
   * produce for this combination.
   */
  n =
    qo_check_plan_on_info (info,
			   qo_join_new (info, join_type, QO_JOINMETHOD_NL_JOIN, outer_plan, inner_plan, nl_join_terms,
					duj_terms, afj_terms, sarged_terms, pinned_subqueries, hash_terms));

  /* the cheapest outer may not drive a parallel block while a dearer one kept beside it does
   * (qo_plan_cmp_parallel_drive ()): try that one too, its inner probes being discounted */
  {
    QO_PLAN *par_outer_plan = qo_find_best_parallel_driving_plan_on_info (outer_plan->info);

    QO_PLAN *gby_outer_plan = qo_find_groupby_skip_outer_on_info (outer_plan->info);
    QO_INFO *inner_info = inner_plan->info;

    if (par_outer_plan != NULL && par_outer_plan != outer_plan)
      {
	inner_plan = qo_find_best_nljoin_inner_plan_on_info (par_outer_plan, inner_info, join_type, idx_join_plan_n);
	if (inner_plan != NULL)
	  {
	    n +=
	      qo_check_plan_on_info (info,
				     qo_join_new (info, join_type, QO_JOINMETHOD_NL_JOIN, par_outer_plan, inner_plan,
						  nl_join_terms, duj_terms, afj_terms, sarged_terms, pinned_subqueries,
						  hash_terms));
	  }
      }

    /* and from the outer kept to drive a GROUP BY skip (qo_plan_drives_groupby_skip_only ()) */
    if (gby_outer_plan != NULL && gby_outer_plan != outer_plan)
      {
	inner_plan = qo_find_best_nljoin_inner_plan_on_info (gby_outer_plan, inner_info, join_type, idx_join_plan_n);
	if (inner_plan != NULL)
	  {
	    n +=
	      qo_check_plan_on_info (info,
				     qo_join_new (info, join_type, QO_JOINMETHOD_NL_JOIN, gby_outer_plan, inner_plan,
						  nl_join_terms, duj_terms, afj_terms, sarged_terms, pinned_subqueries,
						  hash_terms));
	  }
      }
  }

outer_join_temp:
  /* an outer join inner of partitions walked per outer row (qo_join_new ()) reads, for each outer row, every
   * partition the row does not prune; the temp list of the inner, built once, stays a candidate for the cost to
   * choose (CBRD-27866). An idx-join of the inner (qo_generate_join_index_scan ()) keeps the sequential inners out
   * through idx_join_plan_n, even when that leaves no inner for the nl-join above, so the inner of the temp list is
   * looked up without it, as before the walk. */
  if (IS_OUTER_JOIN_TYPE (join_type))
    {
      QO_PLAN *temp_inner = qo_find_best_nljoin_inner_plan_on_info (outer_plan, inner_info, join_type, 0);

      if (temp_inner != NULL && temp_inner->plan_type == QO_PLANTYPE_SCAN
	  && QO_NODE_IS_CLASS_HIERARCHY (temp_inner->plan_un.scan.node)
	  && qo_nl_inner_partitions_walk_per_row (temp_inner->plan_un.scan.node))
	{
	  n +=
	    qo_check_plan_on_info (info,
				   qo_join_new (info, join_type, QO_JOINMETHOD_NL_JOIN, outer_plan,
						qo_sort_new (temp_inner, temp_inner->order, SORT_TEMP), nl_join_terms,
						duj_terms, afj_terms, sarged_terms, pinned_subqueries, hash_terms));
	}
    }

exit:

  return n;
}

/*
 * qo_examine_merge_join () -
 *   return:
 *   info(in):
 *   join_type(in):
 *   outer(in):
 *   inner(in):
 *   sm_join_terms(in):
 *   duj_terms(in):
 *   afj_terms(in):
 *   sarged_terms(in):
 *   pinned_subqueries(in):
 *   idx_join_cand(in): the number of idx-join plans built for the hinted side, see qo_examine_nl_join (); for a
 *                     right outer join that is the outer operand, not the inner whose hint is read here
 */
static int
qo_examine_merge_join (QO_INFO * info, JOIN_TYPE join_type, QO_INFO * outer, QO_INFO * inner, BITSET * sm_join_terms,
		       BITSET * duj_terms, BITSET * afj_terms, BITSET * sarged_terms, BITSET * pinned_subqueries,
		       int idx_join_cand)
{
  int n = 0;
  QO_PLAN *outer_plan, *inner_plan;
  QO_NODE *inner_node;
  QO_EQCLASS *order = QO_UNORDERED;
  int t;
  BITSET_ITERATOR iter;
  QO_TERM *term;
  BITSET empty_terms;
  bitset_init (&empty_terms, info->env);

  /* If any of the sarged terms are fake terms, we can't implement this join as a merge join, because the timing
   * assumptions required by the fake terms won't be satisfied.  Nested loops are the only joins that will work.
   */
  if (bitset_intersects (sarged_terms, &(info->env->fake_terms)))
    {
      goto exit;
    }

  /* examine ways of producing ordered results.  For each ordering, check whether the inner and outer subresults can be
   * produced in that order.  If so, check a merge join plan on that order.
   */
  for (t = bitset_iterate (sm_join_terms, &iter); t != -1; t = bitset_next_member (&iter))
    {
      term = QO_ENV_TERM (info->env, t);
      order = QO_TERM_EQCLASS (term);
      if (order != QO_UNORDERED)
	{
	  break;
	}
    }

  if (order == QO_UNORDERED)
    {
      goto exit;
    }

#ifdef OUTER_MERGE_JOIN_RESTRICTION
  if (IS_OUTER_JOIN_TYPE (join_type))
    {
      int node_idx;

      term = QO_ENV_TERM (info->env, bitset_first_member (sm_join_terms));
      node_idx = (join_type == JOIN_LEFT) ? QO_NODE_IDX (QO_TERM_HEAD (term)) : QO_NODE_IDX (QO_TERM_TAIL (term));
      for (t = bitset_iterate (duj_terms, &iter); t != -1; t = bitset_next_member (&iter))
	{
	  term = QO_ENV_TERM (info->env, t);
	  if (!BITSET_MEMBER (QO_TERM_NODES (term), node_idx))
	    {
	      goto exit;
	    }
	}
    }
#endif /* OUTER_MERGE_JOIN_RESTRICTION */

  /* At here, inner is single class spec */
  inner_node = QO_ENV_NODE (inner->env, bitset_first_member (&(inner->nodes)));

  if (QO_NODE_HINT (inner_node) & PT_HINT_USE_MERGE)
    {
      /* join hint: force m-join */
    }
  else if (QO_NODE_HINT (inner_node) & PT_HINT_USE_NL)
    {
      /* join hint: force nl-join; skip m-join */
      goto exit;
    }
  else if ((QO_NODE_HINT (inner_node) & PT_HINT_USE_IDX)
	   && (!qo_lenient_join_hint (info->env) || join_type == JOIN_RIGHT || idx_join_cand > 0))
    {
      /* join hint: force idx-join; skip m-join - unless, on the lenient retry, no idx-join can be built for the inner
       * (qo_examine_nl_join ()); then the hint is ignored and the checks below decide, as without it.  A right outer
       * join reads the hint of the other side for its idx-join, so it keeps skipping here. */
      goto exit;
    }
  else if (!(QO_NODE_HINT (inner_node) & PT_HINT_NO_USE_HASH) && (QO_NODE_HINT (inner_node) & PT_HINT_USE_HASH))
    {
      /* join hint: force hash-join; skip m-join */
      goto exit;
    }
  else if (!prm_get_bool_value (PRM_ID_OPTIMIZER_ENABLE_MERGE_JOIN))
    {
      /* optimizer prm: keep out m-join; */
      goto exit;
    }
  else
    {
      /* fall through */
    }

  outer_plan = qo_find_best_list_input_on_info (outer, order);
  if (outer_plan == NULL)
    {
      goto exit;
    }

  inner_plan = qo_find_best_list_input_on_info (inner, order);
  if (inner_plan == NULL)
    {
      goto exit;
    }

#ifdef CHAINS_ONLY
  /* If CHAINS_ONLY is defined, we want the optimizer constrained to produce only left-linear trees of joins, i.e., no
   * inner term can itself be a join or a follow.
   */

  if (inner_plan->plan_type != QO_PLANTYPE_SCAN)
    {
      if (inner_plan->plan_type == QO_PLANTYPE_SORT && inner_plan->order == QO_UNORDERED)
	{
	  /* inner has temporary list file plan; it's ok */
	  ;
	}
      else
	{
	  goto exit;
	}
    }
#endif /* CHAINS_ONLY */

#if 0				/* JOIN_FOLLOW_RESTRICTION */
  /* Under this restriction, we are not permitted to produce plans that have follow nodes sandwiched between joins.
   * Don't ask why.
   */

  if (outer_plan->plan_type == QO_PLANTYPE_FOLLOW && QO_PLAN_SUBJOINS (outer_plan))
    {
      goto exit;
    }
  if (inner_plan->plan_type == QO_PLANTYPE_FOLLOW && QO_PLAN_SUBJOINS (inner_plan))
    {
      goto exit;
    }
#endif /* JOIN_FOLLOW_RESTRICTION */

  n =
    qo_check_plan_on_info (info,
			   qo_join_new (info, join_type, QO_JOINMETHOD_MERGE_JOIN, outer_plan, inner_plan,
					sm_join_terms, duj_terms, afj_terms, sarged_terms, pinned_subqueries,
					&empty_terms));

  /* another join column may lead an index that delivers all join columns; the merge then follows its key order */
  if (bitset_cardinality (sm_join_terms) > 1 && qo_mjoin_terms_are_names (info->env, sm_join_terms))
    {
      QO_EQCLASS *other_order;
      BITSET_ITERATOR iter2;
      int t2, term_order[QO_MJOIN_MAX_SORT_TERMS], term_cnt;
      bool sort_uncharged, seen;

      for (t = bitset_iterate (sm_join_terms, &iter); t != -1; t = bitset_next_member (&iter))
	{
	  other_order = QO_TERM_EQCLASS (QO_ENV_TERM (info->env, t));
	  if (other_order == QO_UNORDERED || other_order == order)
	    {
	      continue;
	    }

	  seen = false;
	  for (t2 = bitset_iterate (sm_join_terms, &iter2); t2 != -1 && t2 < t; t2 = bitset_next_member (&iter2))
	    {
	      seen = seen || (QO_TERM_EQCLASS (QO_ENV_TERM (info->env, t2)) == other_order);
	    }
	  if (seen)
	    {
	      continue;
	    }

	  outer_plan = qo_find_best_list_input_on_info (outer, other_order);
	  inner_plan = qo_find_best_list_input_on_info (inner, other_order);
	  if (outer_plan == NULL || inner_plan == NULL)
	    {
	      continue;
	    }

	  /* without an input read as is, the merge would sort by the first join term, not by this order */
	  if (!qo_mjoin_input_sorted (outer_plan, other_order, sm_join_terms, &sort_uncharged, term_order, &term_cnt)
	      && !qo_mjoin_input_sorted (inner_plan, other_order, sm_join_terms, &sort_uncharged, term_order,
					 &term_cnt))
	    {
	      continue;
	    }

	  n +=
	    qo_check_plan_on_info (info,
				   qo_join_new (info, join_type, QO_JOINMETHOD_MERGE_JOIN, outer_plan, inner_plan,
						sm_join_terms, duj_terms, afj_terms, sarged_terms, pinned_subqueries,
						&empty_terms));
	}
    }

exit:

  return n;
}

/*
 * qo_examine_hash_join () -
 *   return:
 *   info(in):
 *   join_type(in):
 *   outer(in):
 *   inner(in):
 *   hash_join_terms(in):
 *   duj_terms(in):
 *   afj_terms(in):
 *   sarged_terms(in):
 *   pinned_subqueries(in):
 *   idx_join_cand(in): the number of idx-join plans the hinted side could be built into; 0 when a USE_IDX hint on it
 *		       cannot be applied to this join, see qo_examine_nl_join ()
 */
static int
qo_examine_hash_join (QO_INFO * info, JOIN_TYPE join_type, QO_INFO * outer, QO_INFO * inner, BITSET * hash_join_terms,
		      BITSET * duj_terms, BITSET * afj_terms, BITSET * sarged_terms, BITSET * pinned_subqueries,
		      int idx_join_cand)
{
  QO_PLAN *outer_plan, *inner_plan;
  QO_NODE *inner_node;
  PT_HINT_ENUM hint;
  QO_TERM *term;
  BITSET_ITERATOR bitset_iter;
  int bitset_index;
  int n = 0;

  UINT64 mem_limit = prm_get_bigint_value (PRM_ID_MAX_HASH_LIST_SCAN_SIZE);
  if (mem_limit <= 0)
    {
      goto exit;		/* give up */
    }

  /* If any of the sarged terms are fake terms, we can't implement this join as a merge join, because the timing
   * assumptions required by the fake terms won't be satisfied.  Nested loops are the only joins that will work.
   */
  if (bitset_intersects (sarged_terms, &info->env->fake_terms))
    {
      goto exit;
    }

  /* A query using a predicate for an oid is rewritten as a path join query.  The path join query is executed
   * as a left outer join, so if the path join query is not executed with a follow plan, results with NULL values
   * are retrieved even if the join predicate is not satisfied.
   * 
   *   e.g. drop table if exists t;
   *        create table t (c int) dont_reuse_oid;
   *        insert into t values (1);
   *        select dual into :dummy_oid from dual limit 1;
   * 
   *        select * from t where t = :dummy_oid;
   *
   *        -- rewritten query
   *        select dt_1.da_2.t.c from table({:dummy_oid}) dt_1 (da_2)
   * 
   *        -- Query plan: follow
   *        There are no results.
   *        0 row selected.
   *
   *        -- Query plan: hash-join (left outer join)
   *        c1: NULL
   *        1 row selected.
   * 
   * This code prevents the path join query from being executed as a hash join plan rather than as a follow plan.
   */
  for (bitset_index = bitset_iterate (hash_join_terms, &bitset_iter); bitset_index != -1;
       bitset_index = bitset_next_member (&bitset_iter))
    {
      term = QO_ENV_TERM (info->env, bitset_index);
      if (QO_IS_PATH_TERM (term) && QO_TERM_JOIN_TYPE (term) != JOIN_INNER)
	{
	  goto exit;		/* give up */
	}
    }

  if (!qo_can_hash_terms (info->env, hash_join_terms))
    {
      goto exit;		/* give up */
    }

  /* inner_node is the single-class inner used for the checks below. */
  inner_node = QO_ENV_NODE (inner->env, bitset_first_member (&(inner->nodes)));

  /* The parser rejects a subquery in an ON clause, but view merging can bring one in.
   * A hash outer/semi/anti join decides each outer row by its probe, which cannot run the subquery,
   * so leave such a join to nested loops. */
  if (IS_OUTER_JOIN_TYPE (join_type) || QO_NODE_IS_SEMI_ANTI_JOIN (inner_node))
    {
      bool has_subquery;

      /* sarged_terms holds every term of this join, ON clause terms included (a semi join's are nowhere else) */
      for (bitset_index = bitset_iterate (sarged_terms, &bitset_iter); bitset_index != -1;
	   bitset_index = bitset_next_member (&bitset_iter))
	{
	  term = QO_ENV_TERM (info->env, bitset_index);
	  if (!QO_ON_COND_TERM (term))
	    {
	      continue;
	    }

	  /* QO_TERM_SUBQUERIES holds only correlated ones; walk the term for uncorrelated ones too. */
	  has_subquery = !bitset_is_empty (&(QO_TERM_SUBQUERIES (term)));
	  if (!has_subquery && QO_TERM_PT_EXPR (term) != NULL)
	    {
	      (void) parser_walk_tree (QO_ENV_PARSER (info->env), QO_TERM_PT_EXPR (term), pt_check_subquery_pre, NULL,
				       pt_check_subquery_post, &has_subquery);
	    }
	  if (has_subquery)
	    {
	      goto exit;	/* give up */
	    }
	}
    }

  /* Read the join-method hint of the side that is the inner.  A right outer join is made as a
   * left outer join with the sides swapped, so its hinted side is the 'outer' operand - as in
   * qo_examine_idx_join / qo_examine_nl_join.  When that side is already a join, a hint applies
   * when it names all of its tables (a hint without a table is on every node). */
  if (join_type == JOIN_RIGHT)
    {
      hint = qo_join_hint_common_to_nodes (outer);
    }
  else
    {
      hint = QO_NODE_HINT (inner_node);
    }

  if (hint & PT_HINT_NO_USE_HASH)
    {
      /* join hint: disable hash-join */
      goto exit;
    }
  else if (hint & PT_HINT_USE_HASH)
    {
      /* join hint: force hash-join */
    }
  else if (hint & (PT_HINT_USE_NL | PT_HINT_USE_MERGE))
    {
      /* join hint: force nl-join, m-join; skip hash-join */
      goto exit;
    }
  else if ((hint & PT_HINT_USE_IDX) && (!qo_lenient_join_hint (info->env) || idx_join_cand > 0))
    {
      /* join hint: force idx-join; skip hash-join - unless, on the lenient retry, no idx-join can be built for the
       * hinted side (qo_examine_nl_join ()) */
      goto exit;
    }
  else
    {
      /* fall through */
    }

  /* Check if a click counter is set. */
  if (QO_ENV_PT_TREE (info->env)->flag.is_click_counter)
    {
      goto exit;		/* give up */
    }

  outer_plan = qo_find_best_list_input_on_info (outer, QO_UNORDERED);
  if (outer_plan == NULL)
    {
      goto exit;
    }

  inner_plan = qo_find_best_list_input_on_info (inner, QO_UNORDERED);
  if (inner_plan == NULL)
    {
      goto exit;
    }

  n =
    qo_check_plan_on_info (info,
			   qo_join_new (info, join_type, QO_JOINMETHOD_HASH_JOIN, outer_plan, inner_plan,
					hash_join_terms, duj_terms, afj_terms, sarged_terms, pinned_subqueries,
					hash_join_terms));

exit:
  return n;
}

/*
 * qo_can_hash_terms () - CBRD-28060: whether a hash join can be made of a join's terms: there is a term, and the
 *   operands of every term hash alike whenever the term's comparison finds them equal
 *   return: false for no term, or a term not known to hash alike
 *   env(in): the optimizer environment
 *   terms(in): the mergeable terms of a join
 *
 * Behavior:
 *   A join with a term not known to hash alike gets no hash join plan.
 *
 * Method:
 *   A term hashes alike when it has QO_TERM_HASHABLE, which qo_classify_hashable_terms () sets before the join
 *   enumeration.
 */
static bool
qo_can_hash_terms (QO_ENV * env, BITSET * terms)
{
  BITSET_ITERATOR iter;

  if (bitset_is_empty (terms))
    {
      return false;
    }

  for (int t = bitset_iterate (terms, &iter); t != -1; t = bitset_next_member (&iter))
    {
      if (!QO_TERM_IS_FLAGED (QO_ENV_TERM (env, t), QO_TERM_HASHABLE))
	{
	  return false;
	}
    }
  return true;
}

/*
 * qo_is_hashable_expr () - CBRD-28060: whether the operands of a hash join term hash alike whenever the term's
 *   comparison finds them equal
 *   return: false for a term not known to hash alike
 *   parser(in): the parser context
 *   expr(in): the expression of a mergeable term (QO_TERM_MERGEABLE_EDGE)
 *
 * Behavior:
 *   - The operands hash alike as they are or in the common domain both convert to (domain_hashable_resolve ()).
 *   - A term with an operand of a type the bound values fix (DB_TYPE_VARIABLE) is taken unless an operand has a
 *     collection type.
 */
bool
qo_is_hashable_expr (PARSER_CONTEXT * parser, PT_NODE * expr)
{
  /* a hash join term is an equi-join term or a path term: a comparison of two operands */
  if (unlikely (expr == NULL || expr->node_type != PT_EXPR || expr->info.expr.arg1 == NULL
		|| expr->info.expr.arg2 == NULL))
    {
      assert (false);
      return false;
    }

  PT_NODE *left_part = expr->info.expr.arg1;
  PT_NODE *right_part = pt_eq_right_part (expr);

  /* an OBJECT's values are OIDs on the server */
  const TP_DOMAIN *domain[2] = {
    domain_key_value_domain (pt_xasl_node_to_domain (parser, left_part)),
    domain_key_value_domain (pt_xasl_node_to_domain (parser, right_part))
  };
  if (domain[0] == NULL || domain[1] == NULL)
    {
      /* no domain made (pt_xasl_node_to_domain () has set the error): nothing says that they hash alike */
      return false;
    }

  if (TP_DOMAIN_TYPE (domain[0]) == DB_TYPE_VARIABLE || TP_DOMAIN_TYPE (domain[1]) == DB_TYPE_VARIABLE)
    {
      /* a type the bound values fix (an expression of a host variable):
       *   - XASL generation fixes a scalar type before it decides the key pair (domain_decide_hash_join_key ())
       *   - it does not fix the element domain of a collection (h1.mv - ? = h2.mv), so a term with an operand of a
       *     collection type is not known to hash alike */
      bool has_collection = false;

      (void) parser_walk_tree (parser, left_part, qo_skip_subquery, NULL, qo_check_collection_type, &has_collection);
      (void) parser_walk_tree (parser, right_part, qo_skip_subquery, NULL, qo_check_collection_type, &has_collection);
      if (has_collection)
	{
	  return false;
	}
      return true;
    }

  const TP_DOMAIN *common;
  if (!domain_hashable_resolve (domain[0], domain[1], &common))
    {
      return false;
    }

  return true;
}

/*
 * qo_check_collection_type () - find a node of a collection type (SET, MULTISET, SEQUENCE)
 *   return: tree, the visited node unchanged
 *   parser(in): the parser context
 *   tree(in): the node the walk visits
 *   arg(in/out): bool *, set when such a node is found
 *   continue_walk(in/out): PT_STOP_WALK once such a node is found
 */
static PT_NODE *
qo_check_collection_type (PARSER_CONTEXT * parser, PT_NODE * tree, void *arg, int *continue_walk)
{
  if (PT_IS_COLLECTION_TYPE (tree->type_enum))
    {
      *(bool *) arg = true;
      *continue_walk = PT_STOP_WALK;
    }

  return tree;
}

/*
 * qo_examine_correlated_index () -
 *   return: int
 *   info(in): The info node to be corresponding to the join being investigated
 *   join_type(in):
 *   outer(in): The info node for the outer join operand
 *   inner(in): The info node for the inner join operand
 *   afj_terms(in): The term being used to join the operands
 *   sarged_terms(in): The residual terms to be evaluated at this level of
 *		       the plan tree
 *   pinned_subqueries(in): The subqueries to be pinned to plans at this node
 *   idx_join_cand(out): The number of idx-join plans built here, whether or not they were kept; 0 means no idx-join
 *			 can be built, so a USE_IDX hint on the inner cannot be applied to this join
 *
 * Note: Check whether we can build a nested loop join that implements
 *		the join term as a correlated index on the inner term.
 *		Operationally, such a join looks something like
 *
 *			for (every record in the outer term)
 *			{
 *			    parameterize join term with values
 *				from outer record;
 *			    do index scan on inner node;
 *			    for (every record in inner scan)
 *			    {
 *				join outer and inner records;
 *			    }
 *			}
 */
static int
qo_examine_correlated_index (QO_INFO * info, JOIN_TYPE join_type, QO_INFO * outer, QO_INFO * inner, BITSET * afj_terms,
			     BITSET * sarged_terms, BITSET * pinned_subqueries, int *idx_join_cand)
{
  QO_NODE *nodep;
  QO_NODE_INDEX *node_indexp;
  QO_NODE_INDEX_ENTRY *ni_entryp;
  QO_INDEX_ENTRY *index_entryp;
  QO_PLAN *outer_plan, *par_outer_plan, *gby_outer_plan, *limit_outer_plan;
  int i, n = 0;
  BITSET_ITERATOR iter;
  int t;
  QO_TERM *termp;
  int num_only_args;
  BITSET indexable_terms;

  /* outer plan */
  outer_plan = qo_find_best_plan_on_info (outer, QO_UNORDERED, 1.0);
  if (outer_plan == NULL)
    {
      return 0;
    }

  /* also join from the cheapest outer that drives a parallel block, when that is not the best
   * (qo_plan_cmp_parallel_drive ()): its index probes are discounted */
  par_outer_plan = qo_find_best_parallel_driving_plan_on_info (outer);
  if (par_outer_plan == outer_plan)
    {
      par_outer_plan = NULL;
    }

  /* and from the outer kept to drive a GROUP BY skip (qo_plan_drives_groupby_skip_only ()) */
  gby_outer_plan = qo_find_groupby_skip_outer_on_info (outer);
  if (gby_outer_plan == outer_plan)
    {
      gby_outer_plan = NULL;
    }

  /* and from the outer kept to stop at a LIMIT without ORDER BY (qo_plan_drives_limit_only ()) */
  limit_outer_plan = outer->limit_drive_plan;

#if 0				/* JOIN_FOLLOW_RESTRICTION */
  /* Under this restriction, we are not permitted to produce plans that have follow nodes sandwiched between joins.
   * Don't ask why.
   */

  if (outer_plan->plan_type == QO_PLANTYPE_FOLLOW && QO_PLAN_SUBJOINS (outer_plan))
    {
      return 0;
    }
#endif /* JOIN_FOLLOW_RESTRICTION */

  /* inner node and its indexes */
  nodep = &info->planner->node[bitset_first_member (&(inner->nodes))];
  node_indexp = QO_NODE_INDEXES (nodep);
  if (node_indexp == NULL)
    {
      /* inner does not have any usable index */
      return 0;
    }

  bitset_init (&indexable_terms, info->env);

  /* We're interested in all of the terms so combine 'join_term' and 'sarged_terms' together. */
  if (IS_OUTER_JOIN_TYPE (join_type))
    {
      for (t = bitset_iterate (sarged_terms, &iter); t != -1; t = bitset_next_member (&iter))
	{

	  termp = QO_ENV_TERM (QO_NODE_ENV (nodep), t);

	  if (QO_TERM_CLASS (termp) == QO_TC_AFTER_JOIN)
	    {
	      /* exclude after-join term in 'sarged_terms' */
	      continue;
	    }

	  bitset_add (&indexable_terms, t);
	}
    }
  else
    {
      bitset_union (&indexable_terms, sarged_terms);
    }

  /* finally, combine inner plan's 'sarg term' together */
  bitset_union (&indexable_terms, &(QO_NODE_SARGS (nodep)));

  num_only_args = 0;		/* init */

  /* Iterate through the indexes attached to this node and look for ones which are a subset of the terms that we're
   * interested in. For each applicable index, register a plans and compute the cost.
   */
  for (i = 0; i < QO_NI_N (node_indexp); i++)
    {
      /* pointer to QO_NODE_INDEX_ENTRY structure */
      ni_entryp = QO_NI_ENTRY (node_indexp, i);
      /* pointer to QO_INDEX_ENTRY structure */
      index_entryp = (ni_entryp)->head;
      if (index_entryp->force < 0)
	{
	  continue;		/* is disabled index; skip and go ahead */
	}

      /* the index has terms which are a subset of the terms that we're interested in */
      if (bitset_intersects (&indexable_terms, &(index_entryp->terms)))
	{
	  if (!bitset_intersects (sarged_terms, &(index_entryp->terms)))
	    {
	      /* there is not join-edge, only inner sargs */
	      num_only_args++;
	      continue;
	    }

	  /* generate join index scan using 'ni_entryp' */
	  n +=
	    qo_generate_join_index_scan (info, join_type, outer_plan, inner, nodep, ni_entryp, &indexable_terms,
					 afj_terms, sarged_terms, pinned_subqueries, idx_join_cand);
	  if (par_outer_plan != NULL)
	    {
	      n +=
		qo_generate_join_index_scan (info, join_type, par_outer_plan, inner, nodep, ni_entryp,
					     &indexable_terms, afj_terms, sarged_terms, pinned_subqueries,
					     idx_join_cand);
	    }
	  if (gby_outer_plan != NULL)
	    {
	      n +=
		qo_generate_join_index_scan (info, join_type, gby_outer_plan, inner, nodep, ni_entryp,
					     &indexable_terms, afj_terms, sarged_terms, pinned_subqueries,
					     idx_join_cand);
	    }
	  if (limit_outer_plan != NULL)
	    {
	      n +=
		qo_generate_join_index_scan (info, join_type, limit_outer_plan, inner, nodep, ni_entryp,
					     &indexable_terms, afj_terms, sarged_terms, pinned_subqueries,
					     idx_join_cand);
	    }
	}
    }

  if (QO_NODE_HINT (nodep) & PT_HINT_USE_IDX)
    {
      /* join hint: force idx-join */
      if (n == 0 && num_only_args)
	{			/* not found 'idx-join' plan */
	  /* Re-Iterate */
	  for (i = 0; i < QO_NI_N (node_indexp); i++)
	    {
	      /* pointer to QO_NODE_INDEX_ENTRY structure */
	      ni_entryp = QO_NI_ENTRY (node_indexp, i);
	      /* pointer to QO_INDEX_ENTRY structure */
	      index_entryp = (ni_entryp)->head;
	      if (index_entryp->force < 0)
		{
		  continue;	/* is disabled index; skip and go ahead */
		}

	      /* the index has terms which are a subset of the terms that we're intersted in */
	      if (bitset_intersects (&indexable_terms, &(index_entryp->terms)))
		{
		  if (bitset_intersects (sarged_terms, &(index_entryp->terms)))
		    {
		      /* there is join-edge; already examined */
		      continue;
		    }

		  /* generate join index scan using 'ni_entryp' */
		  n +=
		    qo_generate_join_index_scan (info, join_type, outer_plan, inner, nodep, ni_entryp, &indexable_terms,
						 afj_terms, sarged_terms, pinned_subqueries, idx_join_cand);
		  if (par_outer_plan != NULL)
		    {
		      n +=
			qo_generate_join_index_scan (info, join_type, par_outer_plan, inner, nodep, ni_entryp,
						     &indexable_terms, afj_terms, sarged_terms, pinned_subqueries,
						     idx_join_cand);
		    }
		  if (gby_outer_plan != NULL)
		    {
		      n +=
			qo_generate_join_index_scan (info, join_type, gby_outer_plan, inner, nodep, ni_entryp,
						     &indexable_terms, afj_terms, sarged_terms, pinned_subqueries,
						     idx_join_cand);
		    }
		  if (limit_outer_plan != NULL)
		    {
		      n +=
			qo_generate_join_index_scan (info, join_type, limit_outer_plan, inner, nodep, ni_entryp,
						     &indexable_terms, afj_terms, sarged_terms, pinned_subqueries,
						     idx_join_cand);
		    }
		}
	    }
	}
    }

  bitset_delset (&indexable_terms);

  return n;
}

/*
 * qo_examine_follow () -
 *   return:
 *   info(in):
 *   path_term(in):
 *   head_info(in):
 *   sarged_terms(in):
 *   pinned_subqueries(in):
 */
static int
qo_examine_follow (QO_INFO * info, QO_TERM * path_term, QO_INFO * head_info, BITSET * sarged_terms,
		   BITSET * pinned_subqueries)
{
  PT_NODE *entity_spec;
  QO_PLAN *head_plan;
  /*
   * Examine the feasibility of a follow plan implementation for this
   * edge.  Don't build follow plans if the tail of the path is an rdb
   * proxy; these things *have* to be implemented via joins.
   */
  entity_spec = path_term->tail->entity_spec;
  if (entity_spec->info.spec.flat_entity_list == NULL)
    {
      return 0;
    }

  head_plan = qo_find_best_plan_on_info (head_info, QO_UNORDERED, 1.0);
  if (head_plan == NULL)
    {
      return 0;
    }

  return qo_check_plan_on_info (info, qo_follow_new (info, head_plan, path_term, sarged_terms, pinned_subqueries));

}

/*
 * qo_compute_projected_segs () -
 *   return:
 *   planner(in):
 *   nodes(in):
 *   terms(in):
 *   projected(in):
 */
static void
qo_compute_projected_segs (QO_PLANNER * planner, BITSET * nodes, BITSET * terms, BITSET * projected)
{
  /*
   * Figure out which of the attributes of the nodes joined by the
   * terms in 'terms' need to be projected out of the join in order to
   * satisfy the needs of higher-level plans.  An attribute will need
   * to preserved if it is to be produced as part of the final result
   * or if it is needed to compute some term that isn't included in
   * 'terms'.
   */

  BITSET required;
  int i;
  QO_TERM *term;

  BITSET_CLEAR (*projected);
  bitset_init (&required, planner->env);
  bitset_assign (&required, &(planner->final_segs));

  for (i = 0; i < (signed) planner->T; i++)
    {
      if (!BITSET_MEMBER (*terms, i))
	{
	  term = &planner->term[i];
	  bitset_union (&required, &(QO_TERM_SEGS (term)));
	}
    }

  for (i = 0; i < (signed) planner->N; ++i)
    {
      if (BITSET_MEMBER (*nodes, i))
	bitset_union (projected, &(QO_NODE_SEGS (&planner->node[i])));
    }

  bitset_intersect (projected, &required);
  bitset_delset (&required);
}

/*
 * qo_compute_projected_size () -
 *   return:
 *   planner(in):
 *   segset(in):
 */
static int
qo_compute_projected_size (QO_PLANNER * planner, BITSET * segset)
{
  BITSET_ITERATOR si;
  int i;
  int size;

  /*
   * 8 bytes overhead per record.
   */
  size = 8;

  for (i = bitset_iterate (segset, &si); i != -1; i = bitset_next_member (&si))
    {
      /*
       * Four bytes overhead for each field.
       */
      size += qo_seg_width (QO_ENV_SEG (planner->env, i)) + 4;
    }

  return size;
}

/*
 * qo_dump_info () -
 *   return:
 *   info(in):
 *   f(in):
 */
static void
qo_dump_info (QO_INFO * info, FILE * f)
{
  /*
   * Dump the contents of this node for debugging scrutiny.
   */

  int i;

  fputs ("  projected segments: ", f);
  bitset_print (&(info->projected_segs), f);
  fputs ("\n", f);

  fputs ("  best: ", f);
  if (info->best_no_order.nplans > 0)
    {
      qo_dump_planvec (&info->best_no_order, f, -8);
    }
  else
    {
      fputs ("(empty)\n\n", f);
    }

  if (info->planvec)
    {
      for (i = 0; i < (signed) info->planner->EQ; ++i)
	{
	  if (info->planvec[i].nplans > 0)
	    {
	      char buf[20];

	      sprintf (buf, "[%d]: ", i);
	      fprintf (f, "%8s", buf);
	      qo_dump_planvec (&info->planvec[i], f, -8);
	    }
	}
    }
}

/*
 * qo_info_stats () -
 *   return:
 *   f(in):
 */
void
qo_info_stats (FILE * f)
{
  fprintf (f, "%d/%d info nodes allocated/deallocated\n", infos_allocated, infos_deallocated);
}

/*
 * qo_alloc_planner () -
 *   return:
 *   env(in):
 */
static QO_PLANNER *
qo_alloc_planner (QO_ENV * env)
{
  int i;
  QO_PLANNER *planner;

  planner = (QO_PLANNER *) malloc (sizeof (QO_PLANNER));
  if (planner == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (QO_PLANNER));
      return NULL;
    }

  env->planner = planner;

  planner->env = env;
  planner->node = env->nodes;
  planner->N = env->nnodes;
  planner->E = env->nedges;
  planner->M = 0;		/* later, set in qo_search_planner() */
  if (planner->N < 32)
    {
      planner->node_mask = (unsigned long) ((unsigned int) (1 << planner->N) - 1);
    }
  else
    {
      planner->node_mask = (unsigned long) DB_UINT32_MAX;
    }
  planner->join_unit = 0;
  planner->term = env->terms;
  planner->T = env->nterms;
  planner->segment = env->segs;
  planner->S = env->nsegs;
  planner->eqclass = env->eqclasses;
  planner->EQ = env->neqclasses;
  planner->subqueries = env->subqueries;
  planner->Q = env->nsubqueries;
  planner->P = env->npartitions;
  planner->partition = env->partitions;

  bitset_init (&(planner->final_segs), env);
  bitset_assign (&(planner->final_segs), &(env->final_segs));
  bitset_init (&(planner->all_subqueries), env);
  for (i = 0; i < (signed) planner->Q; ++i)
    bitset_add (&(planner->all_subqueries), i);

  planner->node_info = NULL;
  planner->distinct_info = NULL;
  planner->join_info = NULL;
  planner->best_info = NULL;
  planner->cp_info = NULL;
  planner->bitmap_heap_allowed = 0;
  planner->bitmap_heap_twin = false;
  planner->bitmap_heap_pass = false;

  planner->info_list = NULL;

  planner->cleanup_needed = true;
  planner->can_apply_limit_card = qo_can_apply_limit_card (env);
  planner->groupby_limit_groups = qo_groupby_limit_groups (env);
  planner->orderby_limit_fraction = qo_orderby_limit_fraction (env);
  planner->unordered_limit_fraction = qo_unordered_limit_fraction (env, planner->can_apply_limit_card);
  planner->limit_drive_costing = false;
  planner->sort_limit_costing = false;

  return planner;
}

/*
 * qo_planner_free () -
 *   return:
 *   planner(in):
 */
void
qo_planner_free (QO_PLANNER * planner)
{
  if (planner->cleanup_needed)
    qo_clean_planner (planner);

  qo_plan_del_ref (planner->worst_plan);

  if (planner->info_list)
    {
      QO_INFO *info, *next_info;

      for (info = planner->info_list; info; info = next_info)
	{
	  next_info = info->next;	/* save next link */
	  qo_free_info (info);
	}
    }

  if (planner->node_info)
    {
      free_and_init (planner->node_info);
    }

  if (planner->distinct_info)
    {
      free_and_init (planner->distinct_info);
    }

  if (planner->join_info)
    {
      free_and_init (planner->join_info);
    }

  if (planner->cp_info)
    {
      free_and_init (planner->cp_info);
    }

  free_and_init (planner);
}

/*
 * qo_dump_planner_info () -
 *   return:
 *   planner(in):
 *   partition(in):
 *   f(in):
 */
static void
qo_dump_planner_info (QO_PLANNER * planner, QO_PARTITION * partition, FILE * f)
{
  int i, M;
  QO_INFO *info;
  int t;
  BITSET_ITERATOR iter;
  const char *prefix;

  fputs ("\nNode info maps:\n", f);
  for (i = 0; i < (signed) planner->N; i++)
    {
      if (BITSET_MEMBER (QO_PARTITION_NODES (partition), i))
	{
	  info = planner->node_info[i];
	  if (info && !info->detached)
	    {
	      fprintf (f, "node_info[%d]:\n", i);
	      qo_dump_info (info, f);
	    }
	}
    }

  if (!bitset_is_empty (&(QO_PARTITION_EDGES (partition))))
    {
      fputs ("\nJoin info maps:\n", f);
      /* in current implementation, join_info[0..2] does not used */
      i = QO_PARTITION_M_OFFSET (partition);
      M = i + QO_JOIN_INFO_SIZE (partition);
      for (i = i + 3; i < M; i++)
	{
	  info = planner->join_info[i];
	  if (info && !info->detached)
	    {
	      fputs ("join_info[", f);
	      prefix = "";	/* init */
	      for (t = bitset_iterate (&(info->nodes), &iter); t != -1; t = bitset_next_member (&iter))
		{
		  fprintf (f, "%s%d", prefix, QO_NODE_IDX (QO_ENV_NODE (planner->env, t)));
		  prefix = ",";
		}
	      fputs ("]:\n", f);
	      qo_dump_info (info, f);
	    }
	}
    }
}

/*
 * qo_get_term_hit_prob () -
 *   return: true if the NDVs of both join keys are known, false otherwise
 *
 * hit_prob = min(1, ndv(tail after its filters) / ndv(head))
 *
 * The NDV of a side's join key is reduced by that side's own
 * search conditions with qo_estimate_ndv (), the same estimate
 * GROUP BY uses for the number of groups after filtering.
 */
static bool
qo_get_term_hit_prob (QO_TERM * term, QO_INFO * head_info, QO_INFO * tail_info, QO_ENV * env,
		      double *out_head_factor, double *out_tail_factor)
{
  const BITSET *term_segs = (const BITSET *) &(term->segments);
  BITSET_ITERATOR seg_iter;
  int seg_idx;
  QO_SEGMENT *head_seg = NULL, *tail_seg = NULL;
  INT64 head_ndv = 1, tail_ndv = 1;
  double head_ndv_eff, tail_ndv_eff;

  *out_head_factor = 1.0;
  *out_tail_factor = 1.0;
  if (bitset_cardinality (term_segs) != 2)
    {
      return false;
    }

  for (seg_idx = bitset_iterate (term_segs, &seg_iter); seg_idx != -1; seg_idx = bitset_next_member (&seg_iter))
    {
      QO_SEGMENT *seg = QO_ENV_SEG (env, seg_idx);
      QO_NODE *node = QO_SEG_HEAD (seg);
      int node_idx = QO_NODE_IDX (node);

      if (BITSET_MEMBER (head_info->nodes, node_idx))
	{
	  head_seg = seg;
	}
      else if (BITSET_MEMBER (tail_info->nodes, node_idx))
	{
	  tail_seg = seg;
	}
    }
  if (head_seg == NULL || tail_seg == NULL)
    {
      return false;
    }

  if (QO_SEG_INFO (head_seg) != NULL && QO_SEG_INFO (head_seg)->ndv > 0)
    {
      head_ndv = QO_SEG_INFO (head_seg)->ndv;
    }
  else
    {
      return false;
    }

  if (QO_SEG_INFO (tail_seg) != NULL && QO_SEG_INFO (tail_seg)->ndv > 0)
    {
      tail_ndv = QO_SEG_INFO (tail_seg)->ndv;
    }
  else
    {
      return false;
    }

  /* Distinct join-key values that survive each side's own search conditions: the NDV shrinks the way
   * qo_estimate_ndv () models it for GROUP BY, and stays as is when there is no filter
   * (cardinality == total_rows). The denominator keeps the full NDV: it is the domain the outer
   * row's value is drawn from. */
  head_ndv_eff = qo_estimate_ndv (head_info->total_rows, head_info->cardinality, (double) head_ndv);
  tail_ndv_eff = qo_estimate_ndv (tail_info->total_rows, tail_info->cardinality, (double) tail_ndv);
  if (head_ndv_eff <= 0.0)
    {
      head_ndv_eff = (double) head_ndv;
    }
  if (tail_ndv_eff <= 0.0)
    {
      tail_ndv_eff = (double) tail_ndv;
    }

  *out_head_factor = MIN (1.0, tail_ndv_eff / (double) head_ndv);
  *out_tail_factor = MIN (1.0, head_ndv_eff / (double) tail_ndv);

  return true;
}

/*
 * planner_visit_node () -
 *   return:
 *   planner(in):
 *   partition(in):
 *   hint(in):
 *   head_node(in):
 *   tail_node(in):
 *   visited_nodes(in):
 *   visited_rel_nodes(in):
 *   visited_terms(in):
 *   nested_path_nodes(in):
 *   remaining_nodes(in):
 *   remaining_terms(in):
 *   remaining_subqueries(in):
 *   num_path_inner(in):
 */
static void
planner_visit_node (QO_PLANNER * planner, QO_PARTITION * partition, PT_HINT_ENUM hint, QO_NODE * head_node,
		    QO_NODE * tail_node, BITSET * visited_nodes, BITSET * visited_rel_nodes, BITSET * visited_terms,
		    BITSET * nested_path_nodes, BITSET * remaining_nodes, BITSET * remaining_terms,
		    BITSET * remaining_subqueries, int num_path_inner)
{
  JOIN_TYPE join_type = NO_JOIN;
  QO_TERM *follow_term = NULL;
  int idx_join_cnt = 0;		/* number of idx-join edges */
  QO_TERM *term;
  QO_NODE *node;
  QO_INFO *head_info = (QO_INFO *) NULL;
  QO_INFO *tail_info = (QO_INFO *) NULL;
  QO_INFO *new_info = (QO_INFO *) NULL;
  QO_PLAN *new_plan, *best_plan;
  int i, j;
  bool check_afj_terms = false;
  bool is_dummy_term = false;
  BITSET_ITERATOR bi, bj;
  BITSET nl_join_terms;		/* nested-loop join terms */
  BITSET sm_join_terms;		/* sort merge join terms */
  BITSET duj_terms;		/* during join terms */
  BITSET afj_terms;		/* after join terms */
  BITSET sarged_terms;
  BITSET info_terms;
  BITSET pinned_subqueries;
  BITSET visited_segs;

  bitset_init (&nl_join_terms, planner->env);
  bitset_init (&sm_join_terms, planner->env);
  bitset_init (&duj_terms, planner->env);
  bitset_init (&afj_terms, planner->env);
  bitset_init (&sarged_terms, planner->env);
  bitset_init (&info_terms, planner->env);
  bitset_init (&pinned_subqueries, planner->env);
  bitset_init (&visited_segs, planner->env);

  if (head_node == NULL)
    {
      goto wrapup;		/* unknown error */
    }

  if (num_path_inner)
    {				/* check for path connected nodes */
      if (bitset_is_empty (nested_path_nodes))
	{			/* not yet assign path connected nodes */
	  int found_num, found_idx;

	  for (i = bitset_iterate (remaining_terms, &bi); i != -1; i = bitset_next_member (&bi))
	    {
	      term = QO_ENV_TERM (planner->env, i);
	      if (QO_TERM_CLASS (term) == QO_TC_PATH && QO_NODE_IDX (QO_TERM_HEAD (term)) == QO_NODE_IDX (head_node)
		  && QO_NODE_IDX (QO_TERM_TAIL (term)) == QO_NODE_IDX (tail_node))
		{
		  bitset_add (nested_path_nodes, QO_NODE_IDX (QO_TERM_TAIL (term)));
		  /* Traverse tail link */
		  do
		    {
		      found_num = 0;	/* init */
		      for (j = bitset_iterate (remaining_terms, &bj); j != -1; j = bitset_next_member (&bj))
			{
			  term = QO_ENV_TERM (planner->env, j);
			  if (QO_TERM_CLASS (term) == QO_TC_PATH
			      && BITSET_MEMBER (*nested_path_nodes, QO_NODE_IDX (QO_TERM_HEAD (term))))
			    {
			      found_idx = QO_NODE_IDX (QO_TERM_TAIL (term));
			      /* found nested path term */
			      if (!BITSET_MEMBER (*nested_path_nodes, found_idx))
				{
				  bitset_add (nested_path_nodes, found_idx);
				  found_num++;
				}
			    }
			}
		    }
		  while (found_num);

		  /* Traverse head link reversely */
		  do
		    {
		      found_num = 0;	/* init */
		      for (j = bitset_iterate (remaining_terms, &bj); j != -1; j = bitset_next_member (&bj))
			{
			  term = QO_ENV_TERM (planner->env, j);
			  if (QO_TERM_CLASS (term) == QO_TC_PATH
			      && BITSET_MEMBER (*nested_path_nodes, QO_NODE_IDX (QO_TERM_TAIL (term))))
			    {
			      found_idx = QO_NODE_IDX (QO_TERM_HEAD (term));
			      /* found nested path term */
			      if (!BITSET_MEMBER (*nested_path_nodes, found_idx))
				{
				  bitset_add (nested_path_nodes, found_idx);
				  found_num++;
				}
			    }
			}
		    }
		  while (found_num);

		  /* exclude already joined nodes */
		  bitset_difference (nested_path_nodes, visited_nodes);
		  /* remove tail_node from path connected nodes */
		  bitset_remove (nested_path_nodes, QO_NODE_IDX (tail_node));

		  break;	/* exit for-loop */
		}
	    }
	}
      else
	{			/* already assign path connected nodes */
	  if (BITSET_MEMBER (*nested_path_nodes, QO_NODE_IDX (tail_node)))
	    {
	      /* remove tail_node from path connected nodes */
	      bitset_remove (nested_path_nodes, QO_NODE_IDX (tail_node));
	    }
	  else
	    {
	      goto wrapup;
	    }
	}
    }

  /*
   * STEP 1: set head_info, tail_info, visited_nodes, visited_rel_nodes
   */

  /* head_info points to the current prefix */
  if (bitset_cardinality (visited_nodes) == 1)
    {
      /* current prefix has only one node */
      head_info = qo_get_node_info (planner, head_node, visited_nodes);
    }
  else
    {
      /* current prefix has two or more nodes */
      head_info = planner->join_info[QO_INFO_INDEX (QO_PARTITION_M_OFFSET (partition), *visited_rel_nodes)];
      /* currently, do not permit cross join plan. for future work, NEED MORE CONSIDERAION */
      if (head_info == NULL)
	{
	  goto wrapup;
	}
    }

  /* tail_info points to the node for the single class being added to the prefix */
  tail_info = qo_get_node_info (planner, tail_node, visited_nodes);

  /* connect tail_node to the prefix */
  bitset_add (visited_nodes, QO_NODE_IDX (tail_node));
  bitset_add (visited_rel_nodes, QO_NODE_REL_IDX (tail_node));
  bitset_remove (remaining_nodes, QO_NODE_IDX (tail_node));

  new_info = planner->join_info[QO_INFO_INDEX (QO_PARTITION_M_OFFSET (partition), *visited_rel_nodes)];

  /* check for already examined join_info */
  if (new_info && new_info->join_unit < planner->join_unit)
    {
      /* at here, not yet visited at this join level; use cache */

      if (new_info->best_no_order.nplans == 0 && new_info->best_bitmap.nplans == 0)
	{
	  goto wrapup;		/* give up */
	}

      /* STEP 2: set terms for join_info */
      /* set info terms */
      bitset_assign (&info_terms, &(new_info->terms));
      bitset_difference (&info_terms, visited_terms);

      /* extract visited info terms */
      bitset_union (visited_terms, &info_terms);
      bitset_difference (remaining_terms, &info_terms);

      /* STEP 3: set pinned_subqueries */
      {
	QO_SUBQUERY *subq;

	for (i = bitset_iterate (remaining_subqueries, &bi); i != -1; i = bitset_next_member (&bi))
	  {
	    subq = &planner->subqueries[i];
	    if (bitset_subset (visited_nodes, &(subq->nodes)) && bitset_subset (visited_terms, &(subq->terms)))
	      {
		bitset_add (&pinned_subqueries, i);
	      }
	  }

	/* extract pinned subqueries */
	bitset_difference (remaining_subqueries, &pinned_subqueries);
      }

      goto go_ahead_subvisit;
    }

  /* extract terms of the tail_info subplan. this is necessary to ensure that we are aware of any terms that have been
   * sarged by the subplans */
  bitset_union (&info_terms, &(tail_info->terms));

  /* extract visited info terms */
  bitset_union (visited_terms, &info_terms);
  bitset_difference (remaining_terms, &info_terms);

  /* STEP 2: set specific terms for follow and join */

  /* in given partition, collect terms connected to tail_info */
  {
    int retry_cnt, edge_cnt, path_cnt;
    bool found_edge, skip_term;

    /* set visited segs for removing join terms already logically evaluated. */
    for (i = bitset_iterate (visited_terms, &bi); i != -1; i = bitset_next_member (&bi))
      {
	term = QO_ENV_TERM (planner->env, i);

	if (QO_TERM_NOMINAL_SEG (term))
	  {
	    bitset_union (&visited_segs, &(QO_TERM_SEGS (term)));
	  }
      }

    retry_cnt = 0;		/* init */

  retry_join_edge:

    edge_cnt = path_cnt = 0;	/* init */

    for (i = bitset_iterate (remaining_terms, &bi); i != -1; i = bitset_next_member (&bi))
      {

	term = QO_ENV_TERM (planner->env, i);

	/* check term nodes */
	if (!bitset_subset (visited_nodes, &(QO_TERM_NODES (term))))
	  {
	    continue;
	  }

	/* check location for outer join */
	if (QO_TERM_CLASS (term) == QO_TC_DURING_JOIN)
	  {
	    QO_ASSERT (planner->env, QO_ON_COND_TERM (term));

	    for (j = bitset_iterate (visited_nodes, &bj); j != -1; j = bitset_next_member (&bj))
	      {
		node = QO_ENV_NODE (planner->env, j);
		if (QO_NODE_LOCATION (node) == QO_TERM_LOCATION (term))
		  {
		    break;
		  }
	      }

	    if (j == -1)
	      {			/* out of location */
		continue;
	      }
	  }

	found_edge = false;	/* init */
	skip_term = false;

	if (BITSET_MEMBER (QO_TERM_NODES (term), QO_NODE_IDX (tail_node)))
	  {
	    if (QO_TERM_CLASS (term) == QO_TC_PATH)
	      {
		if (retry_cnt == 0)
		  {		/* is the first stage */
		    /* need to check the direction; head -> tail */
		    if (QO_NODE_IDX (QO_TERM_TAIL (term)) == QO_NODE_IDX (tail_node))
		      {
			found_edge = true;
		      }
		    else
		      {
			/* save path for the retry stage */
			path_cnt++;
		      }
		  }
		else
		  {
		    /* at retry stage; there is only path edge so, need not to check the direction */
		    found_edge = true;
		  }
	      }
	    else if (QO_IS_EDGE_TERM (term))
	      {
		found_edge = true;
	      }
	    else if (QO_TERM_CLASS (term) == QO_TC_OTHER && qo_multi_node_key_node (term) == tail_node)
	      {
		/* an inner join edge to its key node, joined after the other nodes (qo_discover_partitions ()) */
		found_edge = true;
	      }
	  }

	if (found_edge == true)
	  {
	    /* found edge */
	    edge_cnt++;

	    /* set join type */
	    if (join_type == NO_JOIN
		|| (is_dummy_term && !(QO_TERM_CLASS (term) == QO_TC_DUMMY_JOIN && IS_OUTER_JOIN_TYPE (join_type))))
	      {
		/* A join term decides the join type over a dummy join term.
		 * Between two dummy join terms an outer join type stays.
		 *
		 * e.g. ta  left join tb on tb.ca > tb.cb
		 *         cross join tc
		 *          left join td on td.ca = tb.ca and td.cb = tc.ca
		 *         inner join te on te.ca = ta.ca and te.cb = tc.ca
		 *
		 *      tb has the left outer dummy join term ta-tb, as its ON clause reads tb alone,
		 *      and the inner dummy join term tb-tc, as the ON clause of td reads tb and tc.
		 *
		 *      te connects ta and tc, so tb can join after both,
		 *      and tb-tc must not turn the left outer join of tb into an inner join. */
		/* a multi-node key term is QO_TC_OTHER, which has no join type */
		join_type = QO_TERM_CLASS (term) == QO_TC_OTHER ? JOIN_INNER : QO_TERM_JOIN_TYPE (term);
		is_dummy_term = QO_TERM_CLASS (term) == QO_TC_DUMMY_JOIN ? true : false;
	      }
	    else if (QO_TERM_CLASS (term) == QO_TC_DUMMY_JOIN)
	      {
		/* The dummy join term is excluded from the outer join check. */
	      }
	    else
	      {			/* already assigned */
		if (IS_OUTER_JOIN_TYPE (join_type))
		  {
		    /* outer join type must be the same */
		    if (IS_OUTER_JOIN_TYPE (QO_TERM_JOIN_TYPE (term)))
		      {
			QO_ASSERT (planner->env, join_type == QO_TERM_JOIN_TYPE (term));
		      }
		  }
		else
		  {
		    if (IS_OUTER_JOIN_TYPE (QO_TERM_JOIN_TYPE (term)))
		      {
			/* replace to the outer join type */
			join_type = QO_TERM_JOIN_TYPE (term);
		      }
		  }
	      }

	    switch (QO_TERM_CLASS (term))
	      {
	      case QO_TC_DUMMY_JOIN:	/* is always true dummy join term */
		/* check for idx-join */
		if (QO_TERM_CAN_USE_INDEX (term))
		  {
		    idx_join_cnt++;
		  }
		break;

	      case QO_TC_PATH:
		if (follow_term == NULL)
		  {		/* get the first PATH term idx */
		    follow_term = term;
		    /* for path-term, if join type is not outer join, we can use idx-join, nl-join */
		    if (QO_TERM_JOIN_TYPE (follow_term) == JOIN_INNER)
		      {
			/* check for idx-join */
			if (QO_TERM_CAN_USE_INDEX (term))
			  {
			    idx_join_cnt++;
			  }
			bitset_add (&nl_join_terms, i);
		      }
		    /* check for m-join */
		    if (QO_TERM_IS_FLAGED (term, QO_TERM_MERGEABLE_EDGE))
		      {
			bitset_add (&sm_join_terms, i);
		      }
		  }
		else
		  {		/* found another PATH term */
		    /* unknown error */
		    QO_ASSERT (planner->env, UNEXPECTED_CASE);
		  }
		break;

	      case QO_TC_JOIN:
		/* check for term which is already logically evaluated. */
		if (QO_TERM_NOMINAL_SEG (term))
		  {
		    if (qo_check_skip_term (planner->env, visited_segs, term, visited_terms, &info_terms))
		      {
			skip_term = true;
		      }
		    else
		      {
			bitset_union (&visited_segs, &(QO_TERM_SEGS (term)));
		      }
		  }

		if (!skip_term)
		  {
		    /* check for idx-join */
		    if (QO_TERM_CAN_USE_INDEX (term))
		      {
			idx_join_cnt++;
		      }
		    bitset_add (&nl_join_terms, i);
		    /* check for m-join */
		    if (QO_TERM_IS_FLAGED (term, QO_TERM_MERGEABLE_EDGE))
		      {
			bitset_add (&sm_join_terms, i);
		      }
		    else
		      {		/* non-eq edge */
			if (QO_ON_COND_TERM (term)
			    && (IS_OUTER_JOIN_TYPE (join_type)
				|| QO_NODE_PT_JOIN_TYPE (QO_ENV_NODE (planner->env, QO_TERM_LOCATION (term))) ==
				PT_JOIN_ANTI))
			  {	/* ON clause */
			    bitset_add (&duj_terms, i);	/* need for m-join */
			  }
		      }
		  }
		break;

	      case QO_TC_DEP_LINK:
	      case QO_TC_DEP_JOIN:
		bitset_add (&nl_join_terms, i);
		break;

	      case QO_TC_OTHER:
		/* a multi-node key term: a key range of the index of tail_node */
		idx_join_cnt++;
		bitset_add (&nl_join_terms, i);
		break;

	      default:
		QO_ASSERT (planner->env, UNEXPECTED_CASE);
		break;
	      }
	  }
	else
	  {
	    /* does not edge */

	    if (QO_TERM_CLASS (term) == QO_TC_DURING_JOIN)
	      {
		bitset_add (&duj_terms, i);

		/* a multi-node key term of an outer join's ON clause, or of an inner join's ON clause that reads a node a
		 * preceding outer join fills with NULL (qo_classify_outerjoin_terms ()): a key range of the index of
		 * tail_node */
		if (qo_multi_node_key_node (term) == tail_node)
		  {
		    idx_join_cnt++;
		  }
	      }
	    else if (QO_TERM_CLASS (term) == QO_TC_AFTER_JOIN)
	      {
		check_afj_terms = true;

		/* If visited_nodes is the same as partition's nodes, then we have successfully generated one of the
		 * graph permutations(i.e., we have considered every one of the nodes). only include after-join term
		 * for this plan.
		 */
		if (!bitset_is_equivalent (visited_nodes, &(QO_PARTITION_NODES (partition))))
		  {
		    continue;
		  }
		bitset_add (&afj_terms, i);
	      }
	    else if (QO_TERM_CLASS (term) == QO_TC_OTHER)
	      {
		if (QO_ON_COND_TERM (term)
		    && (IS_OUTER_JOIN_TYPE (join_type)
			|| QO_NODE_PT_JOIN_TYPE (QO_ENV_NODE (planner->env, QO_TERM_LOCATION (term))) == PT_JOIN_ANTI))
		  {		/* ON clause */
		    bitset_add (&duj_terms, i);
		  }
	      }
	  }

	bitset_add (&info_terms, i);	/* add to info term */

	/* skip always true dummy join term and do not evaluate */
	if (!skip_term && QO_TERM_CLASS (term) != QO_TC_DUMMY_JOIN)
	  {
	    bitset_add (&sarged_terms, i);	/* add to sarged term */
	  }
      }

    /* currently, do not permit cross join plan. for future work, NEED MORE CONSIDERAION */
    if (edge_cnt == 0)
      {
	if (retry_cnt == 0)
	  {			/* is the first stage */
	    if (path_cnt > 0)
	      {
		/* there is only path edge and the direction is reversed */
		retry_cnt++;
		goto retry_join_edge;
	      }
	  }
	goto wrapup;
      }
  }

#if 1				/* TO NOT DELETE ME - very special case for Object fetch plan */
  /* re-check for after join term; is depence to Object fetch plan */
  if (check_afj_terms && bitset_is_empty (&afj_terms))
    {
      BITSET path_nodes;

      bitset_init (&path_nodes, planner->env);

      for (i = bitset_iterate (remaining_terms, &bi); i != -1; i = bitset_next_member (&bi))
	{
	  term = QO_ENV_TERM (planner->env, i);

	  if (QO_TERM_CLASS (term) == QO_TC_PATH)
	    {
	      bitset_add (&path_nodes, QO_NODE_IDX (QO_TERM_TAIL (term)));
	    }
	}

      /* there is only path joined nodes. So, should apply after join terms at here. */
      if (bitset_subset (&path_nodes, remaining_nodes))
	{
	  for (i = bitset_iterate (remaining_terms, &bi); i != -1; i = bitset_next_member (&bi))
	    {
	      term = QO_ENV_TERM (planner->env, i);

	      /* a path value is not fetched yet at this join; leave a term that needs one to the follow plan */
	      if (QO_TERM_CLASS (term) == QO_TC_AFTER_JOIN && bitset_subset (visited_nodes, &(QO_TERM_NODES (term))))
		{
		  bitset_add (&afj_terms, i);
		  bitset_add (&info_terms, i);	/* add to info term */
		  bitset_add (&sarged_terms, i);	/* add to sarged term */
		}
	    }
	}

      bitset_delset (&path_nodes);
    }
#endif

  /* extract visited info terms */
  bitset_union (visited_terms, &info_terms);
  bitset_difference (remaining_terms, &info_terms);

  /* STEP 3: set pinned_subqueries */

  /* Find out if we can pin any of the remaining subqueries.  A subquery is eligible to be pinned here if all of the
   * nodes on which it depends are covered here.  However, it mustn't be pinned here if it is part of a term that
   * hasn't been pinned yet.  Doing so risks improperly pushing a subquery plan down through a merge join during XASL
   * generation, which results in an incorrect plan (the subquery has to be evaluated during the merge, rather than
   * during the scan that feeds the merge).
   */
  {
    QO_SUBQUERY *subq;

    for (i = bitset_iterate (remaining_subqueries, &bi); i != -1; i = bitset_next_member (&bi))
      {
	subq = &planner->subqueries[i];
	if (bitset_subset (visited_nodes, &(subq->nodes)) && bitset_subset (visited_terms, &(subq->terms)))
	  {
	    bitset_add (&pinned_subqueries, i);
	  }
      }

    /* extract pinned subqueries */
    bitset_difference (remaining_subqueries, &pinned_subqueries);
  }

  /* STEP 4: set joined info */

  if (new_info == NULL)
    {
      double selectivity, cardinality, total_rows, head_hit_prob, tail_hit_prob;
      double fk_floor_product;
      double key_factor, key_sel, on_sel, during_sel;	/* semi/anti only */
      double filter_sel;	/* semi/anti WHERE-clause terms, or after-join terms */
      bool is_semi_anti;
      BITSET eqclasses;
      BITSET fk_excluded_terms;
      BITSET fk_col_terms;

      bitset_init (&eqclasses, planner->env);
      bitset_init (&fk_excluded_terms, planner->env);
      bitset_init (&fk_col_terms, planner->env);

      selectivity = 1.0;	/* init */
      is_semi_anti = join_type == JOIN_INNER && QO_NODE_IS_SEMI_ANTI_JOIN (tail_node) && !tail_info->is_distinct;
      fk_floor_product = 1.0;	/* product of floors for FK-PK relationships this step completes */

      total_rows = head_info->total_rows * tail_info->total_rows;
      head_hit_prob = 1.0;
      tail_hit_prob = 1.0;

      key_factor = 1.0;
      key_sel = 1.0;
      on_sel = 1.0;
      during_sel = 1.0;
      filter_sel = 1.0;

      if (join_type == JOIN_RIGHT)
	{
	  /* set lower bound of outer join result */
	  cardinality = MAX (head_info->cardinality * tail_info->cardinality, tail_info->cardinality);
	}
      else if (join_type == JOIN_LEFT)
	{
	  /* set lower bound of outer join result */
	  cardinality = MAX (head_info->cardinality * tail_info->cardinality, head_info->cardinality);
	}
      else if (is_semi_anti)
	{
	  /* keep an empty inner from zeroing semi/anti before the reestimate below */
	  cardinality = MAX (head_info->cardinality * tail_info->cardinality, head_info->cardinality);
	}
      else
	{
	  cardinality = head_info->cardinality * tail_info->cardinality;
	}

      if (cardinality != 0)
	{			/* not empty */
	  cardinality = MAX (1.0, cardinality);

	  /* Identify composite PK-FK relationships that this step connects for the first time (fk_node
	   * and pk_node were not already both in head_info or both in tail_info), and find which sarged
	   * terms currently stand for each of their key columns' equivalence classes. qo_check_skip_term()
	   * may judge the literal fk_node-pk_node edge for a column redundant and leave an eqclass-
	   * equivalent term on some other node pair standing in for it (e.g. supplier-lineitem instead of
	   * partsupp-lineitem); matching by eqclass rather than a fixed term set finds it either way. A
	   * relationship is applied only when every one of its columns has a standing term in this step's
	   * sarged_terms - otherwise it is left to the ordinary per-term product below, never worse than
	   * the pre-fix independent-product estimate. */
	  if (planner->env->n_fk_join_info > 0)
	    {
	      int ei;

	      for (ei = 0; ei < planner->env->n_fk_join_info; ei++)
		{
		  QO_FK_JOIN_INFO *fkinfo = &planner->env->fk_join_info[ei];
		  bool fk_in_head, pk_in_head, fk_in_tail, pk_in_tail, all_cols_found;
		  int col;

		  fk_in_head = BITSET_MEMBER (head_info->nodes, QO_NODE_IDX (fkinfo->fk_node));
		  pk_in_head = BITSET_MEMBER (head_info->nodes, QO_NODE_IDX (fkinfo->pk_node));
		  fk_in_tail = BITSET_MEMBER (tail_info->nodes, QO_NODE_IDX (fkinfo->fk_node));
		  pk_in_tail = BITSET_MEMBER (tail_info->nodes, QO_NODE_IDX (fkinfo->pk_node));

		  if ((fk_in_head && pk_in_head) || (fk_in_tail && pk_in_tail))
		    {
		      continue;	/* already connected before this step */
		    }
		  if (!((fk_in_head || fk_in_tail) && (pk_in_head || pk_in_tail)))
		    {
		      continue;	/* fk_node, pk_node not both present after this step either */
		    }

		  BITSET_CLEAR (fk_col_terms);
		  all_cols_found = true;

		  for (col = 0; col < fkinfo->n_cols; col++)
		    {
		      bool found = false;

		      for (i = bitset_iterate (&sarged_terms, &bi); i != -1; i = bitset_next_member (&bi))
			{
			  term = &planner->term[i];

			  /*
			   * Do not reuse terms already claimed by another FK entry in this join step.
			   */
			  if (BITSET_MEMBER (fk_excluded_terms, i))
			    {
			      continue;
			    }

			  if (QO_TERM_CLASS (term) != QO_TC_JOIN)
			    {
			      continue;
			    }

			  if (fkinfo->col_eqclasses[col] == NULL)
			    {
			      /* a SEMI/ANTI equality, kept by qo_match_fk_prefix () */
			      if (term == fkinfo->col_terms[col])
				{
				  bitset_add (&fk_col_terms, i);
				  found = true;
				}
			      continue;
			    }

			  if (QO_TERM_EQCLASS (term) != fkinfo->col_eqclasses[col])
			    {
			      continue;
			    }

			  if (BITSET_MEMBER (QO_TERM_NODES (term), QO_NODE_IDX (fkinfo->fk_node)))
			    {
			      /* The term touches fk_node itself, so require it to be built on this
			       * constraint's own column, not just any column that happens to share the
			       * (possibly merged) equivalence class - two different FK constraints on
			       * fk_node referencing the same parent PK can have their columns merged into
			       * one eqclass by qo_assign_eq_classes(), and each constraint's terms must
			       * stay attributed to its own QO_FK_JOIN_INFO entry.
			       *
			       * This relies on qo_discover_indexes() retaining FK-column segments in
			       * index_seg[], since FK columns have indexes and are not filtered out.
			       * If that behavior changes, this lookup may silently fail and the FK join
			       * selectivity floor will not be applied. */
			      if (QO_TERM_INDEX_SEG (term, 0) != fkinfo->fk_col_segs[col]
				  && QO_TERM_INDEX_SEG (term, 1) != fkinfo->fk_col_segs[col])
				{
				  continue;
				}
			    }
			  else if (!BITSET_MEMBER (QO_TERM_NODES (term), QO_NODE_IDX (fkinfo->pk_node)))
			    {
			      continue;
			    }
			  /* else: the term touches only pk_node, not fk_node - e.g. if part+lineitem are
			   * already head and partsupp is the new tail, the term connecting the partkey
			   * eqclass into the group is part-partsupp, not lineitem-partsupp, so it never
			   * touches fk_node at all. Exact-segment identity isn't meaningful here, so eqclass
			   * membership alone is accepted. */

			  bitset_add (&fk_col_terms, i);
			  found = true;
			}

		      /* a column whose eqclass carries a constant (fk.a = 5 AND pk.a = 5) has no join term at all,
		       * so it is never found here and the floor is skipped for this constraint -- conservative
		       * (falls back to the per-term product). PostgreSQL counts such columns (nconst_ec) and
		       * keeps applying the floor; left as a follow-up. */
		      if (!found)
			{
			  all_cols_found = false;
			  break;
			}
		    }

		  if (all_cols_found)
		    {
		      /* A later FK entry's terms may already be claimed by an earlier entry at
		       * this same step (see the fk_excluded_terms check above); which entry claims
		       * first depends on FK registration order (node index order). Entries
		       * referencing the same parent all use the same floor_selectivity
		       * (1 / parent cardinality), so it does not matter which one applies it.
		       * Relationships among child nodes already joined in the head are represented
		       * by their implied join terms. */
		      bitset_union (&fk_excluded_terms, &fk_col_terms);
		      fk_floor_product *= fkinfo->floor_selectivity;
		    }
		}
	    }

	  for (i = bitset_iterate (&sarged_terms, &bi); i != -1; i = bitset_next_member (&bi))
	    {
	      term = &planner->term[i];
	      if (QO_IS_PATH_TERM (term) && QO_TERM_JOIN_TYPE (term) != JOIN_INNER)
		{
		  /* single-fetch */
		  cardinality = head_info->cardinality;
		  if (cardinality != 0)
		    {		/* not empty */
		      cardinality = MAX (1.0, cardinality);
		    }
		}
	      else
		{
		  /* A derived duplicate is already counted in its node's scan cardinality
		   * (qo_node_add_sarg ()); counting it again here would charge the same
		   * constraint twice.  Its origin predicate needs no exception: it carries the
		   * conditional share qo_derived_term_compensate () left it with. */
		  if (!QO_TERM_IS_FLAGED (term, QO_TERM_LIKE_DERIVED_RANGE | QO_TERM_OR_DERIVED))
		    {
		      double head_factor, tail_factor;
		      bool has_ndv;

		      has_ndv =
			qo_get_term_hit_prob (term, head_info, tail_info, planner->env, &head_factor, &tail_factor);

		      if (is_semi_anti)
			{
			  if (!QO_ON_COND_TERM (term))
			    {
			      /* WHERE-clause term: filters the semi/anti result rows and does not decide the match */
			      filter_sel *= QO_TERM_SELECTIVITY (term);
			    }
			  else if (QO_TERM_CLASS (term) == QO_TC_DURING_JOIN
				   && !BITSET_MEMBER (QO_TERM_NODES (term), QO_NODE_IDX (tail_node)))
			    {
			      /* during-join term that does not read the inner: decided once per outer row */
			      during_sel *= QO_TERM_SELECTIVITY (term);
			    }
			  else if (has_ndv && QO_TERM_IS_FLAGED (term, QO_TERM_EQUAL_OP))
			    {
			      /* semi/anti equi-join term with known NDVs;
			       * an outer row whose key is NULL matches no inner row
			       */
			      double outer_null_freq = 0.0;
			      double term_sel;
			      int seg_idx;

			      for (seg_idx = bitset_iterate (&(QO_TERM_SEGS (term)), &bj); seg_idx != -1;
				   seg_idx = bitset_next_member (&bj))
				{
				  QO_SEGMENT *seg = QO_ENV_SEG (planner->env, seg_idx);
				  PT_NODE *name = QO_SEG_PT_NODE (seg);

				  if (BITSET_MEMBER (head_info->nodes, QO_NODE_IDX (QO_SEG_HEAD (seg))))
				    {
				      if (PT_IS_NAME_NODE (name) && name->info.name.null_frequency >= 0.0)
					{
					  outer_null_freq = name->info.name.null_frequency;
					}
				      break;
				    }
				}

			      /* a NULL key, like the during-join terms, is decided once per outer row */
			      during_sel *= 1.0 - outer_null_freq;

			      /* qo_expr_selectivity () already scaled the selectivity by 1 - outer_null_freq,
			       * the same scaling during_sel got above; divide it out so that it applies once
			       */
			      term_sel = QO_TERM_SELECTIVITY (term);
			      if (outer_null_freq < 1.0)
				{
				  term_sel /= 1.0 - outer_null_freq;
				}

			      /* the equi-join term with the smallest head_factor is the key,
			       * decided by whether the outer key is among the inner keys,
			       * and the other equi-join terms go to on_sel as independent of the key;
			       * the match is underestimated when a term depends on the key,
			       * since telling it apart needs multi-column statistics or an FK;
			       * the columns of a composite FK (fk_excluded_terms) match together and are the key as a whole:
			       * a pair matches on it with the FK floor (1 / NCARD (pk)), and the outer key is among the inner
			       * keys at most as often as its least common column
			       */
			      if (BITSET_MEMBER (fk_excluded_terms, i))
				{
				  key_factor = MIN (key_factor, head_factor);
				  key_sel = fk_floor_product;
				}
			      else if (bitset_is_empty (&fk_excluded_terms) && head_factor <= key_factor)
				{
				  on_sel *= key_sel;	/* the previous key, 1.0 if none */
				  key_factor = head_factor;
				  key_sel = term_sel;
				}
			      else
				{
				  on_sel *= term_sel;
				}
			    }
			  else
			    {
			      /* semi/anti ON-clause term that reads the inner: decided per pair of rows */
			      on_sel *= QO_TERM_SELECTIVITY (term);
			      on_sel = MAX (1.0 / MAX (cardinality, 1.0), on_sel);
			    }
			}
		      else
			{
			  /* not a semi/anti join */

			  if (BITSET_MEMBER (afj_terms, i))
			    {
			      /* after-join term: filters the join result, applied after the lower bound below */
			      filter_sel *= QO_TERM_SELECTIVITY (term);
			    }
			  else if (!BITSET_MEMBER (fk_excluded_terms, i))
			    {
			      /* Terms identified above as standing for a composite PK-FK relationship's
			       * columns are excluded here: their independent product ignores the
			       * correlation the constraint guarantees and underestimates the join. Their
			       * combined effect is folded in once below as a floor instead (cf.
			       * PostgreSQL's get_foreign_key_join_selectivity()). */
			      selectivity *= QO_TERM_SELECTIVITY (term);
			      selectivity = MAX (1.0 / MAX (cardinality, 1.0), selectivity);
			    }
			}

		      head_hit_prob *= head_factor;
		      tail_hit_prob *= tail_factor;
		    }
		}
	    }

	  if (fk_floor_product < 1.0)
	    {
	      selectivity *= fk_floor_product;
	      selectivity = MAX (1.0 / MAX (cardinality, 1.0), selectivity);
	    }

	  if (is_semi_anti)
	    {
	      /* semi/anti returns at most one row per outer row,
	       * so the estimate uses the probability that an outer row finds a matching inner row, as below
	       *
	       *   match_prob = during_sel * key_factor * MIN (1, k) * (1 - (1 - on_sel)^MAX (1, k))
	       *   antijoin   = outer * (1 - match_prob) * filter_sel
	       *   semijoin   = outer * match_prob * filter_sel
	       *
	       *   ----------+----------------------------------+------+------------------------------------------
	       *   variable  |formula                           |unit  |meaning
	       *   ----------+----------------------------------+------+------------------------------------------
	       *   during_sel|product of selectivities          |outer |it passes the outer-only during-join terms
	       *             |  * (1 - NULL ratio) per equi-join|      |and no equi-join key of it is NULL
	       *   key_factor|MIN (1, NDV (inner) / NDV (outer))|outer |its key value is among the inner keys
	       *   key_sel   |1 / MAX (NDV (inner), NDV (outer))|pair  |the pair matches on the key
	       *   k         |N * key_sel / key_factor          |outer |inner rows that share its key
	       *   on_sel    |product of selectivities          |pair  |the pair passes the other ON-clause terms
	       *   filter_sel|product of selectivities          |result|it passes the WHERE-clause terms
	       *   N         |tail_info->cardinality            |-     |inner rows
	       *   ----------+----------------------------------+------+------------------------------------------
	       *
	       *   key_factor is head_factor from qo_get_term_hit_prob (),
	       *   and key_sel is the selectivity from qo_equal_selectivity (),
	       *   which the formula in the table approximates.
	       *
	       *   k counts the inner rows that an outer row with a match tries on the key:
	       *   N * key_sel averages them over all outer rows, those with no match as 0,
	       *   and dividing N * key_sel by key_factor leaves the average over the outer rows with a match.
	       *   A k below 1 means only that share of those outer rows has an inner row; without a key, k is N.
	       *
	       *   by the NDVs of the key, k is N / NDV (inner key) either way:
	       *   --------------+---------------+-------------------------+---------------
	       *   NDV           |key_sel        |key_factor               |k
	       *   --------------+---------------+-------------------------+---------------
	       *   inner <= outer|1 / NDV (outer)|NDV (inner) / NDV (outer)|N / NDV (inner)
	       *   inner >  outer|1 / NDV (inner)|1                        |N / NDV (inner)
	       *   --------------+---------------+-------------------------+---------------
	       */

	      double match_prob, k;

	      k = (key_factor > 0.0) ? tail_info->cardinality * key_sel / key_factor : tail_info->cardinality;

	      /* an outer row matches when any of its k inner rows passes the other ON-clause terms;
	       * MAX (1, k) keeps a k below 1, already counted by MIN (1, k), from counting again
	       */
	      match_prob = during_sel * key_factor * MIN (1.0, k) * (1.0 - pow (1.0 - on_sel, MAX (1.0, k)));

	      if (QO_NODE_PT_JOIN_TYPE (tail_node) == PT_JOIN_ANTI)
		{
		  cardinality = head_info->cardinality * (1.0 - match_prob) * filter_sel;
		}
	      else
		{
		  cardinality = head_info->cardinality * match_prob * filter_sel;
		}

	      /* the outer rows that produce a row, for the LIMIT estimate */
	      head_hit_prob = MIN (1.0, cardinality / MAX (1.0, head_info->cardinality));

	      cardinality = MAX (1.0, cardinality);

	      /* the result is a subset of the outer rows */
	      total_rows = MAX (1.0, head_info->total_rows);
	    }
	  else
	    {
	      cardinality *= selectivity;
	      cardinality = MAX (1.0, cardinality);
	      total_rows *= selectivity;
	      total_rows = MAX (1.0, total_rows);
	    }

	  if (IS_OUTER_JOIN_TYPE (join_type))
	    {
	      /* set lower bound of outer join result */
	      if (join_type == JOIN_RIGHT)
		{
		  cardinality = MAX (cardinality, tail_info->cardinality);
		}
	      else
		{
		  cardinality = MAX (cardinality, head_info->cardinality);
		}
	    }

	  if (!is_semi_anti)
	    {
	      /* the after-join terms filter the join result, so an outer join's lower bound comes before them
	       * (cf. PostgreSQL's calc_joinrel_size_estimate ())
	       */
	      cardinality *= filter_sel;
	      cardinality = MAX (1.0, cardinality);
	      total_rows *= filter_sel;
	      total_rows = MAX (1.0, total_rows);
	    }
	}

      bitset_assign (&eqclasses, &(head_info->eqclasses));
      bitset_union (&eqclasses, &(tail_info->eqclasses));

      head_info->hit_prob = head_hit_prob;
      tail_info->hit_prob = tail_hit_prob;
      if (IS_OUTER_JOIN_TYPE (join_type))
	{
	  /* set lower bound of outer join result */
	  if (join_type == JOIN_RIGHT)
	    {
	      tail_info->hit_prob = 1.0;
	    }
	  else
	    {
	      head_info->hit_prob = 1.0;
	    }
	}

      new_info = planner->join_info[QO_INFO_INDEX (QO_PARTITION_M_OFFSET (partition), *visited_rel_nodes)] =
	qo_alloc_info (planner, visited_nodes, visited_terms, &eqclasses, cardinality, total_rows);

      bitset_delset (&eqclasses);
      bitset_delset (&fk_excluded_terms);
      bitset_delset (&fk_col_terms);
    }

  /* STEP 5: do EXAMINE follow, join */

  {
    int kept = 0;
    int idx_join_plan_n = 0;
    int idx_join_cand = 0;	/* idx-join plans built for the hinted side (the tail, or the head of a right outer join) */
    QO_INFO *sm_tail_info;

    /* for path-term, if join order is correct, we can use follow. */
    if (follow_term && (QO_NODE_IDX (QO_TERM_TAIL (follow_term)) == QO_NODE_IDX (tail_node)))
      {
	/* STEP 5-1: examine follow */
	kept += qo_examine_follow (new_info, follow_term, head_info, &sarged_terms, &pinned_subqueries);
      }

    if (follow_term && join_type != JOIN_INNER && QO_NODE_IDX (QO_TERM_TAIL (follow_term)) != QO_NODE_IDX (tail_node))
      {
	/* if there is a path-term whose outer join order is not correct, we can not use idx-join, nl-join, m-join */
	;
      }
    else
      {
#if 1				/* CORRELATED_INDEX */
	/* STEP 5-2: examine idx-join.  Not for a SEMI JOIN inner added ahead of the side it depends on:
	 * qo_examine_correlated_index () builds index scans of the node itself, which read it with its
	 * duplicates, and the only way to read the node in that position is the plan distinct_info holds. */
	if (idx_join_cnt && !tail_info->is_distinct)
	  {
	    idx_join_plan_n =
	      qo_examine_idx_join (new_info, join_type, head_info, tail_info, &afj_terms, &sarged_terms,
				   &pinned_subqueries, &sm_join_terms, &idx_join_cand);
	    kept += idx_join_plan_n;
	  }
#endif /* CORRELATED_INDEX */

	/* STEP 5-3: examine nl-join */
	/* sm_join_terms is a mergeable term for SM join. In hash list scan, mergeable term is used as hash term. */
	/* The mergeable term and the hash term have the same characteristics. */
	/* If the characteristics for mergeable terms are changed, the logic for hash terms should be separated. */
	/* mergeable term : equi-term, symmetrical term, e.g. TBL1.a = TBL2.a, function(TAB1.a) = function(TAB2.a) */
	kept +=
	  qo_examine_nl_join (new_info, join_type, head_info, tail_info, &nl_join_terms, &duj_terms, &afj_terms,
			      &sarged_terms, &pinned_subqueries, idx_join_plan_n, idx_join_cand, &sm_join_terms);

	/* there is no semi/anti merge join: a SEMI JOIN inner is merge joined read with the duplicates removed
	 * (distinct_info), before or after the side it depends on */
	sm_tail_info = tail_info;
	if (QO_NODE_IS_SEMI_ANTI_JOIN (tail_node) && !tail_info->is_distinct)
	  {
	    sm_tail_info = NULL;
	    if (QO_NODE_PT_JOIN_TYPE (tail_node) == PT_JOIN_SEMI && planner->distinct_info != NULL)
	      {
		sm_tail_info = planner->distinct_info[QO_NODE_IDX (tail_node)];
	      }
	  }

#if 1				/* MERGE_JOINS */
	/* STEP 5-4: examine merge-join */
	if (!bitset_is_empty (&sm_join_terms) && sm_tail_info != NULL)
	  {
	    kept +=
	      qo_examine_merge_join (new_info, join_type, head_info, sm_tail_info, &sm_join_terms, &duj_terms,
				     &afj_terms, &sarged_terms, &pinned_subqueries, idx_join_cand);
	  }
#endif /* MERGE_JOINS */

#if 1				/* HASH_JOINS */
	/* STEP 5-5: examine hash-join */
	if (!bitset_is_empty (&sm_join_terms))
	  {
	    /**
	     * sm_join_terms is a mergeable term for SM join. In hash join, mergeable term is used as hash join term.
	     * The mergeable term and the hash join term have the same characteristics. If the characteristics
	     * for mergeable terms are changed, the logic for hash join terms should be separated.
	     *
	     * mergeable term: equi-term, symmetrical term, e.g. TBL1.a = TBL2.a, function(TAB1.a) = function(TAB2.a)
	     */
	    kept +=
	      qo_examine_hash_join (new_info, join_type, head_info, tail_info, &sm_join_terms, &duj_terms, &afj_terms,
				    &sarged_terms, &pinned_subqueries, idx_join_cand);
	  }
#endif /* HASH_JOINS */

	/* STEP 5-6: the same joins over the plans that read a heap through a bitmap. The inner of a nested loop join
	 * runs once an outer row and a merge join reads sorted inputs: they take no such plan. */
	if (head_info->best_bitmap.nplans > 0 || tail_info->best_bitmap.nplans > 0)
	  {
	    int bitmap_idx_join_plan_n = 0, bitmap_idx_join_cand = 0;

	    planner->bitmap_heap_pass = true;
	    if (idx_join_cnt && !tail_info->is_distinct)
	      {
		bitmap_idx_join_plan_n =
		  qo_examine_idx_join (new_info, join_type, head_info, tail_info, &afj_terms, &sarged_terms,
				       &pinned_subqueries, &sm_join_terms, &bitmap_idx_join_cand);
		kept += bitmap_idx_join_plan_n;
	      }
	    kept +=
	      qo_examine_nl_join (new_info, join_type, head_info, tail_info, &nl_join_terms, &duj_terms, &afj_terms,
				  &sarged_terms, &pinned_subqueries, idx_join_plan_n + bitmap_idx_join_plan_n,
				  idx_join_cand, &sm_join_terms);
	    if (!bitset_is_empty (&sm_join_terms))
	      {
		kept +=
		  qo_examine_hash_join (new_info, join_type, head_info, tail_info, &sm_join_terms, &duj_terms,
					&afj_terms, &sarged_terms, &pinned_subqueries, idx_join_cand);
	      }
	    planner->bitmap_heap_pass = false;
	  }
      }

    /* At this point, kept indicates the number of worthwhile plans generated by examine_joins (i.e., plans that where
     * cheaper than some previous equivalent plan).  If that number is 0, then there is no point in continuing this
     * particular branch of permutations: we've already generated all of the suffixes once before, and with a better
     * prefix to boot.  There is no possibility of finding a better plan with this prefix.
     */
    if (!kept)
      {
	goto wrapup;
      }
  }

  /* STEP 7: go on sub permutations */

go_ahead_subvisit:

  /* If visited_nodes' cardinality is the same as join_unit, then we have successfully generated one of the graph
   * permutations (i.e., we have considered every one of the nodes). If not, we need to try to recursively generate
   * suffixes.
   */
  if (bitset_cardinality (visited_nodes) >= planner->join_unit)
    {
      /* If this is the info node that corresponds to the final plan (i.e., every node in the partition is covered by
       * the plans at this node), *AND* we have something to put in it, then record that fact in the planner.  This
       * permits more aggressive pruning, since we can immediately discard any plan (or subplan) that is no better than
       * the best known plan for the entire partition.
       */
      if (!planner->best_info)
	{
	  planner->best_info = new_info;
	  goto wrapup;
	}

      planner->bitmap_heap_pass = true;
      new_plan = qo_find_best_plan_on_info (new_info, QO_UNORDERED, 1.0);
      best_plan = qo_find_best_plan_on_info (planner->best_info, QO_UNORDERED, 1.0);
      planner->bitmap_heap_pass = false;
      if (best_plan == NULL || new_plan == NULL)
	{			/* unknown error */
	  goto wrapup;		/* give up */
	}
      QO_PLAN_COMPARE_RESULT cmp = qo_plan_cmp (best_plan, new_plan);

      if (cmp == PLAN_COMP_GT)
	{
	  planner->best_info = new_info;
	}
    }
  else
    {
      for (i = bitset_iterate (remaining_nodes, &bi); i != -1; i = bitset_next_member (&bi))
	{
	  node = QO_ENV_NODE (planner->env, i);

	  /* node dependency check; */
	  if (!qo_node_can_be_placed (planner, node, visited_nodes))
	    {
	      /* node represents dependent tables, so there is no way this combination can work in isolation.  Give up
	       * so we can try some other combinations.
	       */
	      continue;
	    }

	  /* now, set node as next tail node, do recursion */
	  (void) planner_visit_node (planner, partition, hint, tail_node,	/* next head node */
				     node,	/* next tail node */
				     visited_nodes, visited_rel_nodes, visited_terms, nested_path_nodes,
				     remaining_nodes, remaining_terms, remaining_subqueries, num_path_inner);

	  /* join hint: force join left-to-right */
	  if (hint & PT_HINT_ORDERED)
	    {
	      break;
	    }
	}
    }

wrapup:

  /* recover to original */

  bitset_remove (visited_nodes, QO_NODE_IDX (tail_node));
  bitset_remove (visited_rel_nodes, QO_NODE_REL_IDX (tail_node));
  bitset_add (remaining_nodes, QO_NODE_IDX (tail_node));

  bitset_difference (visited_terms, &info_terms);
  bitset_union (remaining_terms, &info_terms);

  bitset_union (remaining_subqueries, &pinned_subqueries);

  /* free alloced */
  bitset_delset (&nl_join_terms);
  bitset_delset (&sm_join_terms);
  bitset_delset (&duj_terms);
  bitset_delset (&afj_terms);
  bitset_delset (&sarged_terms);
  bitset_delset (&info_terms);
  bitset_delset (&pinned_subqueries);
  bitset_delset (&visited_segs);
}

/*
 * planner_index_probe_cost () - I/O cost to find the rows of a node by an index, once per row of the nodes joined
 *   return: cost, or DBL_MAX when the nodes joined give no key of an index of the node
 *   planner(in):
 *   node(in): node that is not joined yet
 *   joined_nodes(in):
 *   rows(in): rows of the join of joined_nodes
 *
 * Note: the pages are those of the inner index scan in qo_nljoin_cost (), except that an index that covers the node is
 *	 charged the heap pages too.
 */
static double
planner_index_probe_cost (QO_PLANNER * planner, QO_NODE * node, BITSET * joined_nodes, double rows)
{
  QO_NODE_INDEX *node_index = QO_NODE_INDEXES (node);
  double min_cost = DBL_MAX;
  BITSET other_nodes;

  if (node_index == NULL || (QO_NODE_IS_CLASS_HIERARCHY (node) && !QO_NODE_IS_CLASS_PARTITIONED (node)))
    {
      return DBL_MAX;
    }

  bitset_init (&other_nodes, planner->env);

  for (int i = 0; i < QO_NI_N (node_index); i++)
    {
      QO_NODE_INDEX_ENTRY *entry = QO_NI_ENTRY (node_index, i);
      QO_INDEX_ENTRY *index = entry->head;
      double selectivity = 1.0;
      bool has_join_key = false;

      if (index->force < 0)
	{
	  continue;
	}

      for (int col = 0; col < index->nsegs && index->seg_idxs[col] != -1; col++)
	{
	  double col_selectivity = 1.0;
	  bool found = false;
	  BITSET_ITERATOR bi;

	  for (int t = bitset_iterate (&index->terms, &bi); t != -1; t = bitset_next_member (&bi))
	    {
	      QO_TERM *term = QO_ENV_TERM (planner->env, t);
	      bool is_key = false;

	      if (!QO_TERM_IS_FLAGED (term, QO_TERM_EQUAL_OP) || QO_TERM_CLASS (term) == QO_TC_DUMMY_JOIN)
		{
		  continue;
		}
	      for (int k = 0; k < term->can_use_index && !is_key; k++)
		{
		  is_key = QO_SEG_IDX (term->index_seg[k]) == index->seg_idxs[col];
		}
	      if (!is_key)
		{
		  continue;
		}

	      bitset_assign (&other_nodes, &(QO_TERM_NODES (term)));
	      bitset_remove (&other_nodes, QO_NODE_IDX (node));
	      if (bitset_subset (joined_nodes, &other_nodes))
		{
		  found = true;
		  col_selectivity = MIN (col_selectivity, QO_TERM_SELECTIVITY (term));
		  has_join_key = has_join_key || !bitset_is_empty (&other_nodes);
		}
	    }
	  if (!found)
	    {
	      break;
	    }
	  selectivity *= col_selectivity;
	}

      if (has_join_key)
	{
	  const double fetch_rows = rows * MAX (1.0, selectivity * (double) QO_NODE_NCARD (node));
	  const double pages = (qo_mackert_lohman_pages ((double) QO_NODE_TCARD (node), fetch_rows)
				+ qo_mackert_lohman_pages ((double) entry->cum_stats.pages, fetch_rows));

	  min_cost = MIN (min_cost, pages * QO_COST_RANDOM_PAGE);
	}
    }

  bitset_delset (&other_nodes);

  return min_cost;
}

/*
 * planner_next_joined_node () - the node that a join term connects to the nodes joined and that leaves the fewest rows
 *   return: node, or NULL when no node is connected
 *   planner(in):
 *   joined_nodes(in):
 *   nodeset(in): nodes that are not joined yet
 *   rows(in/out): rows of the join of joined_nodes; those with the node returned
 */
static QO_NODE *
planner_next_joined_node (QO_PLANNER * planner, BITSET * joined_nodes, BITSET * nodeset, double *rows)
{
  QO_NODE *next_node = NULL;
  double next_rows = DBL_MAX;
  BITSET other_nodes;
  BITSET_ITERATOR bi;

  bitset_init (&other_nodes, planner->env);

  for (int i = bitset_iterate (nodeset, &bi); i != -1; i = bitset_next_member (&bi))
    {
      QO_NODE *node = QO_ENV_NODE (planner->env, i);
      double selectivity = 1.0, matches, node_rows;
      bool is_connected = false;

      for (int t = 0; t < (signed) planner->T; t++)
	{
	  QO_TERM *term = &planner->term[t];

	  if (QO_TERM_CLASS (term) != QO_TC_JOIN || !BITSET_MEMBER (QO_TERM_NODES (term), i))
	    {
	      continue;
	    }
	  bitset_assign (&other_nodes, &(QO_TERM_NODES (term)));
	  bitset_remove (&other_nodes, i);
	  if (!bitset_is_empty (&other_nodes) && bitset_subset (joined_nodes, &other_nodes))
	    {
	      /* the most selective term only: the others may follow from it (a = b and b = c give a = c) */
	      is_connected = true;
	      selectivity = MIN (selectivity, QO_TERM_SELECTIVITY (term));
	    }
	}
      if (!is_connected)
	{
	  continue;
	}

      /* the rows of the node that match a row joined, on average */
      matches = planner->node_info[i]->cardinality * selectivity;
      switch (QO_NODE_PT_JOIN_TYPE (node))
	{
	case PT_JOIN_SEMI:
	  node_rows = *rows * MIN (1.0, matches);
	  break;
	case PT_JOIN_ANTI:
	  node_rows = *rows * (1.0 - MIN (1.0, matches));
	  break;
	case PT_JOIN_LEFT_OUTER:
	  node_rows = *rows * MAX (1.0, matches);
	  break;
	case PT_JOIN_RIGHT_OUTER:
	  node_rows = MAX (*rows * matches, planner->node_info[i]->cardinality);
	  break;
	default:
	  node_rows = *rows * matches;
	  break;
	}
      node_rows = MAX (1.0, node_rows);
      if (next_node == NULL || node_rows < next_rows)
	{
	  next_node = node;
	  next_rows = node_rows;
	}
    }

  if (next_node != NULL)
    {
      *rows = next_rows;
    }

  bitset_delset (&other_nodes);

  return next_node;
}

/*
 * planner_node_join_cost () - cost to join a node by reading it whole
 *   return:
 *   planner(in):
 *   node(in):
 */
static double
planner_node_join_cost (QO_PLANNER * planner, QO_NODE * node)
{
  QO_INFO *info = planner->node_info[QO_NODE_IDX (node)];
  QO_PLAN *plan, *subplan;
  double total_cost = 0.0, objects, result_size, pages;

  plan = qo_find_best_plan_on_info (info, QO_UNORDERED, 1.0);

  if (plan == NULL)
    {
      return 0.0;		/* something wrong; give up */
    }

  objects = (plan->info)->cardinality;
  /* TCARD-based lookahead: filtered rows x measured pages-per-row (TCARD/NCARD).
   * Uses measured disk-page statistics instead of the estimated tuple width
   * (projected_size), which is fragile to width-estimation errors. */
  if (QO_NODE_NCARD (node) > 0)
    {
      result_size = objects * (double) QO_NODE_TCARD (node) / (double) QO_NODE_NCARD (node);
      pages = MAX (1.0, result_size);
    }
  else
    {
      pages = 0.0;
    }

  /* apply join cost; add to the total cost */
  total_cost += pages;

  /* TODO: Consider the priority of hints */
  if (QO_NODE_HINT (node) & (PT_HINT_USE_IDX | PT_HINT_USE_NL))
    {
      /* join hint: force idx-join, nl-join */
    }
  else if (!(QO_NODE_HINT (node) & PT_HINT_NO_USE_HASH) && (QO_NODE_HINT (node) & PT_HINT_USE_HASH))
    {
      /* join hint: force hash-join */
    }
  else if (QO_NODE_HINT (node) & PT_HINT_USE_MERGE)
    {
      /* join hint: force m-join */
      if (plan->plan_type == QO_PLANTYPE_SORT)
	{
	  subplan = plan->plan_un.sort.subplan;
	}
      else
	{
	  subplan = plan;
	}

      objects = (subplan->info)->cardinality;
      result_size = objects * (double) (subplan->info)->projected_size;
      pages = result_size / (double) IO_PAGESIZE;
      pages = MAX (1.0, pages);

      /* apply merge cost; add to the total cost */
      if (plan->plan_type == QO_PLANTYPE_SORT)
	{
	  /* already apply inner cost: apply only outer cost */
	  total_cost += pages;
	}
      else
	{
	  /* do guessing: apply outer, inner cost */
	  total_cost += pages * 2.0;
	}
    }
  else
    {
      /* fall through */
    }

  return total_cost;
}

/*
 * planner_node_scan_join_cost () - cost to join a node that no index finds from the nodes joined
 *   return:
 *   planner(in):
 *   node(in):
 *   rows(in): rows of the join it is added to
 *
 * Note: it is read once and joined by hashing, or read again for each row, the cheaper. The prices are those of the
 *	 plan of the node and of qo_hjoin_cost (), the smaller input built. What the plan does once, as making the
 *	 list of a derived table, is charged once.
 */
static double
planner_node_scan_join_cost (QO_PLANNER * planner, QO_NODE * node, double rows)
{
  QO_PLAN *plan = qo_find_best_plan_on_info (planner->node_info[QO_NODE_IDX (node)], QO_UNORDERED, 1.0);
  double fixed_cost, variable_cost, node_rows, hash_cost;

  if (plan == NULL)
    {
      return 0.0;		/* something wrong; give up */
    }

  fixed_cost = plan->fixed_cpu_cost + plan->fixed_io_cost;
  variable_cost = plan->variable_cpu_cost + plan->variable_io_cost;
  node_rows = (plan->info)->cardinality;
  hash_cost = (fixed_cost + variable_cost
	       + (MIN (rows, node_rows) * HJ_BUILD_CPU_OVERHEAD_FACTOR
		  + MAX (rows, node_rows) * HJ_PROBE_CPU_OVERHEAD_FACTOR) * QO_CPU_WEIGHT + HJ_MEM_ALLOC_CONSTANT);

  return MIN (fixed_cost + rows * variable_cost, hash_cost);
}

/*
 * planner_nodeset_join_cost () - cost to join the nodes that the partial join search did not reach
 *   return:
 *   planner(in):
 *   joined_info(in): the join they are added to
 *   nodeset(in):
 *
 * Note: they are added one by one, each by reading it whole or by an index with the keys of the rows joined before it,
 *	 the cheaper. Charging a big table for all of its pages where a few rows look it up made the search drop the join
 *	 orders that keep it for the end. A node that no index finds is charged for the join that takes it
 *	 (planner_node_scan_join_cost ()): its pages alone are far less than that join costs, and with the nodes that
 *	 an index finds made cheap, the search kept such a node for the end.
 */
static double
planner_nodeset_join_cost (QO_PLANNER * planner, QO_INFO * joined_info, BITSET * nodeset)
{
  double total_cost = 0.0;
  double rows = MAX (1.0, joined_info->cardinality);
  BITSET joined_nodes, rest_nodes;

  bitset_init (&joined_nodes, planner->env);
  bitset_init (&rest_nodes, planner->env);
  bitset_assign (&joined_nodes, &joined_info->nodes);
  bitset_assign (&rest_nodes, nodeset);

  while (!bitset_is_empty (&rest_nodes))
    {
      const double outer_rows = rows;
      QO_NODE *node = planner_next_joined_node (planner, &joined_nodes, &rest_nodes, &rows);
      double cost;

      if (node != NULL)
	{
	  cost = planner_node_join_cost (planner, node);
	  if (!(QO_NODE_HINT (node) & (PT_HINT_USE_HASH | PT_HINT_USE_MERGE)))
	    {
	      const double probe_cost = planner_index_probe_cost (planner, node, &joined_nodes, outer_rows);

	      if (probe_cost == DBL_MAX)
		{
		  cost = MAX (cost, planner_node_scan_join_cost (planner, node, outer_rows));
		}
	      else
		{
		  cost = MIN (cost, probe_cost);
		}
	    }
	}
      else
	{
	  /* not connected to the others */
	  node = QO_ENV_NODE (planner->env, bitset_first_member (&rest_nodes));
	  cost = planner_node_join_cost (planner, node);
	}

      total_cost += cost;
      bitset_add (&joined_nodes, QO_NODE_IDX (node));
      bitset_remove (&rest_nodes, QO_NODE_IDX (node));
    }

  bitset_delset (&joined_nodes);
  bitset_delset (&rest_nodes);

  return total_cost;
}

/*
 * planner_permutate () -
 *   return:
 *   planner(in):
 *   partition(in):
 *   hint(in):
 *   prev_head_node(in):
 *   visited_nodes(in):
 *   visited_rel_nodes(in):
 *   visited_terms(in):
 *   first_nodes(in):
 *   nested_path_nodes(in):
 *   remaining_nodes(in):
 *   remaining_terms(in):
 *   remaining_subqueries(in):
 *   num_path_inner(in):
 *   node_idxp(in):
 */
static void
planner_permutate (QO_PLANNER * planner, QO_PARTITION * partition, PT_HINT_ENUM hint, QO_NODE * prev_head_node,
		   BITSET * visited_nodes, BITSET * visited_rel_nodes, BITSET * visited_terms,
		   BITSET * nested_path_nodes, BITSET * remaining_nodes, BITSET * remaining_terms,
		   BITSET * remaining_subqueries, int num_path_inner, int *node_idxp)
{
  int i, j;
  BITSET_ITERATOR bi, bj;
  QO_INFO *head_info, *best_info;
  QO_NODE *head_node, *tail_node;
  QO_PLAN *best_plan;
  double best_cost, prev_best_cost;
  BITSET rest_nodes;

  bitset_init (&rest_nodes, planner->env);

  planner->best_info = NULL;	/* init */

  prev_best_cost = -1.0;	/* init */

  /* Now perform the actual search.  Entries in join_info will gradually be filled and refined within the calls to
   * examine_xxx_join(). When we finish, planner->best_info will hold information about the best ways discovered to
   * perform the entire join.
   */
  for (i = bitset_iterate (remaining_nodes, &bi); i != -1; i = bitset_next_member (&bi))
    {

      head_node = QO_ENV_NODE (planner->env, i);

      /* head node dependency check; */
      if (!qo_node_can_be_placed (planner, head_node, visited_nodes))
	{
	  /* head node represents dependent tables, so there is no way this combination can work in isolation.  Give up
	   * so we can try some other combinations.
	   */
	  continue;
	}

      if (bitset_is_empty (visited_nodes))
	{			/* not found outermost nodes */

	  head_info = qo_get_node_info (planner, head_node, visited_nodes);

	  /* init */
	  bitset_add (visited_nodes, QO_NODE_IDX (head_node));
	  bitset_add (visited_rel_nodes, QO_NODE_REL_IDX (head_node));
	  bitset_remove (remaining_nodes, QO_NODE_IDX (head_node));

	  bitset_union (visited_terms, &(head_info->terms));
	  bitset_difference (remaining_terms, &(head_info->terms));

	  for (j = bitset_iterate (remaining_nodes, &bj); j != -1; j = bitset_next_member (&bj))
	    {

	      tail_node = QO_ENV_NODE (planner->env, j);

	      /* tail node dependency check; */
	      if (!qo_node_can_be_placed (planner, tail_node, visited_nodes))
		{
		  continue;
		}

	      BITSET_CLEAR (*nested_path_nodes);

	      (void) planner_visit_node (planner, partition, hint, head_node, tail_node, visited_nodes,
					 visited_rel_nodes, visited_terms, nested_path_nodes, remaining_nodes,
					 remaining_terms, remaining_subqueries, num_path_inner);

	      /* join hint: force join left-to-right */
	      if (hint & PT_HINT_ORDERED)
		{
		  break;
		}
	    }

	  /* recover to original */
	  BITSET_CLEAR (*visited_nodes);
	  BITSET_CLEAR (*visited_rel_nodes);
	  bitset_add (remaining_nodes, QO_NODE_IDX (head_node));

	  bitset_difference (visited_terms, &(head_info->terms));
	  bitset_union (remaining_terms, &(head_info->terms));

	}
      else
	{			/* found some outermost nodes */

	  BITSET_CLEAR (*nested_path_nodes);

	  (void) planner_visit_node (planner, partition, hint, prev_head_node, head_node,	/* next tail node */
				     visited_nodes, visited_rel_nodes, visited_terms, nested_path_nodes,
				     remaining_nodes, remaining_terms, remaining_subqueries, num_path_inner);
	}

      if (node_idxp)
	{			/* is partial node visit */
	  best_info = planner->best_info;
	  if (best_info == NULL)
	    {			/* not found best plan */
	      continue;		/* skip and go ahead */
	    }

	  planner->bitmap_heap_pass = true;
	  best_plan = qo_find_best_plan_on_info (best_info, QO_UNORDERED, 1.0);
	  planner->bitmap_heap_pass = false;

	  if (best_plan == NULL)
	    {			/* unknown error */
	      break;		/* give up */
	    }

	  /* set best plan's cost */
	  best_cost =
	    best_plan->fixed_cpu_cost + best_plan->fixed_io_cost + best_plan->variable_cpu_cost +
	    best_plan->variable_io_cost;

	  /* apply rest nodes's cost */
	  bitset_assign (&rest_nodes, remaining_nodes);
	  bitset_difference (&rest_nodes, &(best_info->nodes));
	  best_cost += planner_nodeset_join_cost (planner, best_info, &rest_nodes);

	  if (prev_best_cost == -1.0	/* the first time */
	      || best_cost < prev_best_cost)
	    {
	      *node_idxp = QO_NODE_IDX (head_node);
	      prev_best_cost = best_cost;	/* found new best */
	    }

	  planner->best_info = NULL;	/* clear */
	}

      /* join hint: force join left-to-right */
      if (hint & PT_HINT_ORDERED)
	{
	  break;
	}
    }

  if (node_idxp)
    {				/* is partial node visit */
      planner->best_info = NULL;	/* clear */
    }

  bitset_delset (&rest_nodes);

  return;
}

/*
 * qo_planner_discard_candidate () - release a candidate plan and its planner
 *   return: nothing
 *   plan(in): candidate plan, or NULL
 *   planner(in): candidate planner, or NULL
 */
void
qo_planner_discard_candidate (QO_PLAN * plan, QO_PLANNER * planner)
{
  if (plan != NULL)
    {
      qo_plan_del_ref (plan);
    }
  if (planner != NULL)
    {
      qo_planner_free (planner);
    }
}

/*
 * qo_reset_index_skip_flags () - clear per-search index skip flags before a second search on the same env
 *   return: nothing
 *   env(in): optimizer environment
 */
static void
qo_reset_index_skip_flags (QO_ENV * env)
{
  QO_NODE_INDEX *ni;
  QO_INDEX_ENTRY *entry;
  int n, j;

  for (n = 0; n < env->Nnodes; n++)
    {
      ni = QO_NODE_INDEXES (QO_ENV_NODE (env, n));
      for (j = 0; ni != NULL && j < QO_NI_N (ni); j++)
	{
	  for (entry = QO_NI_ENTRY (ni, j)->head; entry != NULL; entry = entry->next)
	    {
	      entry->orderby_skip = false;
	      entry->groupby_skip = false;
	    }
	}
    }
}

/*
 * qo_planner_search () -
 *   return: best plan, or NULL
 *   env(in): optimizer environment
 *   try_merged_partitions(in): also search with multi-node key partitions merged and keep the cheaper plan
 */
QO_PLAN *
qo_planner_search (QO_ENV * env, bool try_merged_partitions)
{
  QO_PLANNER *planner, *merged_planner;
  QO_PLAN *plan, *merged_plan;
  bool use_merged;
  bool save_limit_guess_priced, save_sel_hist_used, save_sel_hist_fallback;

  planner = qo_alloc_planner (env);
  if (planner == NULL)
    {
      return NULL;
    }

  qo_info_nodes_init (env);
  qo_plans_init (env);
  plan = qo_search_planner (planner);
  qo_clean_planner (planner);

  if (try_merged_partitions)
    {
      /* Search the merged partition layout too and choose once by comparing the two final plans. Hold the unmerged
       * candidate on env while the second search runs so qo_env_free () releases it on QO_ABORT (). */
      save_limit_guess_priced = env->limit_guess_priced;
      save_sel_hist_used = env->sel_hist_used;
      save_sel_hist_fallback = env->sel_hist_fallback;
      env->alt_plan = plan;
      env->alt_planner = planner;
      env->planner = NULL;

      merged_planner = NULL;
      merged_plan = NULL;
      qo_reset_index_skip_flags (env);
      env->limit_guess_priced = false;
      env->sel_hist_used = false;
      env->sel_hist_fallback = false;

      if (qo_discover_partitions (env, true))
	{
	  merged_planner = qo_alloc_planner (env);
	  if (merged_planner != NULL)
	    {
	      merged_plan = qo_search_planner (merged_planner);
	      qo_clean_planner (merged_planner);
	    }
	}

      use_merged = (merged_plan != NULL && (plan == NULL || qo_plan_cmp (merged_plan, plan) == PLAN_COMP_LT));
      env->alt_plan = NULL;
      env->alt_planner = NULL;
      env->planner = NULL;

      if (use_merged)
	{
	  qo_planner_discard_candidate (plan, planner);
	  planner = merged_planner;
	  plan = merged_plan;
	  env->planner = planner;
	}
      else
	{
	  qo_planner_discard_candidate (merged_plan, merged_planner);
	  env->planner = planner;
	  env->limit_guess_priced = save_limit_guess_priced;
	  env->sel_hist_used = save_sel_hist_used;
	  env->sel_hist_fallback = save_sel_hist_fallback;
	  (void) qo_discover_partitions (env, false);
	}
    }

  if (plan != NULL)
    {
      qo_finalize_best_plan (planner, plan);
    }

  return plan;
}

/*
 * qo_generate_join_index_scan () -
 *   return:
 *   infop(in):
 *   join_type(in):
 *   outer_plan(in):
 *   inner(in):
 *   nodep(in):
 *   ni_entryp(in):
 *   indexable_terms(in):
 *   afj_terms(in):
 *   sarged_terms(in):
 *   pinned_subqueries(in):
 *   idx_join_cand(in/out): counts the idx-join plans built, whether or not they are kept
 */
static int
qo_generate_join_index_scan (QO_INFO * infop, JOIN_TYPE join_type, QO_PLAN * outer_plan, QO_INFO * inner,
			     QO_NODE * nodep, QO_NODE_INDEX_ENTRY * ni_entryp, BITSET * indexable_terms,
			     BITSET * afj_terms, BITSET * sarged_terms, BITSET * pinned_subqueries, int *idx_join_cand)
{
  QO_ENV *env;
  QO_INDEX_ENTRY *index_entryp;
  BITSET_ITERATOR iter;
  QO_TERM *termp;
  QO_PLAN *inner_plan;
  int i, t, last_t, j, n, seg, rangelist_term_idx;
  bool found_rangelist;
  BITSET range_terms;
  BITSET empty_terms;
  BITSET remaining_terms;

  if (nodep != NULL && QO_NODE_IS_CLASS_HIERARCHY (nodep))
    {
      /* Class hierarchies are split into scan blocks which cannot be used for index joins. However, if the class
       * hierarchy is a partitioning hierarchy, we can use an index join for inner joins, and for outer joins when
       * the partitions are walked per outer row, which returns the NULL row once (CBRD-27866)
       */
      if (!QO_NODE_IS_CLASS_PARTITIONED (nodep))
	{
	  return 0;
	}
      else if (join_type != JOIN_INNER && !qo_nl_inner_partitions_walk_per_row (nodep))
	{
	  return 0;
	}
    }
  env = infop->env;

  bitset_init (&range_terms, env);
  bitset_init (&empty_terms, env);
  bitset_init (&remaining_terms, env);

  bitset_assign (&remaining_terms, sarged_terms);

  /* pointer to QO_INDEX_ENTRY structure */
  index_entryp = (ni_entryp)->head;
  if (index_entryp->force < 0)
    {
      assert (false);
      return 0;
    }
  BITSET_CLEAR (index_entryp->multi_col_range_segs);

  found_rangelist = false;
  rangelist_term_idx = -1;
  for (i = qo_iss_join_start_col (env, index_entryp, indexable_terms); i < index_entryp->nsegs; i++)
    {
      seg = index_entryp->seg_idxs[i];
      if (seg == -1)
	{
	  break;
	}
      n = 0;
      last_t = -1;
      for (t = bitset_iterate (indexable_terms, &iter); t != -1; t = bitset_next_member (&iter))
	{
	  termp = QO_ENV_TERM (env, t);

	  /* check for always true dummy join term */
	  if (QO_TERM_CLASS (termp) == QO_TC_DUMMY_JOIN)
	    {
	      /* skip out from all terms */
	      bitset_remove (&remaining_terms, t);
	      continue;		/* do not add to range_terms */
	    }

	  if (QO_TERM_IS_FLAGED (termp, QO_TERM_MULTI_COLL_PRED))
	    {
	      /* case of multi column term ex) (a,b) in ... */
	      if (found_rangelist == true && QO_TERM_IDX (termp) != rangelist_term_idx)
		{
		  break;	/* already found. give up */
		}
	      for (j = 0; j < termp->multi_col_cnt; j++)
		{
		  if (QO_TERM_IS_FLAGED (termp, QO_TERM_RANGELIST))
		    {
		      found_rangelist = true;
		      rangelist_term_idx = QO_TERM_IDX (termp);
		    }
		  /* found term */
		  if (termp->multi_col_segs[j] == seg && BITSET_MEMBER (index_entryp->seg_equal_terms[i], t))
		    /* multi col term is only indexable when term's class is TC_SARG. so can use seg_equal_terms */
		    {
		      /* save last found term */
		      last_t = t;
		      /* found EQ term */
		      if (QO_TERM_IS_FLAGED (termp, QO_TERM_EQUAL_OP))
			{
			  bitset_add (&range_terms, t);
			  bitset_add (&(index_entryp->multi_col_range_segs), seg);
			  n++;
			}
		    }
		}
	    }
	  else
	    {
	      for (j = 0; j < termp->can_use_index; j++)
		{
		  /* found term */
		  if (QO_SEG_IDX (termp->index_seg[j]) == seg)
		    {
		      /* save last found term */
		      last_t = t;

		      /* found EQ term */
		      if (QO_TERM_IS_FLAGED (termp, QO_TERM_EQUAL_OP))
			{
			  if (QO_TERM_IS_FLAGED (termp, QO_TERM_RANGELIST))
			    {
			      if (found_rangelist == true)
				{
				  break;	/* already found. give up */
				}

			      /* is the first time */
			      found_rangelist = true;
			      rangelist_term_idx = QO_TERM_IDX (termp);
			    }

			  bitset_add (&range_terms, t);
			  n++;
			}

		      break;
		    }
		}
	    }

	  /* found EQ term. exit term-iteration loop */
	  if (n)
	    {
	      break;
	    }
	}

      /* not found EQ term. exit seg-iteration loop */
      if (n == 0)
	{
	  /* found term. add last non-EQ term */
	  if (last_t != -1)
	    {
	      if (found_rangelist == true)
		{
		  termp = QO_ENV_TERM (env, last_t);
		  if (QO_TERM_IS_FLAGED (termp, QO_TERM_RANGELIST))
		    {
		      break;	/* give up */
		    }
		}
	      bitset_add (&range_terms, last_t);
	    }
	  break;
	}
    }

  n = 0;
  if (!bitset_is_empty (&range_terms))
    {
      inner_plan = qo_index_scan_new (inner, nodep, ni_entryp, QO_SCANMETHOD_INDEX_SCAN, &range_terms, indexable_terms);

      if (inner_plan)
	{
	  /* an idx-join can be built from this index, whether or not the plan is kept below */
	  (*idx_join_cand)++;

	  /* now, key-filter is assigned; exclude key-range, key-filter terms from remaining terms */
	  bitset_difference (&remaining_terms, &range_terms);
	  bitset_difference (&remaining_terms, &(inner_plan->plan_un.scan.kf_terms));

	  n =
	    qo_check_plan_on_info (infop,
				   qo_join_new (infop, join_type, QO_JOINMETHOD_IDX_JOIN, outer_plan, inner_plan,
						&empty_terms, &empty_terms, afj_terms, &remaining_terms,
						pinned_subqueries, &empty_terms));
	}
    }

  BITSET_CLEAR (index_entryp->multi_col_range_segs);
  bitset_delset (&remaining_terms);
  bitset_delset (&empty_terms);
  bitset_delset (&range_terms);

  return n;
}

/*
 * qo_is_seq_scan ()
 *   return: true/false
 *   plan(in):
 */
bool
qo_is_seq_scan (QO_PLAN * plan)
{
  if (plan && plan->plan_type == QO_PLANTYPE_SCAN && plan->plan_un.scan.scan_method == QO_SCANMETHOD_SEQ_SCAN)
    {
      return true;
    }

  return false;
}

/*
 * qo_node_using_index_forced () - check whether the node carries an explicit
 *   USE INDEX / FORCE INDEX directive that points at a specific index
 *   return: true if a positive index hint (USE or FORCE) is present
 *   nodep(in): pointer to QO_NODE (node in the join graph)
 *
 * Note: IGNORE INDEX, USING INDEX ALL EXCEPT and USING INDEX NONE are not
 *   positive directives and return false. Used to decide whether the
 *   sequential scan plan may be skipped for a hinted node (CBRD-26906).
 */
static bool
qo_node_using_index_forced (QO_NODE * nodep)
{
  QO_USING_INDEX *uip;
  int j;

  uip = QO_NODE_USING_INDEX (nodep);
  if (uip == NULL)
    {
      return false;
    }

  for (j = 0; j < QO_UI_N (uip); j++)
    {
      int hint = QO_UI_FORCE (uip, j);

      if (hint == PT_IDX_HINT_USE || hint == PT_IDX_HINT_FORCE)
	{
	  return true;
	}
    }

  return false;
}

/*
 * qo_generate_seq_scan () - Generates sequential scan plan
 *   return: nothing
 *   infop(in): pointer to QO_INFO (environment info node which holds plans)
 *   nodep(in): pointer to QO_NODE (node in the join graph)
 */
static void
qo_generate_seq_scan (QO_INFO * infop, QO_NODE * nodep)
{
  int n;
  QO_PLAN *planp;
  bool plan_created = false;

  planp = qo_seq_scan_new (infop, nodep);

  n = qo_check_plan_on_info (infop, planp);
  if (n)
    {
      plan_created = true;
    }
}

/*
 * qo_is_iscan ()
 *   return: true/false
 *   plan(in):
 */
bool
qo_is_iscan (QO_PLAN * plan)
{
  if (plan && plan->plan_type == QO_PLANTYPE_SCAN
      && (plan->plan_un.scan.scan_method == QO_SCANMETHOD_INDEX_SCAN
	  || plan->plan_un.scan.scan_method == QO_SCANMETHOD_INDEX_SCAN_INSPECT))
    {
      return true;
    }

  return false;
}

/*
 * qo_generate_limit_drive_scan () - an index scan of a joined table charged for the rows it reads before a LIMIT
 *				     without ORDER BY
 *   return: void
 *   infop(in): info of the node
 *   nodep(in): node in the join graph
 *   ni_entryp(in): node index entry
 *   range_terms(in): the key range
 *
 * Note: CBRD-29096. The plan of the same scan charged whole is generated as ever; see qo_plan_drives_limit_only ().
 */
static void
qo_generate_limit_drive_scan (QO_INFO * infop, QO_NODE * nodep, QO_NODE_INDEX_ENTRY * ni_entryp, BITSET * range_terms)
{
  QO_PLANNER *planner = infop->planner;
  QO_PLAN *planp;

  if (infop->env->Nnodes == 1 || planner->unordered_limit_fraction >= 1.0)
    {
      return;
    }

  planner->limit_drive_costing = true;
  planp = qo_index_scan_new (infop, nodep, ni_entryp, QO_SCANMETHOD_INDEX_SCAN, range_terms, NULL);
  planner->limit_drive_costing = false;

  if (planp != NULL && !qo_plan_drives_limit_only (planp))
    {
      /* charged whole: the same plan as the one already generated */
      qo_plan_release (planp);
      return;
    }
  (void) qo_check_plan_on_info (infop, planp);
}

/*
 * qo_index_seg_terms () - the WHERE terms a key range of the index may take, from a column on
 *   return: the column after the last one they reach
 *   index_entry(in):
 *   start_column(in): the first column of the key range
 *   seg_terms(out): the terms; they stop at the first column with no equal term, which they include
 */
static int
qo_index_seg_terms (QO_INDEX_ENTRY * index_entry, int start_column, BITSET * seg_terms)
{
  int nsegs;

  BITSET_CLEAR (*seg_terms);
  for (nsegs = start_column; nsegs < index_entry->nsegs; nsegs++)
    {
      bitset_union (seg_terms, &(index_entry->seg_equal_terms[nsegs]));
      bitset_union (seg_terms, &(index_entry->seg_other_terms[nsegs]));

      if (bitset_is_empty (&(index_entry->seg_equal_terms[nsegs])))
	{
	  if (!bitset_is_empty (&(index_entry->seg_other_terms[nsegs])))
	    {
	      nsegs++;		/* include this term */
	    }
	  break;
	}
    }

  return nsegs;
}

/*
 * qo_generate_index_scan () - With index information, generates index scan plan
 *   return: num of index scan plans
 *   infop(in): pointer to QO_INFO (environment info node which holds plans)
 *   nodep(in): pointer to QO_NODE (node in the join graph)
 *   ni_entryp(in): pointer to QO_NODE_INDEX_ENTRY (node index entry)
 *   start_column(in): the first index column of the key range; an index skip scan skips the columns before it
 *   nsegs(in):
 */
static int
qo_generate_index_scan (QO_INFO * infop, QO_NODE * nodep, QO_NODE_INDEX_ENTRY * ni_entryp, int start_column, int nsegs)
{
  QO_INDEX_ENTRY *index_entryp;
  BITSET_ITERATOR iter;
  int i, t, n, normal_index_plan_n = 0;
  QO_PLAN *planp;
  BITSET range_terms;
  BITSET seg_other_terms;

  bitset_init (&range_terms, infop->env);
  bitset_init (&seg_other_terms, infop->env);

  /* pointer to QO_INDEX_ENTRY structure */
  index_entryp = (ni_entryp)->head;
  if (index_entryp->force < 0)
    {
      assert (false);
      return 0;
    }
  BITSET_CLEAR (index_entryp->multi_col_range_segs);

  if (QO_ENTRY_MULTI_COL (index_entryp))
    {
      assert (nsegs >= 1);
      ;				/* nop */
    }
  else
    {
      assert (nsegs == 1);
      assert (index_entryp->is_iss_candidate == 0);
      assert (!(index_entryp->ils_prefix_len > 0));
    }

  for (i = start_column; i < nsegs - 1; i++)
    {
      t = bitset_first_member (&(index_entryp->seg_equal_terms[i]));
      bitset_add (&range_terms, t);

      /* add multi_col_range_segs */
      if (QO_TERM_IS_FLAGED (QO_ENV_TERM (infop->env, t), QO_TERM_MULTI_COLL_PRED))
	{
	  bitset_add (&(index_entryp->multi_col_range_segs), index_entryp->seg_idxs[i]);
	}
    }

  /* for each terms associated with the last segment */
  t = bitset_iterate (&(index_entryp->seg_equal_terms[nsegs - 1]), &iter);
  for (; t != -1; t = bitset_next_member (&iter))
    {
      bitset_add (&range_terms, t);
      /* add multi_col_range_segs */
      if (QO_TERM_IS_FLAGED (QO_ENV_TERM (infop->env, t), QO_TERM_MULTI_COLL_PRED))
	{
	  bitset_add (&(index_entryp->multi_col_range_segs), index_entryp->seg_idxs[nsegs - 1]);
	}

      /* generate index scan plan */
      planp = qo_index_scan_new (infop, nodep, ni_entryp, QO_SCANMETHOD_INDEX_SCAN, &range_terms, NULL);

      n = qo_check_plan_on_info (infop, planp);
      if (n)
	{
	  normal_index_plan_n++;	/* include index skip scan */
	}
      qo_generate_bitmap_heap_scan (infop, nodep, ni_entryp, &range_terms);
      qo_generate_limit_drive_scan (infop, nodep, ni_entryp, &range_terms);

      /* is it safe to ignore the result of qo_check_plan_on_info()? */
      bitset_remove (&range_terms, t);
      if (QO_TERM_IS_FLAGED (QO_ENV_TERM (infop->env, t), QO_TERM_MULTI_COLL_PRED))
	{
	  bitset_remove (&(index_entryp->multi_col_range_segs), index_entryp->seg_idxs[nsegs - 1]);
	}
    }

  bitset_assign (&seg_other_terms, &(index_entryp->seg_other_terms[nsegs - 1]));
  for (t = bitset_iterate (&seg_other_terms, &iter); t != -1; t = bitset_next_member (&iter))
    {
      bitset_add (&range_terms, t);

      /* generate index scan plan */
      planp = qo_index_scan_new (infop, nodep, ni_entryp, QO_SCANMETHOD_INDEX_SCAN, &range_terms, NULL);

      n = qo_check_plan_on_info (infop, planp);
      if (n)
	{
	  normal_index_plan_n++;	/* include index skip scan */
	}
      qo_generate_bitmap_heap_scan (infop, nodep, ni_entryp, &range_terms);
      qo_generate_limit_drive_scan (infop, nodep, ni_entryp, &range_terms);

      /* is it safe to ignore the result of qo_check_plan_on_info()? */
      bitset_remove (&range_terms, t);
    }

  BITSET_CLEAR (index_entryp->multi_col_range_segs);
  bitset_delset (&seg_other_terms);
  bitset_delset (&range_terms);

  return normal_index_plan_n;
}

/*
 * qo_generate_loose_index_scan () -
 *   return: num of index loosed scan plans
 *   infop(in): pointer to QO_INFO (environment info node which holds plans)
 *   nodep(in): pointer to QO_NODE (node in the join graph)
 *   ni_entryp(in): pointer to QO_NODE_INDEX_ENTRY (node index entry)
 */
static int
qo_generate_loose_index_scan (QO_INFO * infop, QO_NODE * nodep, QO_NODE_INDEX_ENTRY * ni_entryp)
{
  QO_INDEX_ENTRY *index_entryp;
  int n = 0;
  QO_PLAN *planp;
  BITSET range_terms;

  bitset_init (&range_terms, infop->env);

  /* pointer to QO_INDEX_ENTRY structure */
  index_entryp = (ni_entryp)->head;
  if (index_entryp->force < 0)
    {
      assert (false);
      return 0;
    }

  assert (bitset_is_empty (&(index_entryp->seg_equal_terms[0])));
  assert (index_entryp->ils_prefix_len > 0);
  assert (QO_ENTRY_MULTI_COL (index_entryp));
  assert (index_entryp->cover_segments == true);
  assert (index_entryp->is_iss_candidate == false);

  assert (bitset_is_empty (&range_terms));

  planp = qo_index_scan_new (infop, nodep, ni_entryp, QO_SCANMETHOD_INDEX_SCAN, &range_terms, NULL);

  n = qo_check_plan_on_info (infop, planp);

  bitset_delset (&range_terms);

  return n;
}

/*
 * qo_generate_sort_limit_plan () - generate SORT_LIMIT plans
 * return : number of plans generated
 * env (in)	:
 * infop (in)	: info for the plan
 * subplan (in) : subplan over which to generate the SORT_LIMIT plan
 */
static int
qo_generate_sort_limit_plan (QO_ENV * env, QO_INFO * infop, QO_PLAN * subplan)
{
  int n;
  QO_PLAN *plan;

  if (subplan->order != QO_UNORDERED && subplan->plan_type != QO_PLANTYPE_SCAN)
    {
      /* Do not put a SORT_LIMIT plan over an ordered plan because we have to keep the ordered principle. At best, we
       * can place a SORT_LIMIT plan directly under an ordered one. An index scan only declares its key order.
       */
      return 0;
    }

  plan = qo_sort_new (subplan, QO_UNORDERED, SORT_LIMIT);
  if (plan == NULL)
    {
      return 0;
    }
  n = qo_check_plan_on_info (infop, plan);
  return n;
}

/*
 * qo_has_is_not_null_term () - Check if whether a given node has sarg term
 *                              with not null operation
 *   return: 1 if it is found, otherwise 0
 *   node(in): pointer to QO_NODE
 */
static int
qo_has_is_not_null_term (QO_NODE * node)
{
  QO_ENV *env;
  QO_TERM *term;
  PT_NODE *expr;
  int i;
  bool found;

  assert (node != NULL && node->env != NULL);
  if (node == NULL || node->env == NULL)
    {
      return 0;
    }

  env = QO_NODE_ENV (node);
  for (i = 0; i < env->nterms; i++)
    {
      term = QO_ENV_TERM (env, i);

      /* term should belong to the given node */
      if (!bitset_intersects (&(QO_TERM_SEGS (term)), &(QO_NODE_SEGS (node))))
	{
	  continue;
	}

      /* the scan returns the rows that such a term drops: they are numbered first */
      if (QO_TERM_CLASS (term) == QO_TC_TOTALLY_AFTER_JOIN)
	{
	  continue;
	}

      expr = QO_TERM_PT_EXPR (term);
      if (!PT_IS_EXPR_NODE (expr))
	{
	  continue;
	}

      found = false;
      while (expr)
	{
	  if (expr->info.expr.op == PT_IS_NOT_NULL)
	    {
	      found = true;
	    }
	  else if (expr->info.expr.op == PT_IS_NULL)
	    {
	      found = false;
	      break;
	    }

	  expr = expr->or_next;
	}

      /* return if one of sarg term has not null operation */
      if (found)
	{
	  return 1;
	}
    }
  return 0;
}

/*
 * qo_search_planner () -
 *   return:
 *   planner(in):
 */
static QO_PLAN *
qo_search_planner (QO_PLANNER * planner)
{
  int i, j, nsegs;
  bool broken;
  QO_PLAN *plan;
  QO_NODE *node;
  QO_INFO *info;
  BITSET_ITERATOR si;
  int subq_idx;
  QO_SUBQUERY *subq;
  QO_NODE_INDEX *node_index;
  QO_NODE_INDEX_ENTRY *ni_entry;
  QO_INDEX_ENTRY *index_entry;
  BITSET seg_terms;
  BITSET nodes, subqueries, remaining_subqueries;
  int join_info_bytes;
  int n, normal_index_plan_n;
  int start_column = 0;
  PT_NODE *tree = NULL;
  bool special_index_scan = false;
  bool iss_orderby_skip, iss_groupby_skip;

  bitset_init (&nodes, planner->env);
  bitset_init (&subqueries, planner->env);
  bitset_init (&remaining_subqueries, planner->env);

  planner->worst_plan = qo_worst_new (planner->env);
  if (planner->worst_plan == NULL)
    {
      plan = NULL;
      goto end;
    }

  planner->worst_info = qo_alloc_info (planner, &nodes, &nodes, &nodes, QO_INFINITY, QO_INFINITY);
  (planner->worst_plan)->info = planner->worst_info;
  (void) qo_plan_add_ref (planner->worst_plan);

  /*
   * At this point, N (and node), S (and seg), E (and edge), and
   * EQ (and eqclass) have been initialized; we now need to set up the
   * various info vectors.
   *
   * For the time being, we assume that N is never "too large", and we
   * go ahead and allocate the full join_info vector of M elements.
   */
  if (planner->N > 1)
    {
      planner->M =
	QO_PARTITION_M_OFFSET (&planner->partition[planner->P - 1]) +
	QO_JOIN_INFO_SIZE (&planner->partition[planner->P - 1]);

      join_info_bytes = planner->M * sizeof (QO_INFO *);
      if (join_info_bytes > 0)
	{
	  planner->join_info = (QO_INFO **) malloc (join_info_bytes);
	  if (planner->join_info == NULL)
	    {
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (size_t) join_info_bytes);
	      plan = NULL;
	      goto end;
	    }
	}
      else
	{
	  plan = NULL;
	  goto end;
	}

      memset (planner->join_info, 0, join_info_bytes);
    }

  bitset_assign (&remaining_subqueries, &(planner->all_subqueries));

  /*
   * Add appropriate scan plans for each node.
   */
  planner->node_info = NULL;
  if (planner->N > 0)
    {
      size_t size = sizeof (QO_INFO *) * planner->N;

      planner->node_info = (QO_INFO **) malloc (size);
      if (planner->node_info == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, size);
	  plan = NULL;
	  goto end;
	}

      /* filled in before the search for the SEMI JOIN inners that may be joined the other way round
       * (qo_prepare_distinct_info ()) */
      planner->distinct_info = (QO_INFO **) malloc (size);
      if (planner->distinct_info == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, size);
	  plan = NULL;
	  goto end;
	}
      memset (planner->distinct_info, 0, size);
    }

  for (i = 0; i < (signed) planner->N; ++i)
    {
      node = &planner->node[i];
      BITSET_CLEAR (nodes);
      bitset_add (&nodes, i);
      planner->node_info[i] =
	qo_alloc_info (planner, &nodes, &QO_NODE_SARGS (node), &QO_NODE_EQCLASSES (node),
		       QO_NODE_SELECTIVITY (node) * (double) QO_NODE_NCARD (node), (double) QO_NODE_NCARD (node));

      if (planner->node_info[i] == NULL)
	{
	  plan = NULL;
	  goto end;
	}

      BITSET_CLEAR (subqueries);
      for (subq_idx = bitset_iterate (&remaining_subqueries, &si); subq_idx != -1; subq_idx = bitset_next_member (&si))
	{
	  subq = &planner->subqueries[subq_idx];
	  if (bitset_is_empty (&subq->nodes)	/* uncorrelated */
	      || (bitset_subset (&nodes, &(subq->nodes))	/* correlated */
		  && bitset_subset (&(QO_NODE_SARGS (node)), &(subq->terms))))
	    {
	      bitset_add (&subqueries, subq_idx);
	      bitset_remove (&remaining_subqueries, subq_idx);
	    }
	}
      bitset_assign (&(QO_NODE_SUBQUERIES (node)), &subqueries);
    }

  /*
   * Check all of the terms to determine which are eligible to serve as
   * index scans.
   */
  for (i = 0; i < (signed) planner->N; i++)
    {
      node = &planner->node[i];
      info = planner->node_info[QO_NODE_IDX (node)];

      node_index = QO_NODE_INDEXES (node);

      /* Set special_index_scan to true if spec if flagged as: 1. Scan for b-tree key info. 2. Scan for b-tree node
       * info. These are special cases which need index scan forced.
       */
      special_index_scan = PT_SPEC_SPECIAL_INDEX_SCAN (QO_NODE_ENTITY_SPEC (node));
      if (special_index_scan)
	{
	  /* Make sure there is only one index entry */
	  assert (node_index != NULL && QO_NI_N (node_index) == 1);
	  ni_entry = QO_NI_ENTRY (node_index, 0);
	  n =
	    qo_check_plan_on_info (info,
				   qo_index_scan_new (info, node, ni_entry, QO_SCANMETHOD_INDEX_SCAN_INSPECT, NULL,
						      NULL));
	  assert (n == 1);
	  continue;
	}

      /*
       *  It is possible that this node will not have indexes.  This would
       *  happen (for instance) if the node represented a derived table.
       *  There is no purpose looking for index scans for a node without
       *  indexes so skip the search in this case.
       */
      normal_index_plan_n = 0;

      if (node_index != NULL)
	{
	  bitset_init (&seg_terms, planner->env);

	  for (j = 0; j < QO_NI_N (node_index); j++)
	    {
	      ni_entry = QO_NI_ENTRY (node_index, j);
	      index_entry = (ni_entry)->head;
	      if (index_entry->force < 0)
		{
		  continue;	/* is disabled index; skip and go ahead */
		}

	      /* an index skip scan of the WHERE terms is one more plan on the index, made before the others so that it
	       * keeps a tie */
	      iss_orderby_skip = iss_groupby_skip = false;
	      if (index_entry->is_iss_candidate)
		{
		  bool orderby_skip = index_entry->orderby_skip;
		  bool groupby_skip = index_entry->groupby_skip;

		  start_column = index_entry->iss_skip_cols;
		  nsegs = qo_index_seg_terms (index_entry, start_column, &seg_terms);
		  bitset_intersect (&seg_terms, &(QO_NODE_SARGS (node)));
		  if (!bitset_is_empty (&seg_terms))
		    {
		      normal_index_plan_n += qo_generate_index_scan (info, node, ni_entry, start_column, nsegs);
		    }

		  /* a skip scan that skips the sort must not keep the full scans of the index that skip it from being
		   * made: they cost less when the skipped columns have many values */
		  iss_orderby_skip = index_entry->orderby_skip;
		  iss_groupby_skip = index_entry->groupby_skip;
		  index_entry->orderby_skip = orderby_skip;
		  index_entry->groupby_skip = groupby_skip;
		}

	      /* seg_terms will contain all the indexable terms that refer segments from this node; stops at the first
	       * one that has no equals or other terms
	       */
	      start_column = 0;
	      nsegs = qo_index_seg_terms (index_entry, start_column, &seg_terms);
	      bitset_intersect (&seg_terms, &(QO_NODE_SARGS (node)));

	      n = 0;		/* init */

	      if (!bitset_is_empty (&seg_terms))
		{
		  assert (nsegs > 0);

		  n = qo_generate_index_scan (info, node, ni_entry, start_column, nsegs);
		  normal_index_plan_n += n;
		}
	      else if (index_entry->constraints->filter_predicate && index_entry->force > 0)
		{
		  assert (bitset_is_empty (&seg_terms));

		  /* Currently, CUBRID does not allow null values in index. The filter index expression must contain at
		   * least one term different than "is null". Otherwise, the index will be empty. Having at least one
		   * term different than "is null" in a filter index expression, the user knows from beginning that
		   * null values can't appear when scan filter index.
		   */

		  n =
		    qo_check_plan_on_info (info,
					   qo_index_scan_new (info, node, ni_entry, QO_SCANMETHOD_INDEX_SCAN,
							      &seg_terms, NULL));
		  normal_index_plan_n += n;
		}
	      else if (index_entry->ils_prefix_len > 0)
		{
		  assert (bitset_is_empty (&seg_terms));

		  n = qo_generate_loose_index_scan (info, node, ni_entry);
		  normal_index_plan_n += n;
		}
	      else
		{
		  assert (bitset_is_empty (&seg_terms));

		  /* if the index didn't normally skipped the order by, we try the new plan, maybe this will be better.
		   * DO NOT generate a order by index if there is no order by! Skip generating index from order by if
		   * multi_range_opt is true (multi range optimized plan is already better)
		   */
		  tree = QO_ENV_PT_TREE (info->env);
		  if (tree == NULL)
		    {
		      assert (false);	/* is invalid case */
		      continue;	/* nop */
		    }

		  if (tree->info.query.q.select.connect_by != NULL || qo_is_prefix_index (index_entry))
		    {
		      continue;	/* nop; go ahead */
		    }

		  /* if the index didn't normally skipped the group/order by, we try the new plan, maybe this will be
		   * better. DO NOT generate if there is no group/order by!
		   */
		  if (!n && !index_entry->groupby_skip && tree->info.query.q.select.group_by
		      && qo_validate_index_for_sort (info->env, ni_entry, SORT_GROUPBY))
		    {
		      n =
			qo_check_plan_on_info (info,
					       qo_index_scan_new (info, node, ni_entry,
								  QO_SCANMETHOD_INDEX_GROUPBY_SCAN, &seg_terms, NULL));
		    }

		  if (!n && !index_entry->orderby_skip && !tree->info.query.q.select.group_by
		      && tree->info.query.order_by && qo_validate_index_for_sort (info->env, ni_entry, SORT_ORDERBY))
		    {
		      n =
			qo_check_plan_on_info (info,
					       qo_index_scan_new (info, node, ni_entry,
								  QO_SCANMETHOD_INDEX_ORDERBY_SCAN, &seg_terms, NULL));
		    }

		  /* CBRD-27469: a full index scan that supplies the rows in the PARTITION BY + ORDER BY order of an
		   * analytic function lets the analytic evaluation skip its sort; the sort it saves is charged to
		   * the sequential scan in qo_plan_cmp (). */
		  if (!n && qo_index_covers_analytic_sort (info->env, node, ni_entry, false))
		    {
		      n =
			qo_check_plan_on_info (info,
					       qo_index_scan_new (info, node, ni_entry,
								  QO_SCANMETHOD_INDEX_ANALYTIC_SCAN, &seg_terms, NULL));
		    }

		  /* a full scan that hands a merge join its key order */
		  if (qo_is_full_iscan_candidate (info->env, node, ni_entry))
		    {
		      QO_PLAN *full_plan;

		      full_plan = qo_index_scan_new (info, node, ni_entry, QO_SCANMETHOD_INDEX_SCAN, &seg_terms, NULL);
		      if (full_plan != NULL && full_plan->order == QO_UNORDERED)
			{
			  qo_plan_release (full_plan);
			  full_plan = NULL;
			}
		      n += qo_check_plan_on_info (info, full_plan);
		    }

		  /* CBRD-26906: an interesting-order (group-by / order-by skip) index
		   * scan also means the hinted index is usable, so a positive index
		   * hint that only provides ordering (no key-range) still suppresses
		   * the sequential scan below. */
		  normal_index_plan_n += n;
		}

	      index_entry->orderby_skip = index_entry->orderby_skip || iss_orderby_skip;
	      index_entry->groupby_skip = index_entry->groupby_skip || iss_groupby_skip;
	    }

	  bitset_delset (&seg_terms);
	}

      /* Create a sequential scan plan for each node.
       *
       * CBRD-26906: When the user explicitly directs an index with USE/FORCE
       * INDEX and an index scan plan was generated for this node (a normal,
       * filter, loose, or interesting-order group-by/order-by skip scan), skip
       * the sequential scan so the cost model cannot override the hint. (Before
       * CBRD-24044 the sequential scan was skipped whenever any normal index plan
       * existed; here that skip is restricted to the explicitly hinted case.)
       */
      if (normal_index_plan_n > 0 && qo_node_using_index_forced (node))
	{
	  ;			/* honor the index hint; no sequential scan */
	}
      else
	{
	  qo_generate_seq_scan (info, node);
	}

      if (QO_ENV_USE_SORT_LIMIT (planner->env) && QO_NODE_SORT_LIMIT_CANDIDATE (node))
	{
	  /* generate a stop plan over the current best plan of the */
	  QO_PLAN *best_plan;
	  best_plan = qo_find_best_plan_on_info (info, QO_UNORDERED, 1.0);
	  if (best_plan->plan_type == QO_PLANTYPE_SCAN && !qo_plan_multi_range_opt (best_plan)
	      && !qo_is_iscan_from_groupby (best_plan))
	    {
	      qo_generate_sort_limit_plan (planner->env, info, best_plan);
	    }
	}
    }

  /* a SEMI JOIN inner that may be joined the other way round needs its plan ready before the search starts */
  qo_prepare_distinct_info (planner);

  /*
   * Now remaining_subqueries should contain only entries that depend
   * on more than one class.
   */

  if (planner->P > 1)
    {
      size_t size = sizeof (QO_INFO *) * planner->P;

      planner->cp_info = (QO_INFO **) malloc (size);
      if (planner->cp_info == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, size);
	  plan = NULL;
	  goto end;
	}

      for (i = 0; i < (signed) planner->P; i++)
	{
	  planner->cp_info[i] = NULL;
	}
    }

  broken = false;
  for (i = 0; i < (signed) planner->P; ++i)
    {
      /*
       * If any partition fails, give up.  We'll have to build an
       * unoptimized plan elsewhere.
       */
      if (qo_search_partition (planner, &planner->partition[i], QO_UNORDERED, &remaining_subqueries) == NULL)
	{
	  for (j = 0; j < i; ++j)
	    {
	      qo_plan_del_ref (planner->partition[j].plan);
	      qo_plan_del_ref (planner->partition[j].groupby_skip_plan);
	    }
	  broken = true;
	  break;
	}
    }
  plan = broken ? NULL : qo_combine_partitions (planner, &remaining_subqueries);

end:

  bitset_delset (&nodes);
  bitset_delset (&subqueries);
  bitset_delset (&remaining_subqueries);

  return plan;
}

/*
 * qo_finalize_best_plan () - apply winning-plan index and hint marks once after plan selection
 *   return: nothing
 *   planner(in): winning planner
 *   plan(in): winning top-level plan
 */
static void
qo_finalize_best_plan (QO_PLANNER * planner, QO_PLAN * plan)
{
  QO_PLAN *groupby_plan;
  PT_NODE *tree;

  /* a GROUP BY without a LIMIT may have ORDER BY / DISTINCT sorts above the join that skips it (CBRD-27187) */
  groupby_plan = plan;
  while (groupby_plan->plan_type == QO_PLANTYPE_SORT
	 && (groupby_plan->plan_un.sort.sort_type == SORT_ORDERBY
	     || groupby_plan->plan_un.sort.sort_type == SORT_DISTINCT))
    {
      groupby_plan = groupby_plan->plan_un.sort.subplan;
    }

  if (groupby_plan->groupby_skip_join)
    {
      /* the chosen join skips the GROUP BY in its driving scan's order (CBRD-27685); mark it before
       * qo_set_use_desc () reads the flag */
      QO_PLAN *driving = qo_groupby_skip_driving_scan (groupby_plan);

      assert (driving != NULL && driving->plan_un.scan.index != NULL);
      driving->plan_un.scan.index->head->groupby_skip = true;
    }
  else
    {
      while (groupby_plan->plan_type == QO_PLANTYPE_SORT)
	{
	  groupby_plan = groupby_plan->plan_un.sort.subplan;
	}
      if (groupby_plan->plan_type == QO_PLANTYPE_SCAN && groupby_plan->plan_un.scan.index != NULL
	  && groupby_plan->plan_un.scan.index->head->iss_eligible)
	{
	  /* the index skip scan and the other plans of the index share the entry, and they may read it the other way */
	  groupby_plan->plan_un.scan.index->head->groupby_skip = groupby_plan->groupby_skip_scan;
	}
    }

  if (plan->use_iscan_descending == true && qo_plan_multi_range_opt (plan) == false)
    {
      qo_set_use_desc (plan);
    }
  qo_set_sort_limit_use_desc (plan);
  (void) qo_walk_plan_tree (plan, qo_set_iss_hint_direction, NULL);

  tree = QO_ENV_PT_TREE (planner->env);
  assert (tree != NULL);

  if (tree->info.query.q.select.hint & PT_HINT_USE_IDX_DESC)
    {
      /* check direction of the first order by column. */
      if (tree->info.query.order_by != NULL && tree->info.query.q.select.connect_by == NULL)
	{
	  /* if we have order by and the hint, we allow the hint only if we have order by descending on first column.
	   * Otherwise we clear it */
	  if (tree->info.query.order_by->info.sort_spec.asc_or_desc == PT_ASC)
	    {
	      tree->info.query.q.select.hint &= ~PT_HINT_USE_IDX_DESC;
	    }
	}

      /* check direction of the first order by column. */
      if (tree->info.query.q.select.group_by != NULL)
	{
	  /* if we have group by and the hint, we allow the hint only if we have group by descending on first column.
	   * Otherwise we clear it */
	  if (tree->info.query.q.select.group_by->info.sort_spec.asc_or_desc == PT_ASC)
	    {
	      tree->info.query.q.select.hint &= ~PT_HINT_USE_IDX_DESC;
	    }
	}
    }

  /* some indexes may be marked with multi range optimization (as candidates) However, if the chosen top plan is not
   * marked as using multi range optimization it means that the optimization has been invalidated, or maybe another
   * plan was chosen. Make sure to un-mark indexes in this case
   */
  if (!qo_plan_multi_range_opt (plan))
    {
      qo_walk_plan_tree (plan, qo_unset_multi_range_optimization, NULL);
      if (plan->info->env != NULL && plan->info->env->multi_range_opt_candidate)
	{
	  plan->multi_range_opt_use = PLAN_MULTI_RANGE_OPT_CAN_USE;
	}
    }

  qo_walk_plan_tree (plan, qo_unset_hint_use_desc_idx, NULL);

  /* an index entry is shared by the plans of its node, and every top plan accepted to skip the ORDER BY marked the
   * entries of its scans (qo_set_orderby_skip ()), the ones a chosen sort plan reads among them (a scan so marked is
   * not read in parallel, and reverses a key list of a descending ORDER BY); the chosen plan alone marks them
   * (CBRD-28111) */
  {
    QO_ENV *env = planner->env;
    QO_NODE_INDEX *ni;
    QO_INDEX_ENTRY *entry;
    QO_PLAN *top;
    int n, j;
    bool yn = true;

    for (n = 0; n < env->Nnodes; n++)
      {
	ni = QO_NODE_INDEXES (QO_ENV_NODE (env, n));
	for (j = 0; ni != NULL && j < QO_NI_N (ni); j++)
	  {
	    for (entry = QO_NI_ENTRY (ni, j)->head; entry != NULL; entry = entry->next)
	      {
		entry->orderby_skip = false;
	      }
	  }
      }

    for (top = plan; top != NULL && top->plan_type == QO_PLANTYPE_SORT; top = top->plan_un.sort.subplan)
      ;
    if (top != NULL && top->skip_orderby_opt == QO_PLAN_SKIP_ORDERBY_USE)	/* accepted by qo_top_plan_new () */
      {
	qo_walk_plan_tree (top, qo_set_orderby_skip, &yn);
      }
  }
}


/*
 * qo_clean_planner () -
 *   return:
 *   planner(in):
 */
static void
qo_clean_planner (QO_PLANNER * planner)
{
  /*
   * This cleans up everything that isn't needed for the surviving
   * plan.  In particular, it will give back all excess QO_PLAN
   * structures that we have allocated during the search.  All
   * detachable QO_INFO should already have been detached, so we don't
   * worry about them here.
   */
  planner->cleanup_needed = false;
  bitset_delset (&(planner->all_subqueries));
  bitset_delset (&(planner->final_segs));
  qo_plans_teardown (planner->env);
}

/* Bounds on the tables considered at a time during a join (the join unit level). The upper
 * bound is the level a small join is planned at exactly; the lower bound keeps a pass wide
 * enough to compare a join of two nodes at all.
 */
#define QO_JOIN_UNIT_MAX  8
#define QO_JOIN_UNIT_MIN  2

/* Budget for one partition's partial join search, in enumerated node subsets.
 *
 * Calibrated from measured planning times of an n-table equi-join chain (release build, one row
 * per table): 12 tables 1.8 s, 14 tables 5.1 s, 16 tables 12.4 s, 18 tables 29.7 s -- all at
 * level 8 -- against the enumeration the cost model below predicts, so the sizes that used to
 * run tens or hundreds of seconds are held to a fraction of a second.
 *
 * The value has a floor that must be respected: it has to cover a 37-table join at level 3,
 * 37 * SUM (j <= 3) C (37, j) = 313501, because level 3 is what the table-count staircase gave
 * 26..37 tables. Below that, 34..37 tables come out at level 2 -- a search narrower than before
 * this change, for join sizes that were never slow to plan. Raising the budget past the current
 * value buys a wider search for 15..25 tables at the cost of planning time.
 */
#define QO_JOIN_ENUM_BUDGET  ((double) 320000)

/*
 * qo_join_unit_from_budget () - how many tables to consider at a time in the partial join search
 *   return: join unit level, in [QO_JOIN_UNIT_MIN, MIN (QO_JOIN_UNIT_MAX, nodes_cnt)]
 *   nodes_cnt(in): number of nodes (tables) in the partition
 *
 * The partial search fixes one more node per pass and enumerates the node subsets that extend
 * the fixed prefix up to the join unit level, so a pass costs about SUM (j <= level) C (n, j)
 * plan-generation steps and the whole search about n times that.
 *
 * Deriving the level from a table-count staircase (8 up to 25 tables, then 3, then 2) makes
 * that product jump by orders of magnitude at the step boundaries: 25 tables enumerate ~1.4e6
 * subsets per pass at level 8 while 26 tables enumerate ~3e3 at level 3, so adding one table
 * to a query made it several orders of magnitude cheaper to plan -- 25 tables took 452 s and
 * 1.66 GB where 26 took 0.12 s. The staircase also spends the whole budget on the join sizes
 * just below a step and almost none just above it, which is backwards: the larger join is the
 * one that needs the search.
 *
 * Pick the largest level whose estimated enumeration fits one budget instead: planning cost is
 * then bounded for every join size and the boundary is smooth. With the budget below the levels
 * are unchanged up to 14 tables, taper from there (15 at level 7, 16 at 6, 18 at 5, 20 and 22 at
 * 4) and never fall below the staircase's own value for the sizes it had already given up on
 * (25..37 at level 3, 38 and up at 2).
 */
static int
qo_join_unit_from_budget (int nodes_cnt)
{
  int max_level = MIN (QO_JOIN_UNIT_MAX, nodes_cnt);
  int level, chosen = QO_JOIN_UNIT_MIN;
  double subsets_at_level = 1.0;	/* C (nodes_cnt, level) */
  double subsets_up_to_level = 0.0;	/* SUM (j <= level) C (nodes_cnt, j) */

  for (level = 1; level <= max_level; level++)
    {
      subsets_at_level = subsets_at_level * (double) (nodes_cnt - level + 1) / (double) level;
      subsets_up_to_level += subsets_at_level;

      if ((double) nodes_cnt * subsets_up_to_level > QO_JOIN_ENUM_BUDGET)
	{
	  break;
	}
      chosen = level;
    }

  return MIN (MAX (chosen, QO_JOIN_UNIT_MIN), max_level);
}

/*
 * qo_search_partition_join () -
 *   return:
 *   planner(in):
 *   partition(in):
 *   remaining_subqueries(in):
 */
static QO_INFO *
qo_search_partition_join (QO_PLANNER * planner, QO_PARTITION * partition, BITSET * remaining_subqueries)
{
  QO_ENV *env;
  int i, nodes_cnt, node_idx;
  PT_NODE *tree;
  PT_HINT_ENUM hint;
  QO_TERM *term;
  QO_NODE *node;
  int num_path_inner;
  QO_INFO *visited_info;
  BITSET visited_nodes;
  BITSET visited_rel_nodes;
  BITSET visited_terms;
  BITSET nested_path_nodes;
  BITSET remaining_nodes;
  BITSET remaining_terms;

  env = planner->env;
  bitset_init (&visited_nodes, env);
  bitset_init (&visited_rel_nodes, env);
  bitset_init (&visited_terms, env);
  bitset_init (&nested_path_nodes, env);
  bitset_init (&remaining_nodes, env);
  bitset_init (&remaining_terms, env);

  /* include useful nodes */
  bitset_assign (&remaining_nodes, &(QO_PARTITION_NODES (partition)));
  nodes_cnt = bitset_cardinality (&remaining_nodes);

  num_path_inner = 0;		/* init */

  /* include useful terms */
  for (i = 0; i < (signed) planner->T; i++)
    {
      term = &planner->term[i];
      if (QO_TERM_CLASS (term) == QO_TC_TOTALLY_AFTER_JOIN)
	{
	  continue;		/* skip and go ahead */
	}

      if (bitset_subset (&remaining_nodes, &(QO_TERM_NODES (term))))
	{
	  bitset_add (&remaining_terms, i);
	  if (QO_TERM_CLASS (term) == QO_TC_PATH)
	    {
	      num_path_inner++;	/* path-expr sargs */
	    }
	}

    }				/* for (i = ...) */

  /* set hint info */
  tree = QO_ENV_PT_TREE (env);
  hint = tree->info.query.q.select.hint;

  /* set #tables consider at a time */
  if (num_path_inner || (hint & PT_HINT_ORDERED))
    {
      /* inner join type path term exist; WHERE x.y.z = ? or there is a SQL hint ORDERED */
      planner->join_unit = nodes_cnt;	/* give up */
    }
  else
    {
      planner->join_unit = qo_join_unit_from_budget (nodes_cnt);
    }

  /* STEP 1: do join search with visited nodes */

  node = NULL;			/* init */

  while (1)
    {
      node_idx = -1;		/* init */
      (void) planner_permutate (planner, partition, hint, node,	/* previous head node */
				&visited_nodes, &visited_rel_nodes, &visited_terms, &nested_path_nodes,
				&remaining_nodes, &remaining_terms, remaining_subqueries, num_path_inner,
				(planner->join_unit < nodes_cnt) ? &node_idx
				/* partial join search */
				: NULL /* total join search */ );
      if (planner->best_info)
	{			/* OK */
	  break;		/* found best total join plan */
	}

      if (planner->join_unit >= nodes_cnt)
	{
	  /* something wrong for total join search */
	  break;		/* give up */
	}
      else
	{
	  if (node_idx == -1)
	    {
	      /* something wrong for partial join search; rollback and retry total join search */
	      bitset_union (&remaining_nodes, &visited_nodes);
	      bitset_union (&remaining_terms, &visited_terms);

	      BITSET_CLEAR (nested_path_nodes);
	      BITSET_CLEAR (visited_nodes);
	      BITSET_CLEAR (visited_rel_nodes);
	      BITSET_CLEAR (visited_terms);

	      /* set #tables consider at a time */
	      planner->join_unit = nodes_cnt;

	      /* STEP 2: do total join search without visited nodes */

	      continue;
	    }
	}

      /* at here, still do partial join search */

      /* extract the outermost nodes at this join level */
      node = QO_ENV_NODE (env, node_idx);
      bitset_add (&visited_nodes, node_idx);
      bitset_add (&visited_rel_nodes, QO_NODE_REL_IDX (node));
      bitset_remove (&remaining_nodes, node_idx);

      /* extract already used terms at this join level */
      if (bitset_cardinality (&visited_nodes) == 1)
	{
	  /* current prefix has only one node */
	  visited_info = planner->node_info[node_idx];
	}
      else
	{
	  /* current prefix has two or more nodes */
	  visited_info = planner->join_info[QO_INFO_INDEX (QO_PARTITION_M_OFFSET (partition), visited_rel_nodes)];
	}

      if (visited_info == NULL)
	{			/* something wrong */
	  break;		/* give up */
	}

      bitset_assign (&visited_terms, &(visited_info->terms));
      bitset_difference (&remaining_terms, &(visited_info->terms));

      planner->join_unit++;	/* increase join unit level */

    }

  bitset_delset (&visited_rel_nodes);
  bitset_delset (&visited_nodes);
  bitset_delset (&visited_terms);
  bitset_delset (&nested_path_nodes);
  bitset_delset (&remaining_nodes);
  bitset_delset (&remaining_terms);

  return planner->best_info;
}

/*
 * qo_search_partition () -
 *   return:
 *   planner(in):
 *   partition(in):
 *   order(in):
 *   remaining_subqueries(in):
 */
static QO_PLAN *
qo_search_partition (QO_PLANNER * planner, QO_PARTITION * partition, QO_EQCLASS * order, BITSET * remaining_subqueries)
{
  int i, nodes_cnt;

  nodes_cnt = bitset_cardinality (&(QO_PARTITION_NODES (partition)));

  /* nodes are multi if there is a join to be done. If not, this is just a degenerate search to determine which of the
   * indexes (if available) to use for the (single) class involved in the query.
   */
  if (nodes_cnt > 1)
    {
      planner->best_info = qo_search_partition_join (planner, partition, remaining_subqueries);
    }
  else
    {
      QO_NODE *node;

      i = bitset_first_member (&(QO_PARTITION_NODES (partition)));
      node = QO_ENV_NODE (planner->env, i);
      planner->best_info = planner->node_info[QO_NODE_IDX (node)];
    }

  if (planner->env->dump_enable)
    {
      qo_dump_planner_info (planner, partition, stdout);
    }

  if (planner->best_info)
    {
      QO_PLAN *groupby_skip_plan;

      planner->bitmap_heap_pass = true;
      QO_PARTITION_PLAN (partition) = qo_plan_finalize (qo_find_best_plan_on_info (planner->best_info, order, 1.0));
      planner->bitmap_heap_pass = false;

      /* the cartesian product of the partitions may also start from the plan kept to drive a GROUP BY skip
       * (qo_combine_partitions ()), which the best plan is not (CBRD-27187) */
      groupby_skip_plan = qo_find_groupby_skip_outer_on_info (planner->best_info);
      if (groupby_skip_plan != NULL && groupby_skip_plan != QO_PARTITION_PLAN (partition))
	{
	  QO_PARTITION_GROUPBY_SKIP_PLAN (partition) = qo_plan_finalize (groupby_skip_plan);
	}
      else
	{
	  QO_PARTITION_GROUPBY_SKIP_PLAN (partition) = NULL;
	}
    }
  else
    {
      QO_PARTITION_PLAN (partition) = NULL;
      QO_PARTITION_GROUPBY_SKIP_PLAN (partition) = NULL;
    }

  /* Now clean up after ourselves.  Free all of the plans that aren't part of the winner for this partition, but retain
   * the nodes: they contain information that the winning plan requires.
   */

  if (nodes_cnt > 1)
    {
      QO_INFO *info;

      for (info = planner->info_list; info; info = info->next)
	{
	  if (bitset_subset (&(QO_PARTITION_NODES (partition)), &(info->nodes)))
	    {
	      qo_detach_info (info);
	    }
	}
    }
  else
    {				/* single class */
      for (i = 0; i < (signed) planner->N; i++)
	{
	  if (BITSET_MEMBER (QO_PARTITION_NODES (partition), i))
	    {
	      qo_detach_info (planner->node_info[i]);
	    }
	}
    }

  return QO_PARTITION_PLAN (partition);
}

/*
 * sort_partitions () -
 *   return:
 *   planner(in):
 */
static void
sort_partitions (QO_PLANNER * planner)
{
  int i, j;
  QO_PARTITION *i_part, *j_part;
  QO_PARTITION tmp;

  for (i = 1; i < (signed) planner->P; ++i)
    {
      i_part = &planner->partition[i];
      for (j = 0; j < i; ++j)
	{
	  j_part = &planner->partition[j];
	  /*
	   * If the higher partition (i_part) supplies something that
	   * the lower partition (j_part) needs, swap them.
	   */
	  if (bitset_intersects (&(QO_PARTITION_NODES (i_part)), &(QO_PARTITION_DEPENDENCIES (j_part))))
	    {
	      tmp = *i_part;
	      *i_part = *j_part;
	      *j_part = tmp;
	    }
	}
    }
}

/*
 * qo_combine_partitions () -
 *   return:
 *   planner(in):
 *   reamining_subqueries(in):
 */
static QO_PLAN *
qo_combine_partitions (QO_PLANNER * planner, BITSET * reamining_subqueries)
{
  QO_PARTITION *partition = planner->partition;
  QO_PLAN *plan, *t_plan;
  BITSET nodes;
  BITSET terms;
  BITSET eqclasses;
  BITSET sarged_terms;
  BITSET subqueries;
  BITSET_ITERATOR bi;
  int i, t, s;
  double cardinality, total_rows;
  QO_PLAN *next_plan, *groupby_skip_plan;

  bitset_init (&nodes, planner->env);
  bitset_init (&terms, planner->env);
  bitset_init (&eqclasses, planner->env);
  bitset_init (&sarged_terms, planner->env);
  bitset_init (&subqueries, planner->env);

  /*
   * Order the partitions by dependency information.  We could probably
   * undertake a more sophisticated search here that takes the
   * remaining sargable terms into account, but this code is probably
   * hardly ever exercised anyway, and this query is already known to
   * be a loser, so don't worry about it.
   */
  sort_partitions (planner);

  for (i = 0; i < (signed) planner->P; ++i)
    {
      (QO_PARTITION_PLAN (&planner->partition[i]))->refcount--;
    }

  /* a plan kept to drive a GROUP BY skip (qo_search_partition ()) can do it only as the outermost of the nested
   * loops, from the first partition (CBRD-27187) */
  groupby_skip_plan = QO_PARTITION_GROUPBY_SKIP_PLAN (partition);
  if (groupby_skip_plan != NULL)
    {
      groupby_skip_plan->refcount--;
    }
  for (i = 1; i < (signed) planner->P; ++i)
    {
      qo_plan_del_ref (QO_PARTITION_GROUPBY_SKIP_PLAN (&planner->partition[i]));
    }

  /*
   * DON'T initialize these until after the sorting is done.
   */
  plan = QO_PARTITION_PLAN (partition);
  cardinality = (plan->info)->cardinality;
  total_rows = (plan->info)->total_rows;

  bitset_assign (&nodes, &((plan->info)->nodes));
  bitset_assign (&terms, &((plan->info)->terms));
  bitset_assign (&eqclasses, &((plan->info)->eqclasses));

  for (++partition, i = 1; i < (signed) planner->P; ++partition, ++i)
    {
      next_plan = QO_PARTITION_PLAN (partition);

      bitset_union (&nodes, &((next_plan->info)->nodes));
      bitset_union (&terms, &((next_plan->info)->terms));
      bitset_union (&eqclasses, &((next_plan->info)->eqclasses));
      cardinality *= (next_plan->info)->cardinality;
      total_rows *= (next_plan->info)->total_rows;

      planner->cp_info[i] = qo_alloc_info (planner, &nodes, &terms, &eqclasses, cardinality, total_rows);

      for (t = planner->E; t < (signed) planner->T; ++t)
	{
	  if (!bitset_is_empty (&(QO_TERM_NODES (&planner->term[t]))) && !BITSET_MEMBER (terms, t)
	      && bitset_subset (&nodes, &(QO_TERM_NODES (&planner->term[t])))
	      && (QO_TERM_CLASS (&planner->term[t]) != QO_TC_TOTALLY_AFTER_JOIN))
	    {
	      bitset_add (&sarged_terms, t);
	    }
	}

      BITSET_CLEAR (subqueries);
      for (s = bitset_iterate (reamining_subqueries, &bi); s != -1; s = bitset_next_member (&bi))
	{
	  QO_SUBQUERY *subq = &planner->subqueries[s];
	  if (bitset_subset (&nodes, &(subq->nodes)) && bitset_subset (&sarged_terms, &(subq->terms)))
	    {
	      bitset_add (&subqueries, s);
	      bitset_remove (reamining_subqueries, s);
	    }
	}

      plan = qo_cp_new (planner->cp_info[i], plan, next_plan, &sarged_terms, &subqueries);
      if (groupby_skip_plan != NULL)
	{
	  groupby_skip_plan = qo_cp_new (planner->cp_info[i], groupby_skip_plan, next_plan, &sarged_terms, &subqueries);
	}
      qo_detach_info (planner->cp_info[i]);
      BITSET_CLEAR (sarged_terms);
    }

  /* the top plan that skips the GROUP BY saves the sort the other pays (qo_top_plan_new ()) */
  if (groupby_skip_plan != NULL)
    {
      if (plan != NULL && qo_plan_cmp (groupby_skip_plan, plan) == PLAN_COMP_LT)
	{
	  qo_plan_release (plan);
	  plan = groupby_skip_plan;
	}
      else
	{
	  qo_plan_release (groupby_skip_plan);
	}
    }

  /*
   * Now finalize the topmost node of the tree.
   */
  if (plan != NULL)
    {
      qo_plan_finalize (plan);
    }

  for (i = planner->E; i < (signed) planner->T; ++i)
    {
      /* a term that reads no node goes to the topmost plan, except the ON condition of an outer or anti join
       * (QO_TC_DURING_JOIN): planner_visit_node () evaluates it at that join. On a plan above the join, the cross
       * join of the partitions or a join over it, it would also filter the rows the join preserves, and a false
       * condition would leave no row */
      if (bitset_is_empty (&(QO_TERM_NODES (&planner->term[i])))
	  && QO_TERM_CLASS (&planner->term[i]) != QO_TC_DURING_JOIN)
	{
	  bitset_add (&sarged_terms, i);
	}
    }

  /* skip empty sort plan */
  for (t_plan = plan; t_plan && t_plan->plan_type == QO_PLANTYPE_SORT; t_plan = t_plan->plan_un.sort.subplan)
    {
      if (!bitset_is_empty (&(t_plan->sarged_terms)))
	{
	  break;
	}
    }

  if (t_plan)
    {
      bitset_union (&(t_plan->sarged_terms), &sarged_terms);
    }
  else if (plan != NULL)
    {
      /* invalid plan structure. occur error */
      qo_plan_discard (plan);
      plan = NULL;
    }

  bitset_delset (&nodes);
  bitset_delset (&terms);
  bitset_delset (&eqclasses);
  bitset_delset (&sarged_terms);
  bitset_delset (&subqueries);

  return plan;
}

/*
 * qo_cast_keeps_value () - does a cast give every value of its operand back as it is?
 *   return: true for a widening of the same kind of value
 *   cast(in): PT_CAST expression
 *   arg(in): its operand
 *
 * Note: an integer into an integer type at least as wide, and a VARCHAR, or a CHAR constant, into a VARCHAR at
 *	 least as long, of the same collation and codeset. Such a cast is what makes the members of a UNION ALL
 *	 view one type (CBRD-28538). A cast that converts between kinds, shortens, pads (CHAR) or changes the
 *	 collation may change the value or how it compares, and is kept.
 */
static bool
qo_cast_keeps_value (PT_NODE * cast, PT_NODE * arg)
{
  PT_TYPE_ENUM to = cast->type_enum;
  PT_NODE *to_type;
  PT_COLL_INFER arg_coll, cast_coll;
  int to_prec, from_prec;

  switch (arg->type_enum)
    {
    case PT_TYPE_SMALLINT:
      return (to == PT_TYPE_SMALLINT || to == PT_TYPE_INTEGER || to == PT_TYPE_BIGINT);
    case PT_TYPE_INTEGER:
      return (to == PT_TYPE_INTEGER || to == PT_TYPE_BIGINT);
    case PT_TYPE_BIGINT:
      return (to == PT_TYPE_BIGINT);
    case PT_TYPE_VARCHAR:
    case PT_TYPE_CHAR:
      break;
    default:
      return false;
    }

  if (to != PT_TYPE_VARCHAR || (arg->type_enum == PT_TYPE_CHAR && arg->node_type != PT_VALUE))
    {
      return false;
    }

  /* the same collation: a column's (coercible, L1, so its level alone does not tell) or an expression's is its own,
   * and a cast to another one compares its values differently; a constant's, unless COLLATE gives it one, follows the
   * column it is compared with */
  if (!pt_get_collation_info (arg, &arg_coll) || !pt_get_collation_info (cast, &cast_coll)
      || arg_coll.codeset != cast_coll.codeset
      || (arg_coll.coll_id != cast_coll.coll_id
	  && (arg_coll.coerc_level == PT_COLLATION_NOT_COERC
	      || (arg->node_type != PT_VALUE && arg->node_type != PT_HOST_VAR))))
    {
      return false;
    }

  to_type = (cast->info.expr.cast_type != NULL) ? cast->info.expr.cast_type : cast->data_type;
  if (to_type == NULL)
    {
      return false;
    }
  to_prec = to_type->info.data_type.precision;
  if (to_prec == TP_FLOATING_PRECISION_VALUE)
    {
      return true;
    }

  if (arg->data_type != NULL)
    {
      from_prec = arg->data_type->info.data_type.precision;
    }
  else if (arg->node_type == PT_VALUE && !DB_IS_NULL (&arg->info.value.db_value))
    {
      from_prec = db_get_string_length (&arg->info.value.db_value);
    }
  else
    {
      return false;
    }

  return (from_prec != TP_FLOATING_PRECISION_VALUE && from_prec <= to_prec);
}

/*
 * qo_strip_value_preserving_cast () - a predicate operand without the casts that keep its values
 *   return: the operand under such casts, or node itself
 *   node(in): an operand of a predicate
 *
 * Note: the selectivity estimators read the statistics and the histogram of a bare column only (qo_classify ());
 *	 a column under a cast that keeps its values has the same distribution, and a constant under one the same
 *	 value. The predicate itself is not changed.
 */
static PT_NODE *
qo_strip_value_preserving_cast (PT_NODE * node)
{
  while (node != NULL && node->node_type == PT_EXPR && node->info.expr.op == PT_CAST
	 && node->info.expr.arg1 != NULL && qo_cast_keeps_value (node, node->info.expr.arg1))
    {
      node = node->info.expr.arg1;
    }

  return node;
}

/*
 * qo_operand_value () - the value a predicate operand stands for in the selectivity estimates
 *   return: the value, or NULL when the operand has none here (a column, an expression, a subquery, a host variable
 *	     out of range, a cast of a constant this does not compute)
 *   parser(in):
 *   node(in): an operand of a predicate; casts that keep its value are looked through
 *   column(in): the column the operand is compared with, or NULL
 *   buf(in/out): storage for a value computed here; the caller clears it with pr_clear_value () when done with the
 *		  result
 *
 * Note: the comparison, equality, BETWEEN and range estimates and the bind-value plan watch (bind_card_arg_value ())
 *	 take the value of a constant or a host variable from here, so they agree on it. The LIKE, RLIKE, IN-list and
 *	 HAVING estimates still read their operands themselves (qo_in_list_elem_value (), qo_having_value ()).
 *	 A constant under a cast that changes its value (CAST ('2026-01-02' AS DATETIME), and the cast a view keeps from
 *	 the string constant of its definition) is not folded before the optimizer: a cast is folded only when it is
 *	 flagged PT_EXPR_INFO_CAST_SHOULD_FOLD. It has one value all the same, and this computes it the way constant
 *	 folding would (pt_evaluate_db_value_expr ()), so the histogram prices it as it prices that constant.
 *	 The histogram keys a value by its own type (histogram_extract_key ()), so the computed value is used only when
 *	 its type is the column's, and only for a number or a date and time: a string or a bit string also compares by
 *	 its collation and padding. A number or a date and time is held in the DB_VALUE itself, so an estimate that is
 *	 abandoned (QO_ABORT) before the caller clears buf leaks nothing. A cast that cannot be computed, or computes
 *	 NULL, leaves the default selectivity with no error behind: the statement raises it when it runs, as before.
 */
DB_VALUE *
qo_operand_value (PARSER_CONTEXT * parser, PT_NODE * node, PT_NODE * column, DB_VALUE * buf)
{
  PT_NODE *arg;
  TP_DOMAIN *domain;
  TP_DOMAIN_STATUS status;
  DB_TYPE type;

  node = qo_strip_value_preserving_cast (node);
  if (node == NULL)
    {
      return NULL;
    }

  switch (qo_classify (node))
    {
    case PC_HOST_VAR:
      {
	int idx = node->info.host_var.index;

	if (parser->host_variables == NULL || idx < 0 || idx >= parser->host_var_count + parser->auto_param_count)
	  {
	    return NULL;
	  }
	return &parser->host_variables[idx];
      }
    case PC_CONST:
      return &node->info.value.db_value;
    default:
      break;
    }

  /* CAST (constant AS type) compared with a column of that type */
  if (column == NULL || qo_classify (column) != PC_ATTR || node->node_type != PT_EXPR
      || node->info.expr.op != PT_CAST || node->info.expr.arg1 == NULL)
    {
      return NULL;
    }
  arg = qo_strip_value_preserving_cast (node->info.expr.arg1);
  if (qo_classify (arg) != PC_CONST || DB_IS_NULL (&arg->info.value.db_value))
    {
      return NULL;
    }
  type = pt_type_enum_to_db (node->type_enum);
  if (type != pt_type_enum_to_db (column->type_enum) || !(TP_IS_NUMERIC_TYPE (type) || TP_IS_DATE_OR_TIME_TYPE (type)))
    {
      return NULL;
    }

  /* an estimate must not fail the statement or leave an error to it */
  er_stack_push ();
  domain = pt_node_to_db_domain (parser, node, NULL);
  if (domain != NULL)
    {
      domain = tp_domain_cache (domain);
    }
  if (domain == NULL || TP_DOMAIN_TYPE (domain) != type)
    {
      er_stack_pop ();
      return NULL;
    }
  if (PT_EXPR_INFO_IS_FLAGED (node, PT_EXPR_INFO_CAST_WRAP | PT_EXPR_INFO_CAST_NOFAIL))
    {
      status = tp_value_cast (&arg->info.value.db_value, buf, domain, false);
    }
  else
    {
      /* a CAST the user wrote truncates a longer string, as the server's T_CAST does */
      status = tp_value_cast_force (&arg->info.value.db_value, buf, domain, false);
    }
  er_stack_pop ();

  /* a NaN bound matches no row, and the histogram reads it as past every value (a range from it would read as all
   * rows): keep the default as for a NaN host variable (CBRD-28746) */
  if (status != DOMAIN_COMPATIBLE || DB_IS_NULL (buf)
      || (DB_VALUE_TYPE (buf) == DB_TYPE_DOUBLE && isnan (db_get_double (buf)))
      || (DB_VALUE_TYPE (buf) == DB_TYPE_FLOAT && isnan (db_get_float (buf))))
    {
      pr_clear_value (buf);
      return NULL;
    }
  return buf;
}

/*
 * qo_comparison_values () - the classes of the two sides of a comparison and the value of the side compared with a
 *			     column
 *   return: nothing
 *   parser(in):
 *   lhs(in), rhs(in): the two sides, with the casts that keep their values stripped
 *   pc_lhs(out), pc_rhs(out): their classes (qo_classify ()); a cast of a constant that qo_operand_value () computes
 *			      is PC_CONST
 *   lhs_value(out), rhs_value(out): the value of the side compared with a column, or NULL
 *   buf(in/out): storage for a computed value, cleared by the caller with pr_clear_value (). One is enough: a side is
 *		  computed only against a column on the other side, so at most one of the two is.
 */
static void
qo_comparison_values (PARSER_CONTEXT * parser, PT_NODE * lhs, PT_NODE * rhs, PRED_CLASS * pc_lhs, PRED_CLASS * pc_rhs,
		      DB_VALUE ** lhs_value, DB_VALUE ** rhs_value, DB_VALUE * buf)
{
  *pc_lhs = qo_classify (lhs);
  *pc_rhs = qo_classify (rhs);

  *rhs_value = (*pc_lhs == PC_ATTR) ? qo_operand_value (parser, rhs, lhs, buf) : NULL;
  *lhs_value = (*pc_rhs == PC_ATTR) ? qo_operand_value (parser, lhs, rhs, buf) : NULL;
  if (*rhs_value != NULL && *pc_rhs == PC_OTHER)
    {
      *pc_rhs = PC_CONST;
    }
  if (*lhs_value != NULL && *pc_lhs == PC_OTHER)
    {
      *pc_lhs = PC_CONST;
    }
}

/*
 * qo_expr_selectivity () -
 *   return: double
 *   env(in): optimizer environment
 *   pt_expr(in): expression to evaluate
 */
double
qo_expr_selectivity (QO_ENV * env, PT_NODE * pt_expr)
{
  double lhs_selectivity, rhs_selectivity, selectivity, total_selectivity;
  PT_NODE *node, *nf_arg;
  bool not_null_calculated = false;

  QO_ASSERT (env, pt_expr != NULL);
  QO_ASSERT (env, pt_expr->node_type == PT_EXPR);

  selectivity = 0.0;
  total_selectivity = 0.0;

  /* traverse OR list */
  for (node = pt_expr; node; node = node->or_next)
    {
      if (node->node_type != PT_EXPR)
	{
	  /* rewrites can replace a disjunct with a folded constant VALUE node (e.g.
	   * qo_reduce_equality_terms substituting an equality into a sibling term); it has no
	   * expr fields to read. A true constant makes the whole disjunction always true;
	   * a false one contributes nothing to an OR. */
	  if (node->node_type == PT_VALUE && !pt_false_search_condition (QO_ENV_PARSER (env), node))
	    {
	      total_selectivity = 1.0;
	    }
	  continue;
	}

      /* per-node: an IS [NOT] NULL node must not suppress the null-correction of its siblings */
      not_null_calculated = false;

      /* per-disjunct reset: an operator with no case below must contribute the default guess;
       * without this it reuses the previous disjunct's selectivity (or the 0.0 initializer when
       * it is the first disjunct), which turns the whole term into a zero-row estimate. The
       * guess is not histogram-derived; the default case below marks the fallback. */
      selectivity = DEFAULT_SELECTIVITY;

      switch (node->info.expr.op)
	{
	case PT_OR:
	  lhs_selectivity = qo_expr_selectivity (env, node->info.expr.arg1);
	  rhs_selectivity = qo_expr_selectivity (env, node->info.expr.arg2);
	  selectivity = qo_or_selectivity (env, lhs_selectivity, rhs_selectivity);
	  break;

	case PT_AND:
	  lhs_selectivity = qo_expr_selectivity (env, node->info.expr.arg1);
	  rhs_selectivity = qo_expr_selectivity (env, node->info.expr.arg2);
	  selectivity = qo_and_selectivity (env, lhs_selectivity, rhs_selectivity);
	  break;

	case PT_NOT:
	  lhs_selectivity = qo_expr_selectivity (env, node->info.expr.arg1);
	  selectivity = qo_not_selectivity (env, lhs_selectivity);
	  break;

	case PT_EQ:
	  selectivity = qo_equal_selectivity (env, node);
	  break;

	case PT_NE:
	  lhs_selectivity = qo_equal_selectivity (env, node);
	  selectivity = qo_not_selectivity (env, lhs_selectivity);
	  break;

	case PT_NULLSAFE_EQ:
	  selectivity = qo_equal_selectivity (env, node);
	  break;

	case PT_GE:
	case PT_GT:
	case PT_LT:
	case PT_LE:
	  selectivity = qo_comp_selectivity (env, node);
	  break;

	case PT_BETWEEN:
	  selectivity = qo_between_selectivity (env, node);
	  break;

	case PT_NOT_BETWEEN:
	  lhs_selectivity = qo_between_selectivity (env, node);
	  selectivity = qo_not_selectivity (env, lhs_selectivity);
	  break;

	case PT_RANGE:
	  selectivity = qo_range_selectivity (env, node);
	  break;

	case PT_LIKE_ESCAPE:
	  env->sel_hist_fallback = true;
	  selectivity = (double) prm_get_float_value (PRM_ID_LIKE_TERM_SELECTIVITY);
	  break;
	case PT_LIKE:
	  {
	    selectivity = qo_like_selectivity (env, node);
	    break;
	  }
	case PT_NOT_LIKE:
	  {
	    selectivity = 1 - qo_like_selectivity (env, node);
	    break;
	  }
	case PT_RLIKE:
	case PT_RLIKE_BINARY:
	  selectivity = qo_rlike_selectivity (env, node);
	  break;

	case PT_NOT_RLIKE:
	case PT_NOT_RLIKE_BINARY:
	  lhs_selectivity = qo_rlike_selectivity (env, node);
	  selectivity = qo_not_selectivity (env, lhs_selectivity);
	  break;

	case PT_SETNEQ:
	case PT_SETEQ:
	case PT_SUPERSETEQ:
	case PT_SUPERSET:
	case PT_SUBSET:
	case PT_SUBSETEQ:
	case PT_IS:
	case PT_XOR:
	  env->sel_hist_fallback = true;
	  selectivity = DEFAULT_SELECTIVITY;
	  break;

	case PT_IS_NOT:
	  env->sel_hist_fallback = true;
	  selectivity = qo_not_selectivity (env, DEFAULT_SELECTIVITY);
	  break;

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
	case PT_IS_IN:
	  env->sel_hist_fallback = true;
	  selectivity = qo_all_some_in_selectivity (env, node);
	  break;

	case PT_IS_NOT_IN:
	  env->sel_hist_fallback = true;
	  lhs_selectivity = qo_all_some_in_selectivity (env, node);
	  selectivity = qo_not_selectivity (env, lhs_selectivity);
	  break;

	case PT_IS_NULL:
	  env->sel_hist_fallback = true;
	  nf_arg = qo_strip_value_preserving_cast (node->info.expr.arg1);
	  if (nf_arg->node_type == PT_NAME && nf_arg->info.name.null_frequency >= 0.0)
	    {
	      selectivity = nf_arg->info.name.null_frequency;
	    }
	  else
	    {
	      selectivity = DEFAULT_NULL_SELECTIVITY;
	    }
	  not_null_calculated = true;
	  break;

	case PT_IS_NOT_NULL:
	  env->sel_hist_fallback = true;
	  nf_arg = qo_strip_value_preserving_cast (node->info.expr.arg1);
	  if (nf_arg->node_type == PT_NAME && nf_arg->info.name.null_frequency >= 0.0)
	    {
	      selectivity = nf_arg->info.name.null_frequency;
	    }
	  else
	    {
	      selectivity = DEFAULT_NULL_SELECTIVITY;
	    }
	  selectivity = 1 - selectivity;
	  not_null_calculated = true;
	  break;

	case PT_EXISTS:
	  selectivity = DEFAULT_EXISTS_SELECTIVITY;	/* make a guess */
	  break;

	default:
	  /* fall-through operator: selectivity stays at the per-disjunct DEFAULT_SELECTIVITY
	   * reset above -- a guess, so keep the term from being tagged histogram-derived */
	  env->sel_hist_fallback = true;
	  break;
	}

      /* Only PT_EXPR nodes have valid info.expr.arg1/arg2. The or_next chain can also hold
       * non-expr nodes (e.g. a constant-folded PT_VALUE such as "(299<502 or 299>937)"), whose
       * info.expr union members are garbage; dereferencing arg1/arg2 on those crashes. A constant
       * predicate has no column null-fraction to restore, so skipping the correction is correct. */
      if (!not_null_calculated && PT_IS_EXPR_NODE (node))
	{
	  /* the histogram estimators return a NON-null-conditional selectivity; restore the
	   * all-rows fraction with the CURRENT node's columns. Using the chain head (pt_expr)
	   * here applied the head's null fraction to every sibling, so a high-null column
	   * behind a null-free head kept its conditional selectivity (inflated by 1/(1-nf)). */
	  {
	    /* a qualified reference kept as a PT_DOT_ chain resolves to its terminal name node --
	     * the same unwrap the histogram readers apply, so the correction cannot be skipped
	     * for an argument whose estimate was histogram-based */
	    PT_NODE *corr_arg1 = pt_get_end_path_node (qo_strip_value_preserving_cast (node->info.expr.arg1));
	    PT_NODE *corr_arg2 = pt_get_end_path_node (qo_strip_value_preserving_cast (node->info.expr.arg2));

	    bool nf1_known = (corr_arg1 != NULL && corr_arg1->node_type == PT_NAME
			      && corr_arg1->info.name.null_frequency >= 0.0);
	    bool nf2_known = (corr_arg2 != NULL && corr_arg2->node_type == PT_NAME
			      && corr_arg2->info.name.null_frequency >= 0.0);

	    if (node->info.expr.op == PT_NULLSAFE_EQ && nf1_known && nf2_known)
	      {
		/* a null-safe equality (<=>) also matches the two sides' NULL rows: scale the
		 * non-null equality estimate to the non-null pair fraction, then add the
		 * NULL-NULL pair mass that plain equality never produces */
		double nf1 = corr_arg1->info.name.null_frequency;
		double nf2 = corr_arg2->info.name.null_frequency;

		selectivity = selectivity * (1 - nf1) * (1 - nf2) + nf1 * nf2;
	      }
	    else
	      {
		if (nf1_known)
		  {
		    selectivity = selectivity * (1 - corr_arg1->info.name.null_frequency);
		  }
		if (nf2_known)
		  {
		    selectivity = selectivity * (1 - corr_arg2->info.name.null_frequency);
		  }
	      }
	  }
	}

      total_selectivity = qo_or_selectivity (env, total_selectivity, selectivity);
      total_selectivity = MAX (total_selectivity, 0.0);
      total_selectivity = MIN (total_selectivity, 1.0);
    }

  return total_selectivity;
}

static double
qo_like_selectivity (QO_ENV * env, PT_NODE * pt_expr)
{
  PT_NODE *lhs, *rhs;
  DB_VALUE *host_var = NULL;
  PRED_CLASS pc_lhs, pc_rhs;
  double selectivity = 0.0;
  bool success = false;

  /* Evaluate ONLY the given LIKE node. The caller (qo_expr_selectivity) walks the
   * OR (or_next) list itself and combines the per-node selectivities; iterating the
   * list here as well made every non-LIKE sibling contribute twice -- once through
   * this function (fed to the LIKE estimator with a NULL or stale pattern, so it
   * degraded to the LIKE default selectivity) and once through its own operator
   * case in the caller. */
  /* the column and the value under casts that keep their values (qo_strip_value_preserving_cast ()) */
  lhs = qo_strip_value_preserving_cast (pt_expr->info.expr.arg1);
  rhs = qo_strip_value_preserving_cast (pt_expr->info.expr.arg2);

  if (lhs && rhs)
    {
      pc_lhs = qo_classify (lhs);
      pc_rhs = qo_classify (rhs);

      if (pc_lhs == PC_ATTR)
	{
	  if (pc_rhs == PC_CONST)
	    {
	      host_var = &rhs->info.value.db_value;
	    }
	  else if (pc_rhs == PC_HOST_VAR)
	    {
	      host_var = &env->parser->host_variables[rhs->info.host_var.index];
	    }

	  histogram_get_like_selectivity (lhs, host_var, &selectivity, &success);

	  if (!success)
	    {
	      selectivity = (double) prm_get_float_value (PRM_ID_LIKE_TERM_SELECTIVITY);
	    }
	}
      else
	{
	  selectivity = (double) prm_get_float_value (PRM_ID_LIKE_TERM_SELECTIVITY);
	}

      selectivity = MAX (selectivity, 0.0);
      selectivity = MIN (selectivity, 1.0);
    }

  if (success)
    {
      env->sel_hist_used = true;
    }
  else
    {
      env->sel_hist_fallback = true;
    }

  return selectivity;
}

/*
 * qo_rlike_selectivity () - Estimate the selectivity of a regex (RLIKE) predicate by matching
 *                           the pattern against histogram MCVs and bucket boundary values
 *   return: double
 *   env(in):
 *   pt_expr(in): RLIKE expression (PT_RLIKE / PT_RLIKE_BINARY / PT_NOT_RLIKE / PT_NOT_RLIKE_BINARY;
 *                the NOT variants are negated by the caller)
 */
static double
qo_rlike_selectivity (QO_ENV * env, PT_NODE * pt_expr)
{
  PT_NODE *lhs, *rhs;
  DB_VALUE *host_var = NULL;
  PRED_CLASS pc_lhs, pc_rhs;
  double fallback, selectivity;
  bool case_sensitive, success = false;

  fallback = (double) prm_get_float_value (PRM_ID_LIKE_TERM_SELECTIVITY);
  selectivity = fallback;

  /* the column and the value under casts that keep their values (qo_strip_value_preserving_cast ()) */
  lhs = qo_strip_value_preserving_cast (pt_expr->info.expr.arg1);
  rhs = qo_strip_value_preserving_cast (pt_expr->info.expr.arg2);

  if (lhs == NULL || rhs == NULL)
    {
      return selectivity;
    }

  pc_lhs = qo_classify (lhs);
  pc_rhs = qo_classify (rhs);

  if (pc_lhs == PC_ATTR)
    {
      if (pc_rhs == PC_CONST)
	{
	  host_var = &rhs->info.value.db_value;
	}
      else if (pc_rhs == PC_HOST_VAR)
	{
	  host_var = &env->parser->host_variables[rhs->info.host_var.index];
	}

      /* the parser derives the runtime case flag (arg3) from the operator, so the operator is
       * an equally authoritative source and needs no constant-folding assumptions */
      case_sensitive = (pt_expr->info.expr.op == PT_RLIKE_BINARY || pt_expr->info.expr.op == PT_NOT_RLIKE_BINARY);

      histogram_get_rlike_selectivity (lhs, host_var, case_sensitive, fallback, &selectivity, &success);

      if (!success)
	{
	  selectivity = fallback;
	}
    }

  if (success)
    {
      env->sel_hist_used = true;
    }
  else
    {
      env->sel_hist_fallback = true;
    }

  selectivity = MAX (selectivity, 0.0);
  selectivity = MIN (selectivity, 1.0);

  return selectivity;
}

/*
 * qo_or_selectivity () - Calculate the selectivity of an OR expression
 *                        from the selectivities of the lhs and rhs
 *   return: double
 *   env(in):
 *   lhs_sel(in):
 *   rhs_sel(in):
 */
static double
qo_or_selectivity (QO_ENV * env, double lhs_sel, double rhs_sel)
{
  double result;

  QO_ASSERT (env, lhs_sel >= 0.0);
  QO_ASSERT (env, lhs_sel <= 1.0);
  QO_ASSERT (env, rhs_sel >= 0.0);
  QO_ASSERT (env, rhs_sel <= 1.0);

  result = lhs_sel + rhs_sel - (lhs_sel * rhs_sel);

  return result;
}

/*
 * qo_and_selectivity () -
 *   return:
 *   env(in):
 *   lhs_sel(in):
 *   rhs_sel(in):
 */
static double
qo_and_selectivity (QO_ENV * env, double lhs_sel, double rhs_sel)
{
  double result;

  QO_ASSERT (env, lhs_sel >= 0.0);
  QO_ASSERT (env, lhs_sel <= 1.0);
  QO_ASSERT (env, rhs_sel >= 0.0);
  QO_ASSERT (env, rhs_sel <= 1.0);

  result = lhs_sel * rhs_sel;

  return result;
}

/*
 * qo_not_selectivity () - Calculate the selectivity of a not expresssion
 *   return: double
 *   env(in):
 *   sel(in):
 */
static double
qo_not_selectivity (QO_ENV * env, double sel)
{
  QO_ASSERT (env, sel >= 0.0);
  QO_ASSERT (env, sel <= 1.0);

  return 1.0 - sel;
}

/*
 * qo_expr_ndv_bound () - upper bound on the distinct values an expression can produce
 *   return: the bound, or 0.0 when no column with statistics was found
 *   env(in):
 *   node(in): the expression side of an equality
 *   depth(in): recursion guard
 *
 * A function cannot create distinct values, only merge them: NDV (f (c)) <= NDV (c), and for
 * several columns NDV (f (c1, c2)) <= NDV (c1) * NDV (c2).  The product of the referenced
 * columns' NDVs is therefore an upper bound on the expression's own NDV, which makes
 * 1 / bound a provable LOWER bound on the average selectivity of "expr = const".  Columns
 * without statistics are skipped, so the result stays an upper bound of what we can prove.
 */
static double
qo_expr_ndv_bound (QO_ENV * env, PT_NODE * node, int depth)
{
  double bound = 0.0, ndv;
  bool success = false;
  int icard;

  if (node == NULL || depth > 8)
    {
      return 0.0;
    }

  switch (node->node_type)
    {
    case PT_DOT_:
    case PT_NAME:
      histogram_get_column_ndv (node, &ndv, &success);
      if (!success)
	{
	  /* no histogram: the index cardinality is the same count when an index exists */
	  icard = qo_index_cardinality (env, node);
	  if (icard <= 0)
	    {
	      return 0.0;
	    }
	  ndv = (double) icard;
	}
      return ndv;

    case PT_EXPR:
      {
	PT_NODE *args[3];
	int i;

	args[0] = node->info.expr.arg1;
	args[1] = node->info.expr.arg2;
	args[2] = node->info.expr.arg3;
	for (i = 0; i < 3; i++)
	  {
	    ndv = qo_expr_ndv_bound (env, args[i], depth + 1);
	    if (ndv > 0.0)
	      {
		bound = (bound > 0.0) ? bound * ndv : ndv;
	      }
	  }
	return bound;
      }

    case PT_FUNCTION:
      {
	PT_NODE *arg;

	for (arg = node->info.function.arg_list; arg != NULL; arg = arg->next)
	  {
	    ndv = qo_expr_ndv_bound (env, arg, depth + 1);
	    if (ndv > 0.0)
	      {
		bound = (bound > 0.0) ? bound * ndv : ndv;
	      }
	  }
	return bound;
      }

    default:
      /* literals and everything else contribute no distinct values of their own */
      return 0.0;
    }
}

/*
 * qo_expr_equal_selectivity () - selectivity of "expression = const"
 *   return: 1 / (NDV bound of the expression), floored at DEFAULT_EQUAL_SELECTIVITY
 *   env(in):
 *   node(in): the expression side
 *
 * PC_OTHER is the residual bucket of qo_classify (), not a semantic category, so a tuned
 * constant for it improves one half of the cases and hurts the other.  Instead derive the
 * estimate from the columns the expression reads: 1 / NDV-bound is a provable lower bound on
 * the average selectivity, and the historical default remains the floor so an expression over
 * a high-cardinality column keeps its previous estimate.
 */
static double
qo_expr_equal_selectivity (QO_ENV * env, PT_NODE * node)
{
  double bound = qo_expr_ndv_bound (env, node, 0);

  if (bound <= 0.0)
    {
      return DEFAULT_EQUAL_SELECTIVITY;
    }
  return MAX (1.0 / bound, DEFAULT_EQUAL_SELECTIVITY);
}

/*
 * qo_equal_selectivity () - Compute the selectivity of an equality predicate
 *   return: double
 *   env(in):
 *   pt_expr(in):
 *
 * Note: This uses the System R algorithm
 */
static double
qo_equal_selectivity (QO_ENV * env, PT_NODE * pt_expr)
{
  PT_NODE *lhs, *rhs, *multi_attr;
  DB_VALUE *host_var;
  DB_VALUE *lhs_value, *rhs_value;
  DB_VALUE value_buf;
  PRED_CLASS pc_lhs, pc_rhs;
  INT64 lhs_icard, rhs_icard, icard;
  double selectivity;

  /* the column and the value under casts that keep their values (qo_strip_value_preserving_cast ()) */
  lhs = qo_strip_value_preserving_cast (pt_expr->info.expr.arg1);
  rhs = qo_strip_value_preserving_cast (pt_expr->info.expr.arg2);

  /* the class of lhs and rhs, and the value of the side compared with a column */
  db_make_null (&value_buf);
  qo_comparison_values (env->parser, lhs, rhs, &pc_lhs, &pc_rhs, &lhs_value, &rhs_value, &value_buf);

  selectivity = DEFAULT_EQUAL_SELECTIVITY;

  bool success = false;

  switch (pc_lhs)
    {
    case PC_ATTR:

      switch (pc_rhs)
	{
	case PC_ATTR:
	  /* attr = attr */

	  /* non-null equality estimate, valid for = and <=> alike: the caller scales it to the
	   * non-null pair fraction and, for a null-safe join, adds the NULL-NULL pair mass. */
	  histogram_get_join_selectivity (lhs, rhs, &selectivity, &success);
	  if (success)
	    {
	      break;
	    }

	  /* check for indexes on either of the attributes */
	  lhs_icard = qo_index_cardinality (env, lhs);
	  rhs_icard = qo_index_cardinality (env, rhs);

	  icard = MAX (lhs_icard, rhs_icard);
	  if (icard != 0)
	    {
	      selectivity = (1.0 / icard);
	    }
	  else
	    {
	      selectivity = DEFAULT_EQUIJOIN_SELECTIVITY;
	    }

	  break;

	case PC_CONST:
	case PC_HOST_VAR:
	  host_var = rhs_value;
	  if (host_var != NULL)
	    {
	      histogram_get_equal_selectivity (lhs, host_var, &selectivity, &success);
	    }
	  if (success)
	    {
	      break;
	    }
	  [[fallthrough]];

	case PC_SUBQUERY:
	case PC_SET:
	case PC_OTHER:
	  /* attr = const */

	  /* check for index on the attribute.  NOTE: For an equality predicate, we treat subqueries as constants. */
	  lhs_icard = qo_index_cardinality (env, lhs);
	  if (lhs_icard != 0)
	    {
	      selectivity = (1.0 / lhs_icard);
	    }
	  else
	    {
	      selectivity = DEFAULT_EQUAL_SELECTIVITY;
	    }

	  break;

	case PC_MULTI_ATTR:
	  /* attr = (attr,attr) syntactic impossible case */
	  selectivity = DEFAULT_EQUAL_SELECTIVITY;
	  break;
	}

      break;

    case PC_CONST:
    case PC_HOST_VAR:
      switch (pc_rhs)
	{
	case PC_ATTR:
	  /* const = attr : probe the attribute's histogram with the constant / host-var value
	   * (qo_operand_value () reads the value slot by the operand's class) */
	  host_var = lhs_value;
	  if (host_var != NULL)
	    {
	      histogram_get_equal_selectivity (rhs, host_var, &selectivity, &success);
	    }
	  break;

	default:
	  break;
	}
      if (success)
	{
	  break;
	}
      [[fallthrough]];
    case PC_SUBQUERY:
    case PC_SET:
    case PC_OTHER:

      switch (pc_rhs)
	{
	case PC_ATTR:
	  /* const = attr */

	  /* check for index on the attribute.  NOTE: For an equality predicate, we treat subqueries as constants. */
	  rhs_icard = qo_index_cardinality (env, rhs);
	  if (rhs_icard != 0)
	    {
	      selectivity = (1.0 / rhs_icard);
	    }
	  else
	    {
	      selectivity = DEFAULT_EQUAL_SELECTIVITY;
	    }

	  break;

	case PC_CONST:
	case PC_HOST_VAR:
	case PC_SUBQUERY:
	case PC_SET:
	case PC_OTHER:
	  /* const = const; an expression side (PC_OTHER, e.g. UPPER (col) = ?) is estimated from
	   * the distinct values its columns can carry (see qo_expr_equal_selectivity ()) */
	  if (pc_lhs == PC_OTHER)
	    {
	      selectivity = qo_expr_equal_selectivity (env, lhs);
	    }
	  else if (pc_rhs == PC_OTHER)
	    {
	      selectivity = qo_expr_equal_selectivity (env, rhs);
	    }
	  else
	    {
	      selectivity = DEFAULT_EQUAL_SELECTIVITY;
	    }
	  break;

	case PC_MULTI_ATTR:
	  /* const = (attr,attr) */
	  multi_attr = rhs->info.function.arg_list;
	  rhs_icard = 0;
	  for ( /* none */ ; multi_attr; multi_attr = multi_attr->next)
	    {
	      /* get index cardinality */
	      icard = qo_index_cardinality (env, multi_attr);
	      if (icard <= 0)
		{
		  /* the only interesting case is PT_BETWEEN_EQ_NA */
		  icard = 1 / DEFAULT_EQUAL_SELECTIVITY;
		}
	      if (rhs_icard == 0)
		{
		  /* first time */
		  rhs_icard = icard;
		}
	      else
		{
		  rhs_icard *= icard;
		}
	    }
	  if (rhs_icard != 0)
	    {
	      selectivity = (1.0 / rhs_icard);
	    }
	  else
	    {
	      selectivity = DEFAULT_EQUAL_SELECTIVITY;
	    }
	  break;
	}
      break;

    case PC_MULTI_ATTR:
      switch (pc_rhs)
	{
	case PC_ATTR:
	  /* (attr,attr) = attr  syntactic impossible case */
	  selectivity = DEFAULT_EQUAL_SELECTIVITY;
	  break;

	case PC_CONST:
	case PC_HOST_VAR:
	case PC_SUBQUERY:
	case PC_SET:
	case PC_OTHER:
	  /* (attr,attr) = const */

	  multi_attr = lhs->info.function.arg_list;
	  lhs_icard = 0;
	  for ( /* none */ ; multi_attr; multi_attr = multi_attr->next)
	    {
	      /* get index cardinality */
	      icard = qo_index_cardinality (env, multi_attr);
	      if (icard <= 0)
		{
		  /* the only interesting case is PT_BETWEEN_EQ_NA */
		  icard = 1 / DEFAULT_EQUAL_SELECTIVITY;
		}
	      if (lhs_icard == 0)
		{
		  /* first time */
		  lhs_icard = icard;
		}
	      else
		{
		  lhs_icard *= icard;
		}
	    }
	  if (lhs_icard != 0)
	    {
	      selectivity = (1.0 / lhs_icard);
	    }
	  else
	    {
	      selectivity = DEFAULT_EQUAL_SELECTIVITY;
	    }
	  break;

	case PC_MULTI_ATTR:
	  /* (attr,attr) = (attr,attr) */
	  multi_attr = lhs->info.function.arg_list;
	  lhs_icard = 0;
	  for ( /* none */ ; multi_attr; multi_attr = multi_attr->next)
	    {
	      /* get index cardinality */
	      icard = qo_index_cardinality (env, multi_attr);
	      if (icard <= 0)
		{
		  /* the only interesting case is PT_BETWEEN_EQ_NA */
		  icard = 1 / DEFAULT_EQUAL_SELECTIVITY;
		}
	      if (lhs_icard == 0)
		{
		  /* first time */
		  lhs_icard = icard;
		}
	      else
		{
		  lhs_icard *= icard;
		}
	    }

	  multi_attr = rhs->info.function.arg_list;
	  rhs_icard = 0;
	  for ( /* none */ ; multi_attr; multi_attr = multi_attr->next)
	    {
	      /* get index cardinality */
	      icard = qo_index_cardinality (env, multi_attr);
	      if (icard <= 0)
		{
		  /* the only interesting case is PT_BETWEEN_EQ_NA */
		  icard = 1 / DEFAULT_EQUAL_SELECTIVITY;
		}
	      if (rhs_icard == 0)
		{
		  /* first time */
		  rhs_icard = icard;
		}
	      else
		{
		  rhs_icard *= icard;
		}
	    }

	  icard = MAX (lhs_icard, rhs_icard);
	  if (icard != 0)
	    {
	      selectivity = (1.0 / icard);
	    }
	  else
	    {
	      selectivity = DEFAULT_EQUIJOIN_SELECTIVITY;
	    }
	  break;
	}

      break;
      break;
    }

  if (success)
    {
      env->sel_hist_used = true;
    }
  else
    {
      env->sel_hist_fallback = true;
    }

  pr_clear_value (&value_buf);
  return selectivity;
}

/*
 * qo_comp_selectivity () - Compute the selectivity of a comparison predicate.
 *   return: double
 *   env(in): Pointer to an environment structure
 *   pt_expr(in): comparison expression
 *
 * Note: This uses the System R algorithm
 */
static double
qo_comp_selectivity (QO_ENV * env, PT_NODE * pt_expr)
{
  PT_NODE *lhs, *rhs, *multi_attr;
  PRED_CLASS pc_lhs, pc_rhs;
  DB_VALUE *rhs_db_value;
  DB_VALUE *lhs_db_value;
  DB_VALUE value_buf;
  INT64 lhs_icard, rhs_icard, icard;
  double selectivity;

  /* the column and the value under casts that keep their values (qo_strip_value_preserving_cast ()) */
  lhs = qo_strip_value_preserving_cast (pt_expr->info.expr.arg1);
  rhs = qo_strip_value_preserving_cast (pt_expr->info.expr.arg2);

  /* the class of lhs and rhs, and the value of the side compared with a column */
  db_make_null (&value_buf);
  qo_comparison_values (env->parser, lhs, rhs, &pc_lhs, &pc_rhs, &lhs_db_value, &rhs_db_value, &value_buf);

  selectivity = DEFAULT_COMP_SELECTIVITY;

  bool success = false;
  switch (pc_lhs)
    {
    case PC_ATTR:

      switch (pc_rhs)
	{
	case PC_ATTR:
	  /* TODO: add histogram selectivity */
	  break;

	case PC_CONST:
	case PC_HOST_VAR:
	  {
	    if (rhs_db_value == NULL)
	      {
		break;
	      }

	    if (pt_expr->info.expr.op == PT_GE)
	      {
		histogram_get_comp_selectivity (lhs, rhs_db_value, true, true, &selectivity, &success);
	      }
	    else if (pt_expr->info.expr.op == PT_GT)
	      {
		histogram_get_comp_selectivity (lhs, rhs_db_value, true, false, &selectivity, &success);
	      }
	    else if (pt_expr->info.expr.op == PT_LE)
	      {
		histogram_get_comp_selectivity (lhs, rhs_db_value, false, true, &selectivity, &success);
	      }
	    else if (pt_expr->info.expr.op == PT_LT)
	      {
		histogram_get_comp_selectivity (lhs, rhs_db_value, false, false, &selectivity, &success);
	      }
	  }
	  break;

	default:
	  break;
	}

      break;

    case PC_CONST:
    case PC_HOST_VAR:
      {
	switch (pc_rhs)
	  {
	  case PC_ATTR:
	    {
	      if (lhs_db_value == NULL)
		{
		  break;
		}
	      if (pt_expr->info.expr.op == PT_GE)
		{
		  /* v >= col is col <= v */
		  histogram_get_comp_selectivity (rhs, lhs_db_value, false, true, &selectivity, &success);
		}
	      else if (pt_expr->info.expr.op == PT_GT)
		{
		  /* v > col is col < v */
		  histogram_get_comp_selectivity (rhs, lhs_db_value, false, false, &selectivity, &success);
		}
	      else if (pt_expr->info.expr.op == PT_LE)
		{
		  /* v <= col is col >= v */
		  histogram_get_comp_selectivity (rhs, lhs_db_value, true, true, &selectivity, &success);
		}
	      else if (pt_expr->info.expr.op == PT_LT)
		{
		  /* v < col is col > v */
		  histogram_get_comp_selectivity (rhs, lhs_db_value, true, false, &selectivity, &success);
		}
	      break;
	    }
	  default:
	    break;
	  }
      }
      break;

    case PC_MULTI_ATTR:
      switch (pc_rhs)
	{
	case PC_MULTI_ATTR:
	  /* (attr,attr) = (attr,attr) */
	  /* TODO: add histogram selectivity */
	  break;

	default:
	  break;
	}

      break;
    default:
      break;
    }

  pr_clear_value (&value_buf);
  if (success)
    {
      env->sel_hist_used = true;
      return selectivity;
    }
  env->sel_hist_fallback = true;
  return DEFAULT_COMP_SELECTIVITY;
}

static UINT64
qo_plan_sig_mix (UINT64 sig, UINT64 v)
{
  sig ^= v + 0x9e3779b97f4a7c15ULL + (sig << 6) + (sig >> 2);
  return sig;
}

/*
 * qo_plan_signature () - fold the shape of a plan into a running signature
 *   return   : the new signature
 *   plan (in): plan to sign (NULL signs as "no plan")
 *   sig (in) : signature so far (the plans of one compile are folded into one)
 *
 * The shape is what the plan does: plan types, the join order, join and scan methods and the
 * index each scan uses, plus the plan-level optimizations. Costs and row estimates are left out,
 * so two compiles of one query that chose the same plan under different values sign alike.
 */
UINT64
qo_plan_signature (QO_PLAN * plan, UINT64 sig)
{
  if (plan == NULL)
    {
      return qo_plan_sig_mix (sig, 0x6e6f706cULL);
    }

  sig = qo_plan_sig_mix (sig, (UINT64) plan->plan_type + 1);
  sig = qo_plan_sig_mix (sig, (UINT64) plan->parallel_opt_use);
  sig = qo_plan_sig_mix (sig, (UINT64) plan->multi_range_opt_use);
  sig = qo_plan_sig_mix (sig, (UINT64) plan->skip_orderby_opt);
  sig = qo_plan_sig_mix (sig, (UINT64) ((plan->use_iscan_descending ? 1 : 0) | (plan->has_sort_limit ? 2 : 0)));

  switch (plan->plan_type)
    {
    case QO_PLANTYPE_SCAN:
      sig = qo_plan_sig_mix (sig, (UINT64) plan->plan_un.scan.scan_method);
      sig = qo_plan_sig_mix (sig, (UINT64) (plan->plan_un.scan.node ? QO_NODE_IDX (plan->plan_un.scan.node) : -1));
      sig = qo_plan_sig_mix (sig, (UINT64) ((plan->plan_un.scan.index_equi ? 1 : 0)
					    | (plan->plan_un.scan.index_cover ? 2 : 0)
					    | (plan->plan_un.scan.index_iss ? 4 : 0)
					    | (plan->plan_un.scan.index_loose ? 8 : 0)));
      if (plan->plan_un.scan.index != NULL && plan->plan_un.scan.index->head != NULL
	  && plan->plan_un.scan.index->head->constraints != NULL
	  && plan->plan_un.scan.index->head->constraints->name != NULL)
	{
	  const char *c;

	  for (c = plan->plan_un.scan.index->head->constraints->name; *c != '\0'; c++)
	    {
	      sig = qo_plan_sig_mix (sig, (UINT64) (unsigned char) *c);
	    }
	}
      break;

    case QO_PLANTYPE_SORT:
      sig = qo_plan_sig_mix (sig, (UINT64) plan->plan_un.sort.sort_type);
      sig = qo_plan_signature (plan->plan_un.sort.subplan, sig);
      break;

    case QO_PLANTYPE_JOIN:
      sig = qo_plan_sig_mix (sig, (UINT64) plan->plan_un.join.join_type);
      sig = qo_plan_sig_mix (sig, (UINT64) plan->plan_un.join.join_method);
      sig = qo_plan_signature (plan->plan_un.join.outer, sig);
      sig = qo_plan_signature (plan->plan_un.join.inner, sig);
      break;

    case QO_PLANTYPE_FOLLOW:
      sig = qo_plan_signature (plan->plan_un.follow.head, sig);
      sig = qo_plan_sig_mix (sig, (UINT64) (plan->plan_un.follow.path ? QO_TERM_IDX (plan->plan_un.follow.path) : -1));
      break;

    default:
      break;
    }

  return sig;
}

/*
 * qo_between_range_histogram_selectivity () - selectivity of one between-range operator from
 *   the column histogram. Shared by the RANGE path (attr RANGE {...}) and the BETWEEN path
 *   (attr BETWEEN a AND b), which price the same operators and must stay in step.
 *
 *   Each two-sided operator is a difference of two one-sided probes; the boundary handling
 *   follows the operator's own inclusiveness:
 *     GE_LE: sel_le(b) - sel_lt(a)   GE_LT: sel_lt(b) - sel_lt(a)
 *     GT_LE: sel_le(b) - sel_le(a)   GT_LT: sel_lt(b) - sel_le(a)
 *   One-sided operators (INF_LT/INF_LE/GE_INF/GT_INF) are a single probe. PT_BETWEEN_AND is
 *   the pre-rewrite spelling of an inclusive range and is priced like GE_LE -- a plain
 *   'x BETWEEN a AND b' that never became a PT_RANGE arrives with this operator.
 *
 * return          : true when the histogram produced an estimate (out_sel is then set)
 * lhs (in)        : the column being ranged
 * op_type (in)    : between-range operator
 * arg1_val (in)   : lower bound value (the only bound for one-sided operators)
 * arg2_val (in)   : upper bound value, NULL for one-sided operators
 * out_sel (out)   : selectivity in [0,1]
 */
bool
qo_between_range_histogram_selectivity (PT_NODE * lhs, PT_OP_TYPE op_type, DB_VALUE * arg1_val,
					DB_VALUE * arg2_val, double *out_sel)
{
  double sel_a = 0.0, sel_b = 0.0, sel;
  bool ok_a = false, ok_b = false;

  switch (op_type)
    {
    case PT_BETWEEN_AND:
    case PT_BETWEEN_GE_LE:
      /* sel_le (b) - sel_lt (a) */
      histogram_get_comp_selectivity (lhs, arg1_val, false, false, &sel_a, &ok_a);
      histogram_get_comp_selectivity (lhs, arg2_val, false, true, &sel_b, &ok_b);
      sel = sel_b - sel_a;
      break;

    case PT_BETWEEN_GE_LT:
      /* sel_lt (b) - sel_lt (a) */
      histogram_get_comp_selectivity (lhs, arg1_val, false, false, &sel_a, &ok_a);
      histogram_get_comp_selectivity (lhs, arg2_val, false, false, &sel_b, &ok_b);
      sel = sel_b - sel_a;
      break;

    case PT_BETWEEN_GT_LE:
      /* sel_le (b) - sel_le (a) */
      histogram_get_comp_selectivity (lhs, arg1_val, false, true, &sel_a, &ok_a);
      histogram_get_comp_selectivity (lhs, arg2_val, false, true, &sel_b, &ok_b);
      sel = sel_b - sel_a;
      break;

    case PT_BETWEEN_GT_LT:
      /* sel_lt (b) - sel_le (a) */
      histogram_get_comp_selectivity (lhs, arg1_val, false, true, &sel_a, &ok_a);
      histogram_get_comp_selectivity (lhs, arg2_val, false, false, &sel_b, &ok_b);
      sel = sel_b - sel_a;
      break;

    case PT_BETWEEN_INF_LT:
      histogram_get_comp_selectivity (lhs, arg1_val, false, false, &sel_a, &ok_a);
      ok_b = true;
      sel = sel_a;
      break;

    case PT_BETWEEN_INF_LE:
      histogram_get_comp_selectivity (lhs, arg1_val, false, true, &sel_a, &ok_a);
      ok_b = true;
      sel = sel_a;
      break;

    case PT_BETWEEN_GT_INF:
      histogram_get_comp_selectivity (lhs, arg1_val, true, false, &sel_a, &ok_a);
      ok_b = true;
      sel = sel_a;
      break;

    case PT_BETWEEN_GE_INF:
      histogram_get_comp_selectivity (lhs, arg1_val, true, true, &sel_a, &ok_a);
      ok_b = true;
      sel = sel_a;
      break;

    default:
      return false;
    }

  if (!(ok_a && ok_b))
    {
      return false;
    }

  /* the two probes are independent estimates, so their difference can leave the unit
   * interval on skewed data; the caller's default is not a better answer than a clamp */
  *out_sel = MAX (0.0, MIN (1.0, sel));
  return true;
}

/*
 * qo_between_selectivity () - Compute the selectivity of a between predicate
 *   return: double
 *   env(in): Pointer to an environment structure
 *   pt_expr(in): between expression
 *
 * Note: This uses the System R algorithm
 */
static double
qo_between_selectivity (QO_ENV * env, PT_NODE * pt_expr)
{
  PT_NODE *and_node, *lhs;
  DB_VALUE *arg1_val, *arg2_val;
  DB_VALUE arg1_buf, arg2_buf;
  double selectivity;
  bool priced;

  and_node = pt_expr->info.expr.arg2;

  QO_ASSERT (env, and_node->node_type == PT_EXPR);
  QO_ASSERT (env, pt_is_between_range_op (and_node->info.expr.op));

  /* A BETWEEN that the rewriter turned into a PT_RANGE is priced by qo_range_selectivity ();
   * what reaches here is the form that was not rewritten -- notably NOT BETWEEN, whose
   * complement is not a single range. Estimating it from the histogram is what keeps
   * 'attr NOT BETWEEN a AND b' from being a flat 1 - DEFAULT_BETWEEN_SELECTIVITY (0.99)
   * regardless of the data (the caller inverts this result for PT_NOT_BETWEEN). */
  lhs = qo_strip_value_preserving_cast (pt_expr->info.expr.arg1);
  if (qo_classify (lhs) == PC_ATTR)
    {
      db_make_null (&arg1_buf);
      db_make_null (&arg2_buf);
      arg1_val = qo_operand_value (env->parser, and_node->info.expr.arg1, lhs, &arg1_buf);
      arg2_val = qo_operand_value (env->parser, and_node->info.expr.arg2, lhs, &arg2_buf);

      priced = qo_between_range_histogram_selectivity (lhs, and_node->info.expr.op, arg1_val, arg2_val, &selectivity);
      pr_clear_value (&arg1_buf);
      pr_clear_value (&arg2_buf);
      if (priced)
	{
	  env->sel_hist_used = true;
	  return selectivity;
	}
    }

  env->sel_hist_fallback = true;
  return DEFAULT_BETWEEN_SELECTIVITY;
}

/*
 * qo_between_range_is_empty () - do the bounds themselves rule the range out?
 *   return          : true when no value can fall in the range
 *   op_type (in)    : two-sided between-range operator
 *   lo (in)         : lower bound value, NULL when not a constant the optimizer can see
 *   hi (in)         : upper bound value, likewise
 *
 * `x BETWEEN 200 AND 100` and `x > 5 AND x < 5` hold for no value at all, whatever the column
 * contains, so their estimate is zero rows on the strength of the bounds alone -- unlike a range
 * that merely fell outside what the histogram recorded, which is only unknown. Reversed constant
 * bounds are usually folded away earlier; host variables are not, since their values arrive at
 * execute time, so this is where a provably empty range still reaches the estimator.
 */
static bool
qo_between_range_is_empty (PT_OP_TYPE op_type, DB_VALUE * lo, DB_VALUE * hi)
{
  DB_VALUE_COMPARE_RESULT cmp;

  if (lo == NULL || hi == NULL || DB_IS_NULL (lo) || DB_IS_NULL (hi))
    {
      /* an unbound host variable proves nothing */
      return false;
    }

  cmp = tp_value_compare (lo, hi, 1, 1);
  if (cmp == DB_GT)
    {
      return true;
    }

  /* equal bounds leave the single point only when both sides include it */
  return cmp == DB_EQ && op_type != PT_BETWEEN_GE_LE;
}

/* the column of a range and the optimizer environment it is planned in, for qo_column_live_extent () */
typedef struct qo_current_rows_arg QO_CURRENT_ROWS_ARG;
struct qo_current_rows_arg
{
  QO_ENV *env;
  PT_NODE *column;
};

/*
 * qo_column_live_extent () - the rows the class of a column holds now, and the column's largest value now
 *   return: false when either is unknown -- the class spans several classes (ALL: its histogram is that of
 *	     one of them), or no plain index starts with the column
 *   arg(in): QO_CURRENT_ROWS_ARG
 *   current_rows(out): the heap's running estimate of its objects (the approximation unloaddb uses)
 *   max_value(out): the largest visible key of an index whose first column is the column; the caller clears it
 *
 * The class statistics and the histogram are those of the last UPDATE STATISTICS; these two requests ask
 * the server for what holds now, and only when a range reaches above the histogram.
 */
static bool
qo_column_live_extent (void *arg, double *current_rows, DB_VALUE * max_value)
{
  QO_CURRENT_ROWS_ARG *cr = (QO_CURRENT_ROWS_ARG *) arg;
  PT_NODE *entity = NULL;
  QO_NODE *node;
  MOP classop;
  HFID *hfid;
  SM_CLASS_CONSTRAINT *cons;
  const char *column;
  int nobjs = 0, npages = 0;

  if (cr->column == NULL || cr->column->node_type != PT_NAME || cr->column->info.name.original == NULL)
    {
      return false;
    }
  column = cr->column->info.name.original;
  node = lookup_node (cr->column, cr->env, &entity);
  if (node == NULL || QO_NODE_INFO (node) == NULL || QO_NODE_INFO (node)->n != 1)
    {
      return false;
    }
  classop = QO_NODE_INFO (node)->info[0].mop;

  /* an index whose keys start with the column and hold every row's full value: no filter, no prefix, no
   * function, and in use */
  for (cons = sm_class_constraints (classop); cons != NULL; cons = cons->next)
    {
      if (SM_IS_CONSTRAINT_INDEX_FAMILY (cons->type) && cons->attributes != NULL && cons->attributes[0] != NULL
	  && cons->filter_predicate == NULL && cons->func_index_info == NULL
	  && (cons->attrs_prefix_length == NULL || cons->attrs_prefix_length[0] == -1)
	  && cons->index_status == SM_NORMAL_INDEX && !BTID_IS_NULL (&cons->index_btid)
	  && intl_identifier_casecmp (cons->attributes[0]->header.name, column) == 0)
	{
	  break;
	}
    }
  if (cons == NULL)
    {
      return false;
    }

  hfid = sm_get_ch_heap (classop);
  if (hfid == NULL || HFID_IS_NULL (hfid))
    {
      return false;
    }
  if (heap_get_class_num_objects_pages (hfid, 1, &nobjs, &npages) != NO_ERROR
      || btree_get_min_or_max_key (&cons->index_btid, max_value, 0) != NO_ERROR)
    {
      /* both are optional: keep the histogram's estimate */
      er_clear ();
      return false;
    }
  *current_rows = (double) nobjs;
  return !DB_IS_NULL (max_value);
}

/*
 * qo_range_selectivity () -
 *   return:
 *   env(in):
 *   pt_expr(in):
 */
static double
qo_range_selectivity (QO_ENV * env, PT_NODE * pt_expr)
{
  PT_NODE *lhs, *arg1, *arg2;
  DB_VALUE *arg1_db_value;
  DB_VALUE *arg2_db_value;
  DB_VALUE arg1_buf, arg2_buf;
  PRED_CLASS pc1, pc2;
  PRED_CLASS pc_arg1;

  double total_selectivity;
  double selectivity = DEFAULT_BETWEEN_SELECTIVITY;
  INT64 lhs_icard = 0, rhs_icard = 0, icard = 0;
  PT_NODE *range_node;
  PT_OP_TYPE op_type;

  lhs = qo_strip_value_preserving_cast (pt_expr->info.expr.arg1);

  pc2 = qo_classify (lhs);

  /* the only interesting case is 'attr RANGE {=1,=2}' or '(attr,attr) RANGE {={..},..}' */
  if (pc2 == PC_MULTI_ATTR)
    {
      lhs = lhs->info.function.arg_list;
      lhs_icard = 0;
      for ( /* none */ ; lhs; lhs = lhs->next)
	{
	  /* get index cardinality */
	  icard = qo_index_cardinality (env, lhs);
	  if (icard <= 0)
	    {
	      /* the only interesting case is PT_BETWEEN_EQ_NA */
	      icard = 1 / DEFAULT_EQUAL_SELECTIVITY;
	    }
	  if (lhs_icard == 0)
	    {
	      /* first time */
	      lhs_icard = icard;
	    }
	  else
	    {
	      lhs_icard *= icard;
	    }
	}
    }
  else if (pc2 == PC_ATTR)
    {
      /* get index cardinality */
      lhs_icard = qo_index_cardinality (env, lhs);
    }
  else
    {
      env->sel_hist_fallback = true;
      return DEFAULT_RANGE_SELECTIVITY;
    }
#if 1				/* unused anymore - DO NOT DELETE ME */
  QO_ASSERT (env, !PT_EXPR_INFO_IS_FLAGED (pt_expr, PT_EXPR_INFO_FULL_RANGE));
#endif

  total_selectivity = 0.0;

  for (range_node = pt_expr->info.expr.arg2; range_node; range_node = range_node->or_next)
    {
      QO_ASSERT (env, range_node->node_type == PT_EXPR);

      op_type = range_node->info.expr.op;
      QO_ASSERT (env, pt_is_between_range_op (op_type));

      arg1 = qo_strip_value_preserving_cast (range_node->info.expr.arg1);
      arg2 = qo_strip_value_preserving_cast (range_node->info.expr.arg2);

      pc_arg1 = qo_classify (arg1);
      pc1 = pc_arg1;

      /* a cast of a constant is computed only against a single column (lhs is NULL after a multi-column one) */
      db_make_null (&arg1_buf);
      db_make_null (&arg2_buf);
      arg1_db_value = qo_operand_value (env->parser, arg1, (pc2 == PC_ATTR) ? lhs : NULL, &arg1_buf);
      arg2_db_value = qo_operand_value (env->parser, arg2, (pc2 == PC_ATTR) ? lhs : NULL, &arg2_buf);

      if (op_type == PT_BETWEEN_GE_LE || op_type == PT_BETWEEN_GE_LT || op_type == PT_BETWEEN_GT_LE
	  || op_type == PT_BETWEEN_GT_LT || op_type == PT_BETWEEN_INF_LT || op_type == PT_BETWEEN_INF_LE
	  || op_type == PT_BETWEEN_GE_INF || op_type == PT_BETWEEN_GT_INF)
	{
	  if (!qo_between_range_histogram_selectivity (lhs, op_type, arg1_db_value, arg2_db_value, &selectivity))
	    {
	      env->sel_hist_fallback = true;
	      if (op_type == PT_BETWEEN_INF_LT || op_type == PT_BETWEEN_INF_LE || op_type == PT_BETWEEN_GE_INF
		  || op_type == PT_BETWEEN_GT_INF)
		{
		  selectivity = DEFAULT_COMP_SELECTIVITY;
		}
	      else
		{
		  selectivity = DEFAULT_BETWEEN_SELECTIVITY;
		}
	    }
	  else
	    {
	      env->sel_hist_used = true;

	      if (op_type == PT_BETWEEN_GE_LE || op_type == PT_BETWEEN_GE_LT || op_type == PT_BETWEEN_GT_LE
		  || op_type == PT_BETWEEN_GT_LT)
		{
		  /* A two-sided range is the difference of two independent probes, so it has no floor
		   * of its own: where both probes land past the histogram's bounds they return the
		   * same value and cancel to exactly 0 rows -- an append-only key or a date column
		   * whose statistics went stale reads as empty. The one-sided operators do not have
		   * this hole, because each probe is floored at one row inside the histogram code, so
		   * on the same data `a > 1100` estimates 1/total_rows while `a BETWEEN 1100 AND 1400`
		   * estimates 0. Give the difference the same one-row floor (and bound it to the unit
		   * interval first, since two independent estimates can cross on skewed data).
		   *
		   * A range the bounds themselves rule out is a different thing: no data can satisfy it,
		   * whatever the statistics say, so it keeps its zero and the floor stays out of the way.
		   * The bounds have to be compared to tell the two apart -- the sign of the difference
		   * cannot, since a reversed range whose bounds both sit past the histogram's upper bound
		   * subtracts 1.0 from 1.0 and reads as 0 just like an out-of-range one. Constant bounds
		   * are usually folded away before this point, but host variables are not (their values
		   * arrive at execute time), which is where this case actually shows up. */
		  double total_rows;

		  selectivity = MAX (0.0, MIN (1.0, selectivity));
		  if (selectivity <= 0.0 && !qo_between_range_is_empty (op_type, arg1_db_value, arg2_db_value)
		      && histogram_get_total_rows (lhs, &total_rows))
		    {
		      selectivity = 1.0 / total_rows;
		    }
		}

	      if (op_type != PT_BETWEEN_INF_LT && op_type != PT_BETWEEN_INF_LE
		  && !qo_between_range_is_empty (op_type, arg1_db_value, arg2_db_value))
		{
		  /* a range reaching above the histogram's largest value: the rows added since the
		   * statistics were gathered may lie there (histogram_get_stale_upper_selectivity ()) */
		  QO_CURRENT_ROWS_ARG cr = { env, lhs };
		  bool hi_unbounded = (op_type == PT_BETWEEN_GE_INF || op_type == PT_BETWEEN_GT_INF);
		  double stale_sel = selectivity;

		  /* the estimate it returns holds the range's part among the old values as well: it replaces this one */
		  if (histogram_get_stale_upper_selectivity (lhs, arg1_db_value, hi_unbounded ? NULL : arg2_db_value,
							     hi_unbounded, qo_column_live_extent, &cr, &stale_sel))
		    {
		      selectivity = stale_sel;
		    }
		}
	    }
	}
      else if (op_type == PT_BETWEEN_EQ_NA)
	{
	  /* PT_BETWEEN_EQ_NA have only one argument */

	  selectivity = DEFAULT_EQUAL_SELECTIVITY;

	  if (pc1 == PC_ATTR)
	    {
	      /* attr1 range (attr2 = ) */
	      env->sel_hist_fallback = true;
	      rhs_icard = qo_index_cardinality (env, arg1);

	      icard = MAX (lhs_icard, rhs_icard);
	      if (icard != 0)
		{
		  selectivity = (1.0 / icard);
		}
	      else
		{
		  selectivity = DEFAULT_EQUIJOIN_SELECTIVITY;
		}
	    }
	  else
	    {
	      bool success = false;

	      histogram_get_equal_selectivity (lhs, arg1_db_value, &selectivity, &success);

	      if (!success)
		{
		  env->sel_hist_fallback = true;
		  /* attr1 range (const = ) */
		  if (lhs_icard != 0)
		    {
		      selectivity = (1.0 / lhs_icard);
		    }
		  else
		    {
		      selectivity = DEFAULT_EQUAL_SELECTIVITY;
		    }
		}
	      else
		{
		  env->sel_hist_used = true;
		}
	    }
	}
      else
	{
	  /* op not estimated above (e.g. unnormalized PT_BETWEEN_AND) */
	  env->sel_hist_fallback = true;
	}


      selectivity = MAX (selectivity, 0.0);
      selectivity = MIN (selectivity, 1.0);

      pr_clear_value (&arg1_buf);
      pr_clear_value (&arg2_buf);

      total_selectivity = qo_or_selectivity (env, total_selectivity, selectivity);
      total_selectivity = MAX (total_selectivity, 0.0);
      total_selectivity = MIN (total_selectivity, 1.0);
    }

  return total_selectivity;
}

/*
 * qo_in_list_elem_value () - the DB_VALUE of an IN-list element when it is a plain constant
 *			      or a bound host variable
 *   return: the value, or NULL when the element cannot be resolved to a value
 *   env(in):
 *   elem(in): one element of the IN-list set function
 */
static DB_VALUE *
qo_in_list_elem_value (QO_ENV * env, PT_NODE * elem)
{
  switch (qo_classify (elem))
    {
    case PC_CONST:
      return &elem->info.value.db_value;
    case PC_HOST_VAR:
      return &env->parser->host_variables[elem->info.host_var.index];
    default:
      return NULL;
    }
}

/*
 * qo_all_some_in_selectivity () - Compute the selectivity of an in predicate
 *   return: double
 *   env(in): Pointer to an environment structure
 *   pt_expr(in): in expression
 *
 * Note: This uses the System R algorithm
 */
static double
qo_all_some_in_selectivity (QO_ENV * env, PT_NODE * pt_expr)
{
  PRED_CLASS pc_lhs, pc_rhs;
  double list_card = 0.0, icard = 0.0;
  double equal_selectivity = 1.0;
  PT_NODE *lhs;
  PT_NODE *arg1, *arg2;

  /* To avoid repeated dereferencing */
  arg1 = qo_strip_value_preserving_cast (pt_expr->info.expr.arg1);
  arg2 = pt_expr->info.expr.arg2;

  /* determine the class of each side of the range */
  pc_lhs = qo_classify (arg1);
  pc_rhs = qo_classify (arg2);

  /* attr IN (const, const, ...): the values are mutually exclusive, so the selectivity is the
   * SUM of the per-value equality selectivities. When the column has a histogram, sum the exact
   * per-value probes (this reflects the real value frequencies -- e.g. an IN list of common
   * values is far more selective-heavy than the flat 1/ndv assumption). */
  if (pc_lhs == PC_ATTR && pc_rhs == PC_SET && !pt_is_function (arg2) && arg2->node_type == PT_VALUE)
    {
      /* a constant IN list is folded into one set VALUE before it reaches the optimizer, so the
       * element-node loop below never sees it; probe the folded elements the same way */
      DB_SET *in_set = db_get_set (&arg2->info.value.db_value);
      int set_size = (in_set != NULL) ? db_set_size (in_set) : -1;

      if (set_size > 0)
	{
	  double sum = 0.0;
	  bool all_probed = true;
	  int i, j;

	  for (i = 0; i < set_size && all_probed; i++)
	    {
	      DB_VALUE elem_value, prev_value;
	      double one = 0.0;
	      bool success = false, duplicated = false;

	      if (db_set_get (in_set, i, &elem_value) != NO_ERROR)
		{
		  all_probed = false;
		  break;
		}

	      /* a duplicated element (col IN (1, 1)) must contribute only once: the per-value
	       * equalities are mutually exclusive -- and their selectivities addable -- only for
	       * DISTINCT values */
	      for (j = 0; j < i && !duplicated; j++)
		{
		  if (db_set_get (in_set, j, &prev_value) != NO_ERROR)
		    {
		      break;
		    }
		  duplicated = (tp_value_compare (&elem_value, &prev_value, 1, 0) == DB_EQ);
		  pr_clear_value (&prev_value);
		}

	      if (!duplicated)
		{
		  histogram_get_equal_selectivity (arg1, &elem_value, &one, &success);
		  if (success)
		    {
		      sum += one;
		    }
		  else
		    {
		      all_probed = false;
		    }
		}
	      pr_clear_value (&elem_value);
	    }

	  if (all_probed)
	    {
	      return MIN (MAX (sum, 0.0), 1.0);
	    }
	}
      /* fall through to the generic estimate below */
    }

  if (pc_lhs == PC_ATTR && pc_rhs == PC_SET && pt_is_function (arg2))
    {
      double sum = 0.0;
      bool all_probed = true;
      PT_NODE *elem;

      for (elem = arg2->info.function.arg_list; elem != NULL; elem = elem->next)
	{
	  DB_VALUE *elem_value = qo_in_list_elem_value (env, elem);
	  PT_NODE *prev;
	  double one = 0.0;
	  bool success = false, duplicated = false;

	  if (elem_value == NULL)
	    {
	      all_probed = false;
	      break;
	    }

	  /* a duplicated literal (col IN (1, 1)) must contribute only once: the per-value
	   * equalities are mutually exclusive -- and their selectivities addable -- only for
	   * DISTINCT values */
	  for (prev = arg2->info.function.arg_list; prev != elem && !duplicated; prev = prev->next)
	    {
	      DB_VALUE *prev_value = qo_in_list_elem_value (env, prev);

	      if (prev_value != NULL && tp_value_compare (elem_value, prev_value, 1, 0) == DB_EQ)
		{
		  duplicated = true;
		}
	    }
	  if (duplicated)
	    {
	      continue;
	    }

	  histogram_get_equal_selectivity (arg1, elem_value, &one, &success);
	  if (!success)
	    {
	      all_probed = false;
	      break;
	    }
	  sum += one;
	}

      if (all_probed)
	{
	  return MIN (MAX (sum, 0.0), 1.0);
	}
      /* fall through to the generic estimate below when a value had no histogram probe */
    }

  /* The only interesting cases are: attr IN set or (attr,attr) IN set or attr IN subquery */
  if ((pc_lhs == PC_MULTI_ATTR || pc_lhs == PC_ATTR) && (pc_rhs == PC_SET || pc_rhs == PC_SUBQUERY))
    {
      if (pc_lhs == PC_MULTI_ATTR)
	{
	  for (lhs = arg1->info.function.arg_list; lhs; lhs = lhs->next)
	    {
	      /* get index cardinality */
	      icard = qo_index_cardinality (env, lhs);
	      if (icard > 0.0)
		{
		  equal_selectivity *= (1.0 / icard);
		}
	      else
		{
		  /* If no index, multiply by default selectivity for each attribute */
		  equal_selectivity *= DEFAULT_EQUAL_SELECTIVITY;
		}
	    }
	}
      else if (pc_lhs == PC_ATTR)
	{
	  /* check for index on the attribute.  */
	  icard = qo_index_cardinality (env, arg1);
	  if (icard > 0.0)
	    {
	      equal_selectivity *= (1.0 / icard);
	    }
	  else
	    {
	      equal_selectivity = DEFAULT_EQUAL_SELECTIVITY;
	    }
	}

      /* determine cardinality of set or subquery */
      if (pc_rhs == PC_SET)
	{
	  if (pt_is_function (arg2))
	    {
	      list_card = pt_length_of_list (arg2->info.function.arg_list);
	    }
	  else
	    {
	      list_card = pt_length_of_list (arg2->info.value.data_value.set);
	    }
	}
      else if (pc_rhs == PC_SUBQUERY)
	{
	  if (arg2->info.query.xasl)
	    {
	      list_card = ((XASL_NODE *) arg2->info.query.xasl)->cardinality;
	    }
	  else
	    {
	      /* legacy default list_card is 1000. Maybe it won't come in here */
	      list_card = 1000.0;
	    }
	}

      /* IN values are mutually exclusive equalities, so their selectivities add; the sum is
       * naturally bounded by 1.0 (the former hard cap of 0.5 had no distributional basis). */
      double in_selectivity = list_card * equal_selectivity;
      return MIN (in_selectivity, 1.0);
    }

  return DEFAULT_IN_SELECTIVITY;
}

/*
 * qo_classify () - Determine which predicate class the node belongs in
 *   return: PRED_CLASS
 *   attr(in): pt node to classify
 */
PRED_CLASS
qo_classify (PT_NODE * attr)
{
  switch (attr->node_type)
    {
    case PT_NAME:
    case PT_DOT_:
      return PC_ATTR;

    case PT_VALUE:
      if (PT_IS_SET_TYPE (attr))
	{
	  return PC_SET;
	}
      else if (attr->type_enum == PT_TYPE_NULL)
	{
	  return PC_OTHER;
	}
      else
	{
	  return PC_CONST;
	}

    case PT_HOST_VAR:
      return PC_HOST_VAR;

    case PT_SELECT:
    case PT_UNION:
    case PT_INTERSECTION:
    case PT_DIFFERENCE:
      return PC_SUBQUERY;

    case PT_FUNCTION:
      /* (attr,attr) or (?,?) */
      if (PT_IS_SET_TYPE (attr))
	{
	  PT_NODE *func_arg;
	  func_arg = attr->info.function.arg_list;
	  for ( /* none */ ; func_arg; func_arg = func_arg->next)
	    {
	      if (func_arg->node_type == PT_NAME)
		{
		  /* none */
		}
	      else if (func_arg->node_type == PT_HOST_VAR)
		{
		  return PC_SET;
		}
	      else
		{
		  return PC_OTHER;
		}
	    }
	  return PC_MULTI_ATTR;
	}
      else
	{
	  return PC_OTHER;
	}

    case PT_EXPR:
      if (pt_is_function_index_expression (attr))
	{
	  return PC_ATTR;
	}
      [[fallthrough]];
    default:
      return PC_OTHER;
    }
}

/*
 * qo_index_cardinality () - Determine if the attribute has an index
 *   return: cardinality of the index if the index exists, otherwise return 0
 *   env(in): optimizer environment
 *   attr(in): pt node for the attribute for which we want the index cardinality
 */
static INT64
qo_index_cardinality (QO_ENV * env, PT_NODE * attr)
{
  PT_NODE *dummy;
  QO_NODE *nodep;
  QO_SEGMENT *segp;
  QO_ATTR_INFO *info;

  if (attr->node_type == PT_DOT_)
    {
      attr = attr->info.dot.arg2;
    }

  QO_ASSERT (env, (attr->node_type == PT_NAME || pt_is_function_index_expression (attr)));

  nodep = lookup_node (attr, env, &dummy);
  if (nodep == NULL)
    {
      return 0;
    }

  segp = lookup_seg (nodep, attr, env);
  if (segp == NULL)
    {
      return 0;
    }

  if (attr->info.name.meta_class == PT_RESERVED)
    {
      return 0;
    }

  info = QO_SEG_INFO (segp);
  if (info == NULL)
    {
      return 0;
    }

  if (info->ndv > 0)
    {
      INT64 ndv = info->ndv;

      if (info->cum_stats.is_indexed == true && info->cum_stats.pkeys[0] > 0)
	{
	  /* Choose the better NDV of the two. */
	  return MIN (ndv, info->cum_stats.pkeys[0]);
	}
      return ndv;
    }

  if (info->cum_stats.is_indexed != true)
    {
      return 0;
    }

  QO_ASSERT (env, info->cum_stats.pkeys_size > 0);
  QO_ASSERT (env, info->cum_stats.pkeys_size <= BTREE_STATS_PKEYS_NUM);
  QO_ASSERT (env, info->cum_stats.pkeys != NULL);

  /* return number of the first partial-key of the index on the attribute shown in the expression */
  return info->cum_stats.pkeys[0];
}

/*
 * qo_index_cardinality_with_dedup () - Determine if the attribute has an index with duplicate column checking
 *   return: cardinality of the index if the index exists, 0 when it is not known,
 *           -1 for a column already seen in seg_bitset
 *   env(in): optimizer environment
 *   attr(in): pt node for the attribute for which we want the index cardinality
 *   seg_bitset(in): segment bitset for checking if there are duplicate columns
 */
static INT64
qo_index_cardinality_with_dedup (QO_ENV * env, PT_NODE * attr, BITSET * seg_bitset)
{
  PT_NODE *dummy;
  QO_NODE *nodep;
  QO_SEGMENT *segp;
  QO_ATTR_INFO *info;

  if (attr->node_type == PT_DOT_)
    {
      attr = attr->info.dot.arg2;
    }

  QO_ASSERT (env, (attr->node_type == PT_NAME || pt_is_function_index_expression (attr)));

  nodep = lookup_node (attr, env, &dummy);
  if (nodep == NULL)
    {
      return 0;
    }

  segp = lookup_seg (nodep, attr, env);
  if (segp == NULL)
    {
      return 0;
    }

  /* check if there are duplicate columns */
  if (seg_bitset)
    {
      if (BITSET_MEMBER (*seg_bitset, QO_SEG_IDX (segp)))
	{
	  return -1;
	}
      else
	{
	  bitset_add (seg_bitset, QO_SEG_IDX (segp));
	}
    }

  if (attr->info.name.meta_class == PT_RESERVED)
    {
      return 0;
    }

  info = QO_SEG_INFO (segp);
  if (info == NULL)
    {
      return 0;
    }

  if (info->ndv > 0)
    {
      INT64 ndv = info->ndv;

      if (info->cum_stats.is_indexed == true && info->cum_stats.pkeys[0] > 0)
	{
	  /* Choose the better NDV of the two. */
	  return MIN (ndv, info->cum_stats.pkeys[0]);
	}
      return ndv;
    }

  if (info->cum_stats.is_indexed != true)
    {
      return 0;
    }

  QO_ASSERT (env, info->cum_stats.pkeys_size > 0);
  QO_ASSERT (env, info->cum_stats.pkeys_size <= BTREE_STATS_PKEYS_NUM);
  QO_ASSERT (env, info->cum_stats.pkeys != NULL);

  /* return number of the first partial-key of the index on the attribute shown in the expression */
  return info->cum_stats.pkeys[0];
}

/*
 * qo_is_all_unique_index_columns_are_equi_terms () -
 *   check if the current plan uses and
 *   index scan with all_unique_index_columns_are_equi_terms
 *
 * return    : true/false
 * plan (in) : plan to verify
 */
bool
qo_is_all_unique_index_columns_are_equi_terms (QO_PLAN * plan)
{
  if (qo_is_iscan (plan) && plan->plan_un.scan.index && plan->plan_un.scan.index->head
      && (plan->plan_un.scan.index->head->all_unique_index_columns_are_equi_terms))
    {
      return true;
    }
  return false;
}

/*
 * qo_is_iscan_from_orderby ()
 *   return: true/false
 *   plan(in):
 */
bool
qo_is_iscan_from_orderby (QO_PLAN * plan)
{
  if (plan && plan->plan_type == QO_PLANTYPE_SCAN && plan->plan_un.scan.scan_method == QO_SCANMETHOD_INDEX_ORDERBY_SCAN)
    {
      return true;
    }

  return false;
}

/*
 * qo_is_iscan_from_analytic () - is the plan a full index scan generated to supply rows in the sort order of an
 *				  analytic function (PARTITION BY + ORDER BY of its OVER clause)
 *   return: true/false
 *   plan(in):
 */
bool
qo_is_iscan_from_analytic (QO_PLAN * plan)
{
  if (plan && plan->plan_type == QO_PLANTYPE_SCAN
      && plan->plan_un.scan.scan_method == QO_SCANMETHOD_INDEX_ANALYTIC_SCAN)
    {
      return true;
    }

  return false;
}

/*
 * qo_validate_index_term_notnull ()
 *  env(in): pointer to the optimizer environment
 *  index_entryp(in): pointer to QO_INDEX_ENTRY (index entry)
 *  seg_idx(in): index (into env's segment array) of the index key segment to check
 *   return: true/false
 */
static bool
qo_validate_index_term_notnull (QO_ENV * env, QO_INDEX_ENTRY * index_entryp, int seg_idx)
{
  bool term_notnull = false;	/* init */
  PT_NODE *node;
  const char *node_name;
  QO_CLASS_INFO_ENTRY *index_class;
  int t;
  QO_TERM *termp;
  int iseg;
  QO_SEGMENT *segp;

  assert (env != NULL);
  assert (index_entryp != NULL);
  assert (index_entryp->class_ != NULL);

  index_class = index_entryp->class_;

  /* do a check on the given key segment - it should be present in the where clause check if exists a simple
   * expression with PT_IS_NOT_NULL on that key this should not contain OR operator and the PT_IS_NOT_NULL should
   * contain the column directly as parameter (PT_NAME)
   */
  for (t = 0; t < env->nterms && !term_notnull; t++)
    {
      /* get the pointer to QO_TERM structure */
      termp = QO_ENV_TERM (env, t);
      assert (termp != NULL);
      if (QO_ON_COND_TERM (termp))
	{
	  continue;
	}

      node = QO_TERM_PT_EXPR (termp);
      if (node == NULL)
	{
	  continue;
	}

      if (node && node->or_next)
	{
	  continue;
	}

      if (node->node_type == PT_EXPR && node->info.expr.op == PT_IS_NOT_NULL
	  && node->info.expr.arg1->node_type == PT_NAME)
	{
	  iseg = seg_idx;
	  if (iseg != -1 && BITSET_MEMBER (QO_TERM_SEGS (termp), iseg))
	    {
	      /* check it's the same column as the given key segment */
	      node_name = pt_get_name (node->info.expr.arg1);
	      segp = QO_ENV_SEG (env, iseg);
	      assert (segp != NULL);
	      if (!intl_identifier_casecmp (node_name, QO_SEG_NAME (segp)))
		{
		  /* we have found a term with no OR and with IS_NOT_NULL on our key. The plan is ready for group by
		   * skip!
		   */
		  term_notnull = true;
		  break;
		}
	    }
	}
    }

  return term_notnull;
}

/*
 * qo_validate_index_attr_notnull ()
 *   return: true/false
 */
static bool
qo_validate_index_attr_notnull (QO_ENV * env, QO_INDEX_ENTRY * index_entryp, PT_NODE * col)
{
  bool attr_notnull = false;	/* init */
  QO_NODE *node;
  PT_NODE *dummy;
  int i;
  QO_CLASS_INFO_ENTRY *index_class;
  QO_SEGMENT *segp = NULL;
  SM_ATTRIBUTE *attr;
  void *env_seg[2];

  /* key_term_status is -1 if no term with key, 0 if isnull or is not null terms with key and 1 if other term with key */
  int old_bail_out, key_term_status;

  assert (env != NULL);
  assert (index_entryp != NULL);
  assert (index_entryp->class_ != NULL);
  assert (index_entryp->class_->smclass != NULL);
  assert (col != NULL);

  index_class = index_entryp->class_;

  if (col->node_type != PT_NAME)
    {
      return false;		/* give up */
    }

  node = lookup_node (col, env, &dummy);
  if (node == NULL)
    {
      return false;
    }

  segp = lookup_seg (node, col, env);
  if (segp == NULL)
    {				/* is invalid case */
      assert (false);
      return false;
    }

  for (i = 0; i < index_entryp->col_num; i++)
    {
      if (index_entryp->seg_idxs[i] == QO_SEG_IDX (segp))
	{
	  break;		/* found */
	}
    }
  if (i >= index_entryp->col_num)
    {
      /* col is not included in this index */
      return false;
    }

  assert (segp != NULL);
#if !defined(NDEBUG)
  {
    const char *col_name = pt_get_name (col);

    assert (!intl_identifier_casecmp (QO_SEG_NAME (segp), col_name));
  }
#endif

  /* we now search in the class columns for the index key */
  for (i = 0; i < index_class->smclass->att_count; i++)
    {
      attr = &index_class->smclass->attributes[i];
      if (attr && !intl_identifier_casecmp (QO_SEG_NAME (segp), attr->header.name))
	{
	  if (attr->flags & SM_ATTFLAG_NON_NULL)
	    {
	      attr_notnull = true;
	    }
	  else
	    {
	      attr_notnull = false;
	    }

	  break;
	}
    }
  if (i >= index_class->smclass->att_count)
    {
      /* column wasn't found - this should not happen! */
      assert (false);
      return false;
    }

  /* now search for not terms with the key */
  if (attr_notnull != true)
    {
      /* save old value of bail_out */
      old_bail_out = env->bail_out;
      env->bail_out = -1;	/* no term found value */

      /* check for isnull terms with the key */
      env_seg[0] = (void *) env;
      env_seg[1] = (void *) segp;
      parser_walk_tree (env->parser, QO_ENV_PT_TREE (env)->info.query.q.select.where, qo_search_isnull_key_expr,
			env_seg, NULL, NULL);

      /* restore old value and keep walk_tree result in key_term_status */
      key_term_status = env->bail_out;
      env->bail_out = old_bail_out;

      /* if there is no isnull on the key, check that the key appears in some term and if so, make sure that that term
       * doesn't have a OR
       */
      if (key_term_status == 1)
	{
	  BITSET expr_segments, key_segment;
	  QO_TERM *termp;
	  PT_NODE *pt_expr;

	  bitset_init (&expr_segments, env);
	  bitset_init (&key_segment, env);

	  /* key segment bitset */
	  bitset_add (&key_segment, QO_SEG_IDX (segp));

	  /* key found in a term */
	  for (i = 0; i < env->nterms; i++)
	    {
	      termp = QO_ENV_TERM (env, i);
	      assert (termp != NULL);

	      pt_expr = QO_TERM_PT_EXPR (termp);
	      if (pt_expr == NULL)
		{
		  continue;
		}

	      /* a disjunction does not reject NULL keys: an or_next chain, or a factor pt_cnf () kept whole
	       * as a PT_OR tree */
	      if (pt_expr->or_next || (pt_expr->node_type == PT_EXPR && pt_expr->info.expr.op == PT_OR))
		{
		  BITSET_CLEAR (expr_segments);

		  qo_expr_segs (env, pt_expr, &expr_segments);
		  if (bitset_intersects (&expr_segments, &key_segment))
		    {
		      break;	/* give up */
		    }
		}
	    }

	  if (i >= env->nterms)
	    {
	      /* the walk above takes the key as read also under IS FALSE, in a bound of a RANGE or inside a subquery,
	       * so a term must prove that it cannot be TRUE on a NULL key; an ON condition of an outer join does not
	       * filter the preserved table, nor does a path term */
	      for (i = 0; i < env->nterms && !attr_notnull; i++)
		{
		  termp = QO_ENV_TERM (env, i);
		  pt_expr = QO_TERM_PT_EXPR (termp);
		  if (pt_expr != NULL && pt_expr->or_next == NULL && !QO_ON_COND_TERM (termp)
		      && !QO_IS_PATH_TERM (termp) && !QO_IS_FAKE_TERM (termp))
		    {
		      attr_notnull = qo_expr_rejects_null (env->parser, pt_expr, col->info.name.spec_id, col);
		    }
		}
	    }

	  bitset_delset (&key_segment);
	  bitset_delset (&expr_segments);
	}
    }

  return attr_notnull;
}

/*
 * qo_validate_index_for_sort () - checks whether an index can be used to
 *                                  skip sorting for ORDER BY or GROUP BY.
 *  env(in): pointer to the optimizer environment
 *  ni_entryp(in): pointer to QO_NODE_INDEX_ENTRY (node index entry)
 *  sort_type(in): SORT_GROUPBY for GROUP BY, SORT_ORDERBY for ORDER BY
 *  return: 1 if the index can be used, 0 otherwise
 */
static int
qo_validate_index_for_sort (QO_ENV * env, QO_NODE_INDEX_ENTRY * ni_entryp, SORT_TYPE sort_type)
{
  assert (ni_entryp != NULL);
  assert (ni_entryp->head != NULL);
  assert (ni_entryp->head->class_ != NULL);
  assert (sort_type == SORT_GROUPBY || sort_type == SORT_ORDERBY);

  if (sort_type == SORT_GROUPBY)
    {
      if (!QO_ENV_PT_TREE (env) || !QO_ENV_PT_TREE (env)->info.query.q.select.group_by)
	{
	  return 0;
	}
    }
  else if (sort_type == SORT_ORDERBY)
    {
      if (!QO_ENV_PT_TREE (env) || !QO_ENV_PT_TREE (env)->info.query.order_by)
	{
	  return 0;
	}
    }

  return qo_index_holds_all_rows (env, ni_entryp->head) ? 1 : 0;
}

/*
 * qo_index_holds_all_rows () - checks whether every row of the class has a key in the index, so that a full
 *				index scan returns all the rows a sequential scan would
 *  return: true if no row can be left out of the index by an all-null key
 *  env(in): pointer to the optimizer environment
 *  index_entryp(in): index entry whose class, constraints and segments are set, as they are when the graph decides a
 *		      loose index scan (qo_get_ils_prefix_length ()); the proof reads the terms of env and its WHERE
 */
bool
qo_index_holds_all_rows (QO_ENV * env, QO_INDEX_ENTRY * index_entryp)
{
  int i, ncols;
  bool is_func_leading;
  SM_ATTRIBUTE *attr;
  QO_SEGMENT *segp;

  assert (index_entryp->constraints != NULL);

  /* Any non-null key column prevents an all-null composite key.
   * Keep prefix, filter, and function indexes limited to the first key column.
   *
   * qo_is_filter_index() requires force > 0, so check the filter predicate directly. */
  ncols = (qo_is_prefix_index (index_entryp) || index_entryp->constraints->filter_predicate != NULL
	   || index_entryp->constraints->func_index_info != NULL) ? 1 : index_entryp->col_num;

  is_func_leading = (index_entryp->constraints->func_index_info != NULL
		     && index_entryp->constraints->func_index_info->col_id == 0);

  for (i = 0; i < ncols; i++)
    {
      /* Schema NOT NULL can prove an unreferenced key column without a QO_SEGMENT.
       * Skip it for a function-index key, since attributes[] refers to the function argument. */
      if (!(i == 0 && is_func_leading))
	{
	  attr = index_entryp->constraints->attributes[i];
	  if (attr != NULL && (attr->flags & SM_ATTFLAG_NON_NULL))
	    {
	      return true;
	    }
	}

      if (i >= index_entryp->nsegs || index_entryp->seg_idxs[i] == -1)
	{
	  continue;
	}

      if (qo_validate_index_term_notnull (env, index_entryp, index_entryp->seg_idxs[i]))
	{
	  return true;
	}

      segp = QO_ENV_SEG (env, index_entryp->seg_idxs[i]);
      if (segp != NULL && qo_validate_index_attr_notnull (env, index_entryp, QO_SEG_PT_NODE (segp)))
	{
	  return true;
	}
    }

  return false;
}

typedef struct qo_analytic_cover_arg QO_ANALYTIC_COVER_ARG;
struct qo_analytic_cover_arg
{
  QO_ENV *env;
  QO_INDEX_ENTRY *index_entryp;
  PT_NODE *select_list;
  bool is_desc_scan;		/* USE_DESC_IDX: the index is scanned backward */
  bool has_covered;		/* some sort list is a prefix of the index key order */
  bool has_uncovered;		/* some non-empty sort list is not a prefix of the index key order */
};

/*
 * qo_index_covers_analytic_sort_pre () - parser_walk_tree pre-callback that measures how much of the sort list of
 *					  the visited analytic function the index key order covers
 *   return: tree
 *   parser(in):
 *   tree(in):
 *   arg(in/out): QO_ANALYTIC_COVER_ARG *
 *   continue_walk(in/out):
 *
 * Note: The sort list is PARTITION BY followed by ORDER BY, matched with the rules of
 *   pt_count_analytic_covered_sort_list (), which decides the sort skip at XASL generation.
 */
static PT_NODE *
qo_index_covers_analytic_sort_pre (PARSER_CONTEXT * parser, PT_NODE * tree, void *arg, int *continue_walk)
{
  QO_ANALYTIC_COVER_ARG *cover = (QO_ANALYTIC_COVER_ARG *) arg;
  QO_INDEX_ENTRY *index_entryp = cover->index_entryp;
  QO_SEGMENT *seg;
  PT_NODE *spec_lists[2], *spec, *expr;
  int list_idx, seg_idx, pos, sort_len, covered_len;
  bool is_desc, is_covering;

  if (PT_IS_QUERY (tree))
    {
      /* analytic functions of a subquery do not see the rows of this scan */
      *continue_walk = PT_LIST_WALK;
      return tree;
    }

  if (!PT_IS_ANALYTIC_NODE (tree))
    {
      return tree;
    }

  *continue_walk = PT_LIST_WALK;

  spec_lists[0] = tree->info.function.analytic.partition_by;
  spec_lists[1] = tree->info.function.analytic.order_by;

  sort_len = covered_len = 0;
  is_covering = true;
  for (list_idx = 0; list_idx < 2; list_idx++)
    {
      for (spec = spec_lists[list_idx]; spec != NULL; spec = spec->next)
	{
	  sort_len++;
	  if (!is_covering)
	    {
	      continue;
	    }

	  is_covering = false;
	  if (spec->node_type != PT_SORT_SPEC || covered_len >= index_entryp->nsegs)
	    {
	      continue;
	    }

	  seg_idx = index_entryp->seg_idxs[covered_len];
	  if (seg_idx == -1)
	    {
	      continue;
	    }

	  seg = QO_ENV_SEG (cover->env, seg_idx);
	  if (QO_SEG_FUNC_INDEX (seg))
	    {
	      is_desc = index_entryp->constraints->func_index_info->fi_domain->is_desc;
	    }
	  else
	    {
	      is_desc = index_entryp->constraints->asc_desc[covered_len];
	    }

	  if (cover->is_desc_scan)
	    {
	      is_desc = !is_desc;
	    }

	  /* an ascending index run supplies NULLs first and a descending run supplies NULLs last */
	  if (spec->info.sort_spec.asc_or_desc == PT_DESC)
	    {
	      if (!is_desc || pt_to_null_ordering (spec) != S_NULLS_LAST)
		{
		  continue;
		}
	    }
	  else
	    {
	      if (is_desc || pt_to_null_ordering (spec) != S_NULLS_FIRST)
		{
		  continue;
		}
	    }

	  /* a sort key that is also in the select list is replaced by its position in the list */
	  expr = spec->info.sort_spec.expr;
	  if (expr != NULL && expr->node_type == PT_VALUE && spec->info.sort_spec.pos_descr.pos_no > 0)
	    {
	      for (expr = cover->select_list, pos = 1; expr != NULL && pos < spec->info.sort_spec.pos_descr.pos_no;
		   expr = expr->next, pos++)
		{
		  ;
		}
	    }

	  if (expr == NULL || pt_check_path_eq (parser, expr, QO_SEG_PT_NODE (seg)) != 0)
	    {
	      continue;
	    }

	  covered_len++;
	  is_covering = true;
	}
    }

  if (sort_len > 0)
    {
      if (covered_len == sort_len)
	{
	  cover->has_covered = true;
	}
      else
	{
	  cover->has_uncovered = true;
	}
    }

  return tree;
}

/*
 * qo_index_covers_analytic_sort () - checks whether a full scan of the index returns the rows in the sort order of
 *				      an analytic sort group of the query, so that the analytic evaluation can skip
 *				      its sort (CBRD-26473)
 *   return: true if the PARTITION BY + ORDER BY list of every analytic function with a sort list is a prefix of
 *	     the index key order
 *   env(in): pointer to the optimizer environment
 *   node(in): the node scanned by the index
 *   ni_entryp(in): pointer to QO_NODE_INDEX_ENTRY (node index entry)
 *   any(in): true to ask whether the index key order covers the sort list of at least one analytic function, in a
 *	      join too: XASL generation may then skip a sort on the key order of the scan
 *
 * Note: XASL generation evaluates analytic functions in sort groups and may merge the sort lists of compatible
 *   functions into one (pt_metadomains_compatible () compares PARTITION BY keys as sets), so a function that the
 *   index order covers can end up in a group sorted by a key the index does not supply. Only when every sort list
 *   is a prefix of the index key order is the merged key a prefix of it as well (the sort columns are numbered in
 *   the order they first appear, which is then the index order), so that the first group surely skips its sort.
 */
static bool
qo_index_covers_analytic_sort (QO_ENV * env, QO_NODE * node, QO_NODE_INDEX_ENTRY * ni_entryp, bool any)
{
  PARSER_CONTEXT *parser = QO_ENV_PARSER (env);
  PT_NODE *tree = QO_ENV_PT_TREE (env);
  QO_INDEX_ENTRY *index_entryp = ni_entryp->head;
  QO_ANALYTIC_COVER_ARG cover;

  if (tree == NULL || tree->node_type != PT_SELECT)
    {
      return false;
    }

  /* The analytic functions see the scan order only when the scan feeds them directly: no join, grouping or
   * hierarchical query in between. A partitioned class or a class hierarchy is scanned one class at a time, which
   * does not keep the index order across the classes. */
  if (tree->info.query.q.select.group_by != NULL || tree->info.query.q.select.connect_by != NULL
      || pt_has_aggregate (parser, tree) || !pt_has_analytic (parser, tree) || QO_NODE_IS_CLASS_HIERARCHY (node))
    {
      return false;
    }

  if (!any && (env->nnodes != 1 || qo_is_prefix_index (index_entryp) || !qo_index_holds_all_rows (env, index_entryp)))
    {
      return false;
    }

  cover.env = env;
  cover.index_entryp = index_entryp;
  cover.select_list = tree->info.query.q.select.list;
  /* the scan is descending only for USE_DESC_IDX without NO_DESC_IDX: pt_gen_optimized_plan () sets use_desc_index
   * for the first and clears it for the second */
  cover.is_desc_scan = ((tree->info.query.q.select.hint & PT_HINT_USE_IDX_DESC) != 0
			&& (tree->info.query.q.select.hint & PT_HINT_NO_IDX_DESC) == 0);
  cover.has_covered = false;
  cover.has_uncovered = false;
  (void) parser_walk_tree (parser, tree->info.query.q.select.list, qo_index_covers_analytic_sort_pre, &cover, NULL,
			   NULL);

  return cover.has_covered && (any || !cover.has_uncovered);
}

/*
 * qo_full_iscan_keeps_rows () - checks whether a full scan of the index returns every row the query keeps
 *  return: true if the rows whose key is all NULL (absent from the index) cannot reach the result
 *  env(in): pointer to the optimizer environment
 *  node(in): scanned node
 *  ni_entryp(in): node index entry
 */
static bool
qo_full_iscan_keeps_rows (QO_ENV * env, QO_NODE * node, QO_NODE_INDEX_ENTRY * ni_entryp)
{
  QO_INDEX_ENTRY *index_entryp = ni_entryp->head;
  QO_EQCLASS *eqclass;
  QO_TERM *term;
  PT_NODE *spec;
  int seg_idx, t;
  bool null_supplying;

  if (qo_index_holds_all_rows (env, index_entryp))
    {
      return true;
    }

  seg_idx = index_entryp->seg_idxs[0];
  eqclass = QO_SEG_EQCLASS (QO_ENV_SEG (env, seg_idx));

  null_supplying = false;
  spec = QO_NODE_ENTITY_SPEC (node);
  if (spec->info.spec.join_type == PT_JOIN_LEFT_OUTER)
    {
      null_supplying = true;
      for (spec = spec->next; spec != NULL; spec = spec->next)
	{
	  if (spec->info.spec.join_type == PT_JOIN_RIGHT_OUTER)
	    {
	      null_supplying = false;
	      break;
	    }
	}
    }

  for (t = 0; t < env->nedges; t++)
    {
      term = QO_ENV_TERM (env, t);
      if (QO_TERM_CLASS (term) != QO_TC_JOIN || QO_TERM_EQCLASS (term) != eqclass
	  || !BITSET_MEMBER (QO_TERM_SEGS (term), seg_idx))
	{
	  continue;
	}

      /* a NULL key never satisfies the equality: filtered by WHERE, or left unmatched by this node's own ON */
      if (!QO_ON_COND_TERM (term))
	{
	  return true;
	}

      if (null_supplying && QO_TERM_LOCATION (term) == QO_NODE_LOCATION (node))
	{
	  return true;
	}
    }

  return false;
}

/*
 * qo_is_full_iscan_candidate () - checks whether a range-less scan of the index can feed a merge join in key order
 *  return: true if the scan is worth generating
 *  env(in): pointer to the optimizer environment
 *  node(in): scanned node
 *  ni_entryp(in): node index entry
 *
 * Note: index-level part of qo_iscan_order (); the plan built from it must get an order.
 */
static bool
qo_is_full_iscan_candidate (QO_ENV * env, QO_NODE * node, QO_NODE_INDEX_ENTRY * ni_entryp)
{
  QO_INDEX_ENTRY *index_entryp = ni_entryp->head;
  TP_DOMAIN *col_type;

  if (!prm_get_bool_value (PRM_ID_OPTIMIZER_ENABLE_MERGE_JOIN)
      || (QO_NODE_HINT (node) & (PT_HINT_USE_NL | PT_HINT_USE_IDX | PT_HINT_USE_HASH)))
    {
      return false;
    }

  if (QO_ENV_PT_TREE (env) == NULL || !qo_index_keeps_asc_key_order (env, node, index_entryp))
    {
      return false;
    }

  if (index_entryp->constraints->filter_predicate != NULL || index_entryp->constraints->func_index_info != NULL)
    {
      return false;
    }

  if (index_entryp->nsegs < 1)
    {
      return false;
    }

  col_type = (TP_DOMAIN_TYPE (index_entryp->key_type) == DB_TYPE_MIDXKEY)
    ? index_entryp->key_type->setdomain : index_entryp->key_type;
  if (col_type == NULL || !qo_key_seg_is_asc_column (env, col_type, index_entryp->seg_idxs[0]))
    {
      return false;
    }

  if (QO_SEG_EQCLASS (QO_ENV_SEG (env, index_entryp->seg_idxs[0])) == QO_UNORDERED)
    {
      return false;
    }

  return qo_full_iscan_keeps_rows (env, node, ni_entryp);
}

/*
 * qo_search_isnull_key_expr () -
 *   return: PT_NODE *
 *   parser(in): parser environment
 *   tree(in): tree to walk
 *   arg(in):
 *   continue_walk(in):
 *
 * Note: for env->bail_out values, check key_term_status in
 *	  qo_validate_index_attr_notnull
 */
static PT_NODE *
qo_search_isnull_key_expr (PARSER_CONTEXT * parser, PT_NODE * tree, void *arg, int *continue_walk)
{
  BITSET expr_segments, key_segment;
  QO_ENV *env;
  QO_SEGMENT *segm;
  void **env_seg = (void **) arg;

  env = (QO_ENV *) env_seg[0];
  segm = (QO_SEGMENT *) env_seg[1];

  *continue_walk = PT_CONTINUE_WALK;

  /* key segment bitset */
  bitset_init (&key_segment, env);
  bitset_add (&key_segment, QO_SEG_IDX (segm));

  bitset_init (&expr_segments, env);
  if (tree->node_type == PT_EXPR)
    {
      /* get all segments in this expression */
      qo_expr_segs (env, tree, &expr_segments);

      /* now check if the key segment is in there */
      if (bitset_intersects (&expr_segments, &key_segment))
	{
	  int nullable_terms = 0;
	  qo_check_nullable_expr (parser, tree, &nullable_terms, NULL);
	  /* this expr contains the key segment */
	  if (nullable_terms >= 1)
	    {
	      /* 0 all the way, suppress other terms found */
	      env->bail_out = 0;
	      *continue_walk = PT_STOP_WALK;

	      return tree;
	    }
	  else if (env->bail_out == -1)
	    {
	      /* set as 1 only if we haven't found any isnull terms */
	      env->bail_out = 1;
	    }
	}
    }

  return tree;
}

/*
 * qo_get_col_product_ndv () -
 *   return: PT_NODE *
 *   parser(in): parser environment
 *   tree(in): tree to walk
 *   arg(in):
 *   continue_walk(in):
 *
 * Note: get product of NDV of each column on GROUP BY
 */
static PT_NODE *
qo_get_col_product_ndv (PARSER_CONTEXT * parser, PT_NODE * tree, void *arg, int *continue_walk)
{
  NDV_INFO *ndv_info = (NDV_INFO *) arg;
  INT64 ndv;

  *continue_walk = PT_CONTINUE_WALK;

  if (PT_IS_QUERY_NODE_TYPE (tree->node_type))
    {
      *continue_walk = PT_LIST_WALK;
      return tree;
    }
  else if (pt_is_attr (tree))
    {
      ndv = qo_index_cardinality_with_dedup (ndv_info->env, pt_get_end_path_node (tree), &ndv_info->seg_bitset);
      if (ndv > 0)
	{
	  ndv_info->has_ndv = true;

	  /* divide before multiplying: with many columns the product itself does not fit in any integer type */
	  if (ndv_info->total_ndv >= ndv_info->max_ndv / ndv)
	    {
	      ndv_info->total_ndv = ndv_info->max_ndv;
	      *continue_walk = PT_STOP_WALK;
	    }
	  else
	    {
	      ndv_info->total_ndv *= ndv;
	    }
	}
      else if (ndv == 0)
	{
	  ndv_info->has_unknown = true;
	}
    }

  return tree;
}

/*
 * qo_plan_iscan_terms_cmp () - compare 2 index scan plans with terms
 *   return:  one of {PLAN_COMP_UNK, PLAN_COMP_LT, PLAN_COMP_EQ, PLAN_COMP_GT}
 *   a(in):
 *   b(in):
 */
static QO_PLAN_COMPARE_RESULT
qo_plan_iscan_terms_cmp (QO_PLAN * a, QO_PLAN * b)
{
  QO_NODE_INDEX_ENTRY *a_ni, *b_ni;
  QO_INDEX_ENTRY *a_ent, *b_ent;
  QO_ATTR_CUM_STATS *a_cum, *b_cum;
  int a_range, b_range;		/* num iscan range terms */
  int a_filter, b_filter;	/* num iscan filter terms */

  if (QO_NODE_IDX (a->plan_un.scan.node) != QO_NODE_IDX (b->plan_un.scan.node))
    {
      return PLAN_COMP_UNK;
    }

  if (!qo_is_interesting_order_scan (a) || !qo_is_interesting_order_scan (b))
    {
      assert_release (qo_is_interesting_order_scan (a));
      assert_release (qo_is_interesting_order_scan (b));

      return PLAN_COMP_UNK;
    }

  /* index entry of spec 'a' */
  a_ni = a->plan_un.scan.index;
  a_ent = (a_ni)->head;
  a_cum = &(a_ni)->cum_stats;
  assert (a_cum != NULL);

  /* index range terms */
  a_range = bitset_cardinality (&(a->plan_un.scan.terms));
  if (a_range > 0 && !(a->plan_un.scan.index_equi))
    {
      a_range--;		/* set the last equal range term */
    }

  /* index filter terms */
  a_filter = bitset_cardinality (&(a->plan_un.scan.kf_terms));

  /* index entry of spec 'b' */
  b_ni = b->plan_un.scan.index;
  b_ent = (b_ni)->head;
  b_cum = &(b_ni)->cum_stats;
  assert (b_cum != NULL);

  /* index range terms */
  b_range = bitset_cardinality (&(b->plan_un.scan.terms));
  if (b_range > 0 && !(b->plan_un.scan.index_equi))
    {
      b_range--;		/* set the last equal range term */
    }

  /* index filter terms */
  b_filter = bitset_cardinality (&(b->plan_un.scan.kf_terms));

  assert (a_range >= 0);
  assert (b_range >= 0);

  /* STEP 1: check by terms containment */

  if (bitset_is_equivalent (&(a->plan_un.scan.terms), &(b->plan_un.scan.terms)))
    {
      /* both plans have the same range terms we will check now the key filter terms */
      if (a_filter > b_filter)
	{
	  return PLAN_COMP_LT;
	}
      else if (a_filter < b_filter)
	{
	  return PLAN_COMP_GT;
	}

      /* prefer covering scan */
      if (qo_is_index_covering_scan (a) && !qo_is_index_covering_scan (b))
	{
	  return PLAN_COMP_LT;
	}
      else if (!qo_is_index_covering_scan (a) && qo_is_index_covering_scan (b))
	{
	  return PLAN_COMP_GT;
	}

      /* both have the same range terms and same number of filters */
      if (a_cum && b_cum)
	{
	  /* take the smaller index pages */
	  if (a_cum->pages < b_cum->pages)
	    {
	      return PLAN_COMP_LT;
	    }
	  else if (a_cum->pages > b_cum->pages)
	    {
	      return PLAN_COMP_GT;
	    }

	  assert (a_cum->pkeys_size <= BTREE_STATS_PKEYS_NUM);
	  assert (b_cum->pkeys_size <= BTREE_STATS_PKEYS_NUM);

	  /* take the smaller index pkeys_size */
	  if (a_cum->pkeys_size < b_cum->pkeys_size)
	    {
	      return PLAN_COMP_LT;
	    }
	  else if (a_cum->pkeys_size > b_cum->pkeys_size)
	    {
	      return PLAN_COMP_GT;
	    }
	}

      /* both have the same number of index pages and pkeys_size */
      return PLAN_COMP_EQ;
    }
  else if (a_range > 0 && bitset_subset (&(a->plan_un.scan.terms), &(b->plan_un.scan.terms)))
    {
      return PLAN_COMP_LT;
    }
  else if (b_range > 0 && bitset_subset (&(b->plan_un.scan.terms), &(a->plan_un.scan.terms)))
    {
      return PLAN_COMP_GT;
    }

  /* check if it is an unique index and all columns are equi */
  if (qo_is_all_unique_index_columns_are_equi_terms (a) && !qo_is_all_unique_index_columns_are_equi_terms (b))
    {
      return PLAN_COMP_LT;
    }
  else if (!qo_is_all_unique_index_columns_are_equi_terms (a) && qo_is_all_unique_index_columns_are_equi_terms (b))
    {
      return PLAN_COMP_GT;
    }

  /* STEP 2: check by term cardinality */

  if (a->plan_un.scan.index_equi == b->plan_un.scan.index_equi)
    {
      if (a_range > b_range)
	{
	  return PLAN_COMP_LT;
	}
      else if (a_range < b_range)
	{
	  return PLAN_COMP_GT;
	}

      assert (a_range == b_range);

      /* both plans have the same number of range terms we will check now the key filter terms */
      if (a_filter > b_filter)
	{
	  return PLAN_COMP_LT;
	}
      else if (a_filter < b_filter)
	{
	  return PLAN_COMP_GT;
	}

      /* both have the same number of range terms and same number of filters */
      return PLAN_COMP_EQ;
    }

  return PLAN_COMP_EQ;		/* is equal with terms not cost */
}

/*
 * qo_group_by_skip_plans_cmp () - compare 2 index scan plans by group by skip
 *   return:  one of {PLAN_COMP_UNK, PLAN_COMP_LT, PLAN_COMP_EQ, PLAN_COMP_GT}
 *   a(in):
 *   b(in):
 */
static QO_PLAN_COMPARE_RESULT
qo_group_by_skip_plans_cmp (QO_PLAN * a, QO_PLAN * b)
{
  QO_INDEX_ENTRY *a_ent, *b_ent;

  if (!qo_is_interesting_order_scan (a) || !qo_is_interesting_order_scan (b))
    {
      return PLAN_COMP_UNK;
    }

  a_ent = a->plan_un.scan.index->head;
  b_ent = b->plan_un.scan.index->head;

  if (a_ent == NULL || b_ent == NULL)
    {
      assert (false);
      return PLAN_COMP_UNK;
    }

  if (qo_is_index_iss_scan (a) || qo_is_index_loose_scan (a))
    {
      return PLAN_COMP_UNK;
    }

  if (qo_is_index_iss_scan (b) || qo_is_index_loose_scan (b))
    {
      return PLAN_COMP_UNK;
    }

  if (a_ent->groupby_skip)
    {
      if (b_ent->groupby_skip)
	{
	  return qo_plan_iscan_terms_cmp (a, b);
	}
      else
	{
	  return PLAN_COMP_LT;
	}
    }
  else
    {
      if (b_ent->groupby_skip)
	{
	  return PLAN_COMP_GT;
	}
    }

  return PLAN_COMP_EQ;
}

/*
 * qo_order_by_skip_plans_cmp () - compare 2 index scan plans by order by skip
 *   return:  one of {PLAN_COMP_UNK, PLAN_COMP_LT, PLAN_COMP_EQ, PLAN_COMP_GT}
 *   a(in):
 *   b(in):
 */
static QO_PLAN_COMPARE_RESULT
qo_order_by_skip_plans_cmp (QO_PLAN * a, QO_PLAN * b)
{
  QO_INDEX_ENTRY *a_ent, *b_ent;

  if (!qo_is_interesting_order_scan (a) || !qo_is_interesting_order_scan (b))
    {
      return PLAN_COMP_UNK;
    }

  a_ent = a->plan_un.scan.index->head;
  b_ent = b->plan_un.scan.index->head;

  if (a_ent == NULL || b_ent == NULL)
    {
      assert (false);
      return PLAN_COMP_UNK;
    }

  if (qo_is_index_iss_scan (a) || qo_is_index_loose_scan (a))
    {
      return PLAN_COMP_UNK;
    }

  if (qo_is_index_iss_scan (b) || qo_is_index_loose_scan (b))
    {
      return PLAN_COMP_UNK;
    }

  if (a_ent->orderby_skip)
    {
      if (b_ent->orderby_skip)
	{
	  return qo_plan_iscan_terms_cmp (a, b);
	}
      else
	{
	  return PLAN_COMP_LT;
	}
    }
  else
    {
      if (b_ent->orderby_skip)
	{
	  return PLAN_COMP_GT;
	}
    }

  return PLAN_COMP_EQ;
}

/*
 * qo_plan_order_iss_direction () - the direction an INDEX_SS_ASC or INDEX_SS_DESC hint fixes for the scan whose key
 *				    order the plan returns its rows in
 *   return: PT_HINT_INDEX_SS_ASC, PT_HINT_INDEX_SS_DESC or PT_HINT_NONE
 *   plan(in): a plan
 *
 * Note: follows the plan down to its scan as qo_plan_compute_iscan_sort_list () does. A skip of the ORDER BY or the
 *	 GROUP BY must not need the other direction.
 */
static PT_HINT_ENUM
qo_plan_order_iss_direction (QO_PLAN * plan)
{
  while (plan != NULL && plan->plan_type != QO_PLANTYPE_SCAN)
    {
      switch (plan->plan_type)
	{
	case QO_PLANTYPE_FOLLOW:
	  plan = plan->plan_un.follow.head;
	  break;

	case QO_PLANTYPE_JOIN:
	  plan = (plan->plan_un.join.join_method == QO_JOINMETHOD_HASH_JOIN) ? NULL : plan->plan_un.join.outer;
	  break;

	case QO_PLANTYPE_SORT:
	  plan = plan->plan_un.sort.subplan;
	  break;

	default:
	  plan = NULL;
	  break;
	}
    }

  return qo_iss_hint_direction (plan);
}

/*
 * qo_set_iss_hint_direction () - qo_walk_plan_tree () function that turns an index skip scan the way its
 *				  INDEX_SS_ASC or INDEX_SS_DESC hint asks
 *   return: NO_ERROR
 *   plan(in): a scan of the chosen plan
 *   arg(in): not used
 */
static int
qo_set_iss_hint_direction (QO_PLAN * plan, void *arg)
{
  PT_HINT_ENUM direction = qo_iss_hint_direction (plan);
  QO_INDEX_ENTRY *index_entryp;

  if (direction != PT_HINT_NONE)
    {
      /* a class hierarchy scan has an entry for each class, and every class must scan the same way */
      for (index_entryp = plan->plan_un.scan.index->head; index_entryp != NULL; index_entryp = index_entryp->next)
	{
	  index_entryp->use_descending = (direction == PT_HINT_INDEX_SS_DESC);
	}
    }

  return NO_ERROR;
}

/*
 * qo_check_orderby_skip_descending - checks whether an index plan will
 *	    skip order by if its columns changes their direction.
 *   return:  true or false
 *   plan (in): input index plan to be analyzed
 */
static bool
qo_check_orderby_skip_descending (QO_PLAN * plan)
{
  bool orderby_skip = false;
  QO_ENV *env;
  PT_NODE *tree, *trav, *order_by;

  env = NULL;
  tree = order_by = NULL;

  if (plan == NULL)
    {
      return false;
    }
  if (plan->info)
    {
      env = plan->info->env;
    }

  if (env == NULL)
    {
      return false;
    }

  tree = QO_ENV_PT_TREE (env);

  if (tree == NULL)
    {
      return false;
    }

  if ((tree->info.query.q.select.hint & PT_HINT_NO_IDX_DESC)
      || qo_plan_order_iss_direction (plan) == PT_HINT_INDEX_SS_ASC)
    {
      return false;
    }

  order_by = tree->info.query.order_by;

  for (trav = plan->iscan_sort_list; trav; trav = trav->next)
    {
      /* change PT_ASC to PT_DESC and vice-versa */
      trav->info.sort_spec.asc_or_desc = (PT_MISC_TYPE) (PT_ASC + PT_DESC - trav->info.sort_spec.asc_or_desc);
    }

  /* test again the order by skip */
  orderby_skip = pt_sort_spec_cover (plan->iscan_sort_list, order_by);

  /* change back directions */
  for (trav = plan->iscan_sort_list; trav; trav = trav->next)
    {
      /* change PT_ASC to PT_DESC and vice-versa */
      trav->info.sort_spec.asc_or_desc = (PT_MISC_TYPE) (PT_ASC + PT_DESC - trav->info.sort_spec.asc_or_desc);
    }

  return orderby_skip;
}

/*
 * qo_check_skip_term - checks whether term can be skipped.
 *	    skip term which is already logically evaluated.
 *   return:  true or false
 *   plan (in): input index plan to be analyzed
 */
static bool
qo_check_skip_term (QO_ENV * env, BITSET visited_segs, QO_TERM * term, BITSET * visited_terms,
		    BITSET * cur_visited_terms)
{
  BITSET remaining_terms, connected_segs, all_visited_terms, eq_visited_segs;
  BITSET_ITERATOR bi;
  QO_TERM *tmp_term;
  int i, prev_card;
  bool result;

  /* check unvisited segments */
  if (!bitset_subset (&visited_segs, &(QO_TERM_SEGS (term))))
    {
      return false;
    }
  bitset_init (&remaining_terms, env);
  bitset_init (&connected_segs, env);
  bitset_init (&all_visited_terms, env);
  bitset_init (&eq_visited_segs, env);

  /* gather terms having same eqclass */
  bitset_union (&all_visited_terms, visited_terms);
  bitset_union (&all_visited_terms, cur_visited_terms);

  for (i = bitset_iterate (&all_visited_terms, &bi); i != -1; i = bitset_next_member (&bi))
    {
      tmp_term = QO_ENV_TERM (env, i);

      if (QO_TERM_EQCLASS (tmp_term) == QO_TERM_EQCLASS (term))
	{
	  /* an outer join's ON equality is false on the rows it NULL-pads, so it cannot connect the eqclass */
	  if (QO_ON_COND_TERM (tmp_term) && QO_NODE_IS_OUTER_JOIN (QO_ENV_NODE (env, QO_TERM_LOCATION (tmp_term))))
	    {
	      continue;
	    }

	  bitset_add (&remaining_terms, i);
	  bitset_union (&eq_visited_segs, &(QO_TERM_SEGS (tmp_term)));
	}
    }

  /* check number of remaining terms. at least n-1 terms can be fully connected. */
  if (bitset_cardinality (&remaining_terms) < bitset_cardinality (&eq_visited_segs) - 1)
    {
      result = false;
      goto end;
    }

  /* check whether segments of eqclass are fully connected */
  prev_card = bitset_cardinality (&remaining_terms);
  while (!bitset_is_empty (&remaining_terms))
    {
      for (i = bitset_iterate (&remaining_terms, &bi); i != -1; i = bitset_next_member (&bi))
	{
	  tmp_term = QO_ENV_TERM (env, i);

	  if (bitset_is_empty (&connected_segs) || bitset_intersects (&connected_segs, &(QO_TERM_SEGS (tmp_term))))
	    {
	      /* first time or connected segs */
	      bitset_union (&connected_segs, &(QO_TERM_SEGS (tmp_term)));
	      bitset_remove (&remaining_terms, i);
	    }
	}

      if (prev_card == bitset_cardinality (&remaining_terms))
	{
	  /* There are no more connected terms. */
	  break;
	}
      prev_card = bitset_cardinality (&remaining_terms);
    }

  if (bitset_subset (&connected_segs, &(QO_TERM_SEGS (term))))
    {
      /* already evaluated */
      result = true;
    }
  else
    {
      result = false;
    }

end:
  bitset_delset (&remaining_terms);
  bitset_delset (&connected_segs);
  bitset_delset (&all_visited_terms);
  bitset_delset (&eq_visited_segs);

  return result;
}

/*
 * qo_is_iscan_from_groupby ()
 *   return: true/false
 *   plan(in):
 */
bool
qo_is_iscan_from_groupby (QO_PLAN * plan)
{
  if (plan && plan->plan_type == QO_PLANTYPE_SCAN && plan->plan_un.scan.scan_method == QO_SCANMETHOD_INDEX_GROUPBY_SCAN)
    {
      return true;
    }

  return false;
}

/*
 * qo_check_groupby_skip_descending - checks whether an index plan will
 *	    skip group by if its columns changes their direction.
 *   return:  true or false
 *   plan (in): input index plan to be analyzed
 */
static bool
qo_check_groupby_skip_descending (QO_PLAN * plan, PT_NODE * list)
{
  bool groupby_skip = false;
  QO_ENV *env;
  PT_NODE *tree, *trav, *group_by;

  env = NULL;
  tree = group_by = NULL;

  if (plan == NULL)
    {
      return false;
    }

  if (plan->info)
    {
      env = plan->info->env;
    }

  if (env == NULL)
    {
      return false;
    }

  tree = QO_ENV_PT_TREE (env);

  if (tree == NULL)
    {
      return false;
    }

  if ((tree->info.query.q.select.hint & PT_HINT_NO_IDX_DESC)
      || qo_plan_order_iss_direction (plan) == PT_HINT_INDEX_SS_ASC)
    {
      return false;
    }

  group_by = tree->info.query.q.select.group_by;

  for (trav = list; trav; trav = trav->next)
    {
      /* change PT_ASC to PT_DESC and vice-versa */
      trav->info.sort_spec.asc_or_desc = (PT_MISC_TYPE) (PT_ASC + PT_DESC - trav->info.sort_spec.asc_or_desc);
    }

  /* test again the group by skip */
  groupby_skip = pt_sort_spec_cover_groupby (env->parser, list, group_by, tree);

  /* change back directions */
  for (trav = list; trav; trav = trav->next)
    {
      /* change PT_ASC to PT_DESC and vice-versa */
      trav->info.sort_spec.asc_or_desc = (PT_MISC_TYPE) (PT_ASC + PT_DESC - trav->info.sort_spec.asc_or_desc);
    }

  return groupby_skip;
}

/*
 * qo_plan_compute_iscan_sort_list () -
 *   return: sort_list
 *   root(in):
 *   group_by(in):
 *   is_index_w_prefix(out):
 *
 */
PT_NODE *
qo_plan_compute_iscan_sort_list (QO_PLAN * root, PT_NODE * group_by, bool * is_index_w_prefix,
				 bool for_min_max_optimize)
{
  QO_PLAN *plan;
  QO_ENV *env;
  PARSER_CONTEXT *parser;
  PT_NODE *tree, *sort_list, *sort, *col, *node, *expr;
  QO_NODE_INDEX_ENTRY *ni_entryp;
  QO_INDEX_ENTRY *index_entryp;
  int nterms, equi_nterms, seg_idx, i, j;
  QO_SEGMENT *seg;
  PT_MISC_TYPE asc_or_desc;
  QFILE_TUPLE_VALUE_POSITION pos_descr;
  TP_DOMAIN *key_type, *col_type;
  BITSET *terms;
  BITSET_ITERATOR bi;
  bool is_const_eq_term;
  bool has_key_list, has_key_list_order;
  PT_MISC_TYPE key_list_order;

  sort_list = NULL;		/* init */
  col = NULL;
  *is_index_w_prefix = false;

  /* find sortable plan */
  plan = root;
  while (plan && plan->plan_type != QO_PLANTYPE_SCAN)
    {
      switch (plan->plan_type)
	{
	case QO_PLANTYPE_FOLLOW:
	  plan = plan->plan_un.follow.head;
	  break;

	case QO_PLANTYPE_JOIN:
	  if (plan->plan_un.join.join_method == QO_JOINMETHOD_HASH_JOIN)
	    {
	      /* Streaming hash join may swap, spill, or execute in parallel, so it does not preserve outer order. */
	      plan = NULL;
	    }
	  else
	    {
	      plan = plan->plan_un.join.outer;
	    }
	  break;

	case QO_PLANTYPE_SORT:
	  plan = plan->plan_un.sort.subplan;
	  break;

	default:
	  plan = NULL;
	  break;
	}
    }

  /* check for plan type; the rows of a bitmap heap scan leave in file order */
  if (plan == NULL || plan->plan_type != QO_PLANTYPE_SCAN || plan->plan_un.scan.bitmap_heap)
    {
      goto exit_on_end;		/* nop */
    }
  else if (QO_NODE_INFO (plan->plan_un.scan.node) == NULL)
    {
      /* if there's no class information or the class is not normal class */
      goto exit_on_end;		/* nop */
    }
  else if (QO_NODE_IS_CLASS_HIERARCHY (plan->plan_un.scan.node))
    {
      /* exclude class hierarchy scan */
      goto exit_on_end;		/* nop */
    }

  /* check for index scan plan */
  if (!qo_is_interesting_order_scan (plan) || (env = (plan->info)->env) == NULL
      || (parser = QO_ENV_PARSER (env)) == NULL || (tree = QO_ENV_PT_TREE (env)) == NULL)
    {
      goto exit_on_end;		/* nop */
    }

  /* pointer to QO_NODE_INDEX_ENTRY structure in QO_PLAN */
  ni_entryp = plan->plan_un.scan.index;
  /* pointer to linked list of index node, 'head' field(QO_INDEX_ENTRY strucutre) of QO_NODE_INDEX_ENTRY */
  index_entryp = (ni_entryp)->head;

  nterms = bitset_cardinality (&(plan->plan_un.scan.terms));
  if (nterms > 0)
    {
      equi_nterms = plan->plan_un.scan.index_equi ? nterms : nterms - 1;
    }
  else
    {
      equi_nterms = 0;
    }
  assert (equi_nterms >= 0);

  if (index_entryp->rangelist_seg_idx != -1)
    {
      equi_nterms = MIN (equi_nterms, index_entryp->rangelist_seg_idx);
    }

  /* we must have the first index column appear as the first sort column, so we pretend the number of index_equi
   * columns is zero, to force it to match the sort list and the index columns one-for-one.
   */
  if (qo_is_index_iss_scan (plan))
    {
      equi_nterms = 0;
    }
  assert (equi_nterms >= 0);
  assert (equi_nterms <= index_entryp->nsegs);

  if (equi_nterms >= index_entryp->nsegs)
    {
      /* is all constant col's order node */
      goto exit_on_end;		/* nop */
    }

  /* check if this is an index with prefix */
  *is_index_w_prefix = qo_is_prefix_index (index_entryp);

  asc_or_desc = (SM_IS_CONSTRAINT_REVERSE_INDEX_FAMILY (index_entryp->constraints->type) ? PT_DESC : PT_ASC);

  key_type = index_entryp->key_type;
  if (key_type == NULL)
    {				/* is invalid case */
      assert (false);
      goto exit_on_end;		/* nop */
    }

  if (asc_or_desc == PT_DESC)
    {
      col_type = NULL;		/* nop; do not care asc_or_desc anymore */
    }
  else
    {
      if (TP_DOMAIN_TYPE (key_type) == DB_TYPE_MIDXKEY)
	{
	  assert (QO_ENTRY_MULTI_COL (index_entryp));

	  col_type = key_type->setdomain;
	  assert (col_type != NULL);

	  /* get the first non-equal range key domain */
	  for (j = 0; j < equi_nterms && col_type; j++)
	    {
	      col_type = col_type->next;
	    }
	}
      else
	{
	  col_type = key_type;

	  assert (col_type != NULL);
	  assert (col_type->next == NULL);
	  assert (equi_nterms <= 1);

	  /* get the first non-equal range key domain */
	  if (equi_nterms > 0)
	    {
	      col_type = NULL;	/* give up */
	    }
	}

      assert (col_type != NULL || equi_nterms > 0);
    }

  has_key_list = false;
  for (j = bitset_iterate (&(plan->plan_un.scan.terms), &bi); j != -1; j = bitset_next_member (&bi))
    {
      if (QO_TERM_IS_FLAGED (QO_ENV_TERM (env, j), QO_TERM_MULTI_COLL_PRED)
	  && QO_TERM_IS_FLAGED (QO_ENV_TERM (env, j), QO_TERM_RANGELIST))
	{
	  has_key_list = true;
	  break;
	}
    }
  has_key_list_order = false;
  key_list_order = PT_ASC;

  for (i = equi_nterms; i < index_entryp->nsegs; i++)
    {
      if (index_entryp->ils_prefix_len > 0 && i >= index_entryp->ils_prefix_len)
	{
	  /* sort list should contain only prefix when using loose index scan */
	  break;
	}

      seg_idx = (index_entryp->seg_idxs[i]);
      if (seg_idx == -1)
	{			/* not exist in query */
	  break;		/* give up */
	}

      seg = QO_ENV_SEG (env, seg_idx);
      node = QO_SEG_PT_NODE (seg);
      if (node->node_type == PT_DOT_)
	{
	  /* FIXME :: we do not handle path-expr here */
	  break;		/* give up */
	}


      if (QO_SEG_FUNC_INDEX (seg) == true)
	{
	  asc_or_desc = index_entryp->constraints->func_index_info->fi_domain->is_desc ? PT_DESC : PT_ASC;
	  if (col_type)
	    {
	      col_type = col_type->next;
	    }
	}
      else
	{
	  if (col_type)
	    {
	      asc_or_desc = (col_type->is_desc) ? PT_DESC : PT_ASC;
	      col_type = col_type->next;
	    }

	  /* skip segment of const eq term */
	  terms = &(QO_SEG_INDEX_TERMS (seg));
	  is_const_eq_term = false;
	  for (j = bitset_iterate (terms, &bi); j != -1; j = bitset_next_member (&bi))
	    {
	      /* only a term this scan evaluates fixes the column */
	      if (!BITSET_MEMBER (plan->plan_un.scan.terms, j) && !BITSET_MEMBER (plan->plan_un.scan.kf_terms, j)
		  && !BITSET_MEMBER (plan->sarged_terms, j))
		{
		  continue;
		}

	      expr = QO_TERM_PT_EXPR (QO_ENV_TERM (env, j));
	      if (PT_IS_EXPR_NODE_WITH_OPERATOR (expr, PT_EQ)
		  && (PT_IS_CONST (expr->info.expr.arg1) || PT_IS_CONST (expr->info.expr.arg2)))
		{
		  is_const_eq_term = true;
		}
	    }
	  if (is_const_eq_term)
	    {
	      continue;
	    }
	}

      /* is for order_by skip */

      /* check for constant col's order node */
      pt_to_pos_descr (parser, &pos_descr, node, tree, NULL, for_min_max_optimize);
      if (pos_descr.pos_no > 0)
	{
	  col = tree->info.query.q.select.list;
	  for (j = 1; j < pos_descr.pos_no && col; j++)
	    {
	      col = col->next;
	    }

	  if (col)
	    {
	      col = pt_get_end_path_node (col);
	      if (col && col->node_type == PT_NAME && PT_NAME_INFO_IS_FLAGED (col, PT_NAME_INFO_CONSTANT))
		{
		  continue;	/* skip out constant order */
		}
	    }
	}

      /* is for group_by skip */
      if (group_by != NULL)
	{
	  /* check for constant col's group node */
	  pt_to_pos_descr_groupby (parser, &pos_descr, node, tree);
	  if (pos_descr.pos_no > 0)
	    {
	      assert (group_by == tree->info.query.q.select.group_by);
	      for (col = group_by, j = 1; j < pos_descr.pos_no && col; j++)
		{
		  col = col->next;
		}

	      while (col && col->node_type == PT_SORT_SPEC)
		{
		  col = col->info.sort_spec.expr;
		}

	      if (col)
		{
		  col = pt_get_end_path_node (col);
		  if (col && col->node_type == PT_NAME && PT_NAME_INFO_IS_FLAGED (col, PT_NAME_INFO_CONSTANT))
		    {
		      continue;	/* skip out constant order */
		    }
		}
	    }
	}

      if (pos_descr.pos_no <= 0 || col == NULL)
	{			/* not found i-th key element */
	  break;		/* give up */
	}

      /* the scan reads the key list in the value order of all its columns or its reverse */
      if (has_key_list && BITSET_MEMBER (plan->plan_un.scan.multi_col_range_segs, seg_idx))
	{
	  if (!has_key_list_order)
	    {
	      key_list_order = asc_or_desc;
	      has_key_list_order = true;
	    }
	  else if (asc_or_desc != key_list_order)
	    {
	      break;
	    }
	}

      /* set sort info */
      sort = parser_new_node (parser, PT_SORT_SPEC);
      if (sort == NULL)
	{
	  PT_ERRORm (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_OUT_OF_MEMORY);
	  break;		/* give up */
	}

      sort->info.sort_spec.expr = pt_point (parser, col);
      sort->info.sort_spec.pos_descr = pos_descr;
      sort->info.sort_spec.asc_or_desc = asc_or_desc;

      sort_list = parser_append_node (sort, sort_list);
    }

exit_on_end:

  return sort_list;
}

/*
 * qo_is_interesting_order_scan ()
 *   return: true/false
 *   plan(in):
 */
bool
qo_is_interesting_order_scan (QO_PLAN * plan)
{
  if (qo_is_iscan (plan) || qo_is_iscan_from_groupby (plan) || qo_is_iscan_from_orderby (plan)
      || qo_is_iscan_from_analytic (plan))
    {
      return true;
    }

  return false;
}

/*
 * qo_plan_is_orderby_skip_candidate () - verify if a plan is a candidate for
 *					  orderby skip
 * return : true/false
 * plan (in) : plan to verify
 */
static bool
qo_plan_is_orderby_skip_candidate (QO_PLAN * plan)
{
  PARSER_CONTEXT *parser;
  PT_NODE *order_by, *statement, *entity;
  QO_ENV *env;
  bool is_prefix = false, is_orderby_skip = false;
  bool need_cleanup = false;

  if (plan == NULL || plan->info == NULL)
    {
      assert (false);
      return false;
    }

  env = plan->info->env;

  switch (plan->skip_orderby_opt)
    {
    case QO_PLAN_SKIP_ORDERBY_USE:
    case QO_PLAN_SKIP_ORDERBY_CAN_USE:
      return true;

    case QO_PLAN_SKIP_ORDERBY_CANNOT_USE:
      return false;

    case QO_PLAN_SKIP_ORDERBY_NO:
      /* need check */
      break;

    default:
      /* impossible case */
      assert (false);

      /* need check */
      break;
    }

  parser = QO_ENV_PARSER (env);
  statement = QO_ENV_PT_TREE (env);
  order_by = statement->info.query.order_by;

  /* if we have group by, we do not skip the order by (see qo_top_plan_new ()) */
  if (statement->info.query.q.select.group_by != NULL)
    {
      is_orderby_skip = false;
      goto cleanup;
    }

  if (plan->iscan_sort_list == NULL)
    {
      plan->iscan_sort_list = qo_plan_compute_iscan_sort_list (plan, NULL, &is_prefix, false);
      need_cleanup = true;
    }

  if (plan->iscan_sort_list == NULL || is_prefix)
    {
      is_orderby_skip = false;
      goto cleanup;
    }

  is_orderby_skip = (qo_plan_order_iss_direction (plan) != PT_HINT_INDEX_SS_DESC
		     && pt_sort_spec_cover (plan->iscan_sort_list, order_by));
  if (!is_orderby_skip)
    {
      /* verify descending */
      is_orderby_skip = qo_check_orderby_skip_descending (plan);
    }

  /*
   * In RIGHT OUTER JOIN, all leading tables are used as null-supplying,
   * so skip ORDER BY cannot be applied.
   * In LEFT OUTER JOIN, trailing tables may also be null-supplying,
   * but not always, so skip ORDER BY can be applied.
   * Since trailing tables in LEFT OUTER JOIN usually have join conditions in the ON clause,
   * a general Index Scan plan is more likely than an Index Scan plan for skip ORDER BY.
   * Here, we only check RIGHT OUTER JOIN.
   */
  if (qo_is_iscan_from_orderby (plan))
    {
      entity = QO_NODE_ENTITY_SPEC (plan->plan_un.scan.node)->next;
      for (; entity != NULL; entity = entity->next)
	{
	  if (entity->info.spec.join_type == PT_JOIN_RIGHT_OUTER)
	    {
	      is_orderby_skip = false;
	    }
	}
    }

cleanup:
  if (need_cleanup)
    {
      if (!is_orderby_skip && plan->iscan_sort_list != NULL)
	{
	  parser_free_tree (parser, plan->iscan_sort_list);
	  plan->iscan_sort_list = NULL;
	}
    }

  if (is_orderby_skip)
    {
      plan->skip_orderby_opt = QO_PLAN_SKIP_ORDERBY_CAN_USE;
    }
  else
    {
      plan->skip_orderby_opt = QO_PLAN_SKIP_ORDERBY_CANNOT_USE;
    }

  return is_orderby_skip;
}

/*
 * qo_is_sort_limit () - verify if plan is a SORT-LIMIT plan
 * return : true/false
 * plan (in) :
 */
static bool
qo_is_sort_limit (QO_PLAN * plan)
{
  return (plan != NULL && plan->plan_type == QO_PLANTYPE_SORT && plan->plan_un.sort.sort_type == SORT_LIMIT);
}

/*
 * qo_has_sort_limit_subplan () - verify if a plan has a SORT-LIMIT subplan
 * return : true if plan has SORT-LIMIT subplan, false otherwise
 * plan (in) : plan to verify
 */
bool
qo_has_sort_limit_subplan (QO_PLAN * plan)
{
  if (plan == NULL)
    {
      return false;
    }

  switch (plan->plan_type)
    {
    case QO_PLANTYPE_SCAN:
      return false;

    case QO_PLANTYPE_SORT:
      if (plan->plan_un.sort.sort_type == SORT_LIMIT)
	{
	  return true;
	}
      return qo_has_sort_limit_subplan (plan->plan_un.sort.subplan);

    case QO_PLANTYPE_JOIN:
      return (qo_has_sort_limit_subplan (plan->plan_un.join.outer)
	      || qo_has_sort_limit_subplan (plan->plan_un.join.inner));

    case QO_PLANTYPE_FOLLOW:
    case QO_PLANTYPE_WORST:
      return false;
    }

  return false;
}

/*
 * qo_check_like_recompile_candidate () - check if the plan is a LIKE recompile candidate
 * return : true if the plan is a LIKE recompile candidate, false otherwise
 * parser (in) : parser
 * plan (in) : plan to check
 */
static int
qo_check_like_recompile_candidate (QO_PLAN * plan, void *arg)
{
  BITSET terms_set, temp_segs_set;
  int term_idx, seg_idx;
  BITSET_ITERATOR terms_iter;
  QO_ENV *env;
  QO_TERM *termp;
  PT_NODE *expr;
  QO_SEGMENT *seg;

  bool *result = (bool *) arg;

  env = (plan->info)->env;
  bitset_init (&terms_set, env);

  bitset_assign (&terms_set, &(plan->sarged_terms));
  bitset_union (&terms_set, &(plan->plan_un.scan.terms));
  bitset_union (&terms_set, &(plan->plan_un.scan.kf_terms));

  for (term_idx = bitset_iterate (&terms_set, &terms_iter); term_idx != -1; term_idx = bitset_next_member (&terms_iter))
    {
      termp = QO_ENV_TERM (env, term_idx);
      expr = QO_TERM_PT_EXPR (termp);
      if (expr == NULL)
	{
	  continue;
	}

      bitset_init (&temp_segs_set, env);

      if (expr->info.expr.op != PT_LIKE)
	{
	  continue;
	}

      qo_expr_segs (env, pt_left_part (expr), &temp_segs_set);
      seg_idx = bitset_first_member (&temp_segs_set);
      if (seg_idx == -1)
	{
	  continue;
	}

      seg = QO_ENV_SEG (env, seg_idx);
      if (seg->is_not_null)
	{
	  *result = true;
	  return NO_ERROR;
	}
    }

  return NO_ERROR;
}

int
qo_has_like_recompile_candidate (QO_PLAN * plan, void *arg)
{
  return qo_walk_plan_tree (plan, qo_check_like_recompile_candidate, arg);
}

/*
 * plan dump for query profile
 */

/*
 * qo_plan_scan_print_json ()
 *   return:
 *   plan(in):
 */
static trace_json_t *
qo_plan_scan_print_json (QO_PLAN * plan)
{
  BITSET_ITERATOR bi;
  QO_ENV *env;
  bool natural_desc_index = false;
  trace_json_t *scan, *range, *filter;
  const char *scan_string = "";
  const char *class_name;
  char buf[257] = { '\0', };
  int i;

  scan = trace_json_object ();

  class_name = QO_NODE_NAME (plan->plan_un.scan.node);
  if (class_name == NULL)
    {
      class_name = "unknown";
    }

  trace_json_object_set_new (scan, "table", trace_json_string (class_name));

  switch (plan->plan_un.scan.scan_method)
    {
    case QO_SCANMETHOD_SEQ_SCAN:
      scan_string = "TABLE SCAN";
      break;

    case QO_SCANMETHOD_INDEX_SCAN:
    case QO_SCANMETHOD_INDEX_ORDERBY_SCAN:
    case QO_SCANMETHOD_INDEX_GROUPBY_SCAN:
    case QO_SCANMETHOD_INDEX_SCAN_INSPECT:
    case QO_SCANMETHOD_INDEX_ANALYTIC_SCAN:
      scan_string = "INDEX SCAN";
      trace_json_object_set_new (scan, "index", trace_json_string (plan->plan_un.scan.index->head->constraints->name));

      env = (plan->info)->env;
      range = trace_json_array ();

      for (i = bitset_iterate (&(plan->plan_un.scan.terms), &bi); i != -1; i = bitset_next_member (&bi))
	{
	  trace_json_array_append_new (range, trace_json_string (qo_term_string (QO_ENV_TERM (env, i), buf)));
	}

      trace_json_object_set_new (scan, "key range", range);

      if (bitset_cardinality (&(plan->plan_un.scan.kf_terms)) > 0)
	{
	  filter = trace_json_array ();
	  for (i = bitset_iterate (&(plan->plan_un.scan.kf_terms), &bi); i != -1; i = bitset_next_member (&bi))
	    {
	      trace_json_array_append_new (filter, trace_json_string (qo_term_string (QO_ENV_TERM (env, i), buf)));
	    }

	  trace_json_object_set_new (scan, "key filter", filter);
	}

      if (qo_is_index_covering_scan (plan))
	{
	  trace_json_object_set_new (scan, "covered", trace_json_true ());
	}

      if (plan->plan_un.scan.index && plan->plan_un.scan.index->head->use_descending)
	{
	  trace_json_object_set_new (scan, "desc_index", trace_json_true ());
	  natural_desc_index = true;
	}

      if (!natural_desc_index && (QO_ENV_PT_TREE (plan->info->env)->info.query.q.select.hint & PT_HINT_USE_IDX_DESC))
	{
	  trace_json_object_set_new (scan, "desc_index forced", trace_json_true ());
	}

      if (qo_is_index_iss_scan (plan))
	{
	  trace_json_object_set_new (scan, "iss", trace_json_true ());
	}

      if (qo_is_index_loose_scan (plan))
	{
	  trace_json_object_set_new (scan, "loose", trace_json_true ());
	}

      break;
    }

  return trace_json_pack ("{s:o}", scan_string, scan);
}

/*
 * qo_plan_sort_print_json ()
 *   return:
 *   plan(in):
 */
static trace_json_t *
qo_plan_sort_print_json (QO_PLAN * plan)
{
  trace_json_t *sort, *subplan = NULL;
  const char *type;

  switch (plan->plan_un.sort.sort_type)
    {
    case SORT_TEMP:
      type = "SORT (temp)";
      break;

    case SORT_GROUPBY:
      type = "SORT (group by)";
      break;

    case SORT_ORDERBY:
      type = "SORT (order by)";
      break;

    case SORT_DISTINCT:
      type = "SORT (distinct)";
      break;

    case SORT_LIMIT:
      type = "SORT (limit)";
      break;

    default:
      assert (false);
      type = "";
      break;
    }

  sort = trace_json_object ();

  if (plan->plan_un.sort.subplan)
    {
      subplan = qo_plan_print_json (plan->plan_un.sort.subplan);
      trace_json_object_set_new (sort, type, subplan);
    }
  else
    {
      trace_json_object_set_new (sort, type, trace_json_string (""));
    }

  return sort;
}

/*
 * qo_plan_join_print_json ()
 *   return:
 *   plan(in):
 */
static trace_json_t *
qo_plan_join_print_json (QO_PLAN * plan)
{
  trace_json_t *join, *outer, *inner;
  const char *type, *method = "";
  char buf[32];

  switch (plan->plan_un.join.join_method)
    {
    case QO_JOINMETHOD_NL_JOIN:
    case QO_JOINMETHOD_IDX_JOIN:
      method = "NESTED LOOPS";
      break;

    case QO_JOINMETHOD_MERGE_JOIN:
      method = "MERGE JOIN";
      break;

    case QO_JOINMETHOD_HASH_JOIN:
      method = "HASH JOIN";
      break;

    default:
      method = "UNKNOWN";
      break;
    }

  switch (plan->plan_un.join.join_type)
    {
    case JOIN_INNER:
      {
	PT_JOIN_TYPE semi_anti = qo_plan_semi_anti_join_type (plan->plan_un.join.inner);
	if (semi_anti == PT_JOIN_SEMI)
	  {
	    type = "semi join";
	    break;
	  }
	if (semi_anti == PT_JOIN_ANTI)
	  {
	    type = "anti join";
	    break;
	  }
      }
      if (!bitset_is_empty (&(plan->plan_un.join.join_terms)))
	{
	  type = "inner join";
	}
      else
	{
	  if (plan->plan_un.join.join_method == QO_JOINMETHOD_IDX_JOIN)
	    {
	      type = "inner join";
	    }
	  else
	    {
	      type = "cross join";
	    }
	}
      break;
    case JOIN_LEFT:
      type = "left outer join";
      break;
    case JOIN_RIGHT:
      type = "right outer join";
      break;
    case JOIN_OUTER:		/* not used */
      type = "full outer join";
      break;
    case JOIN_CSELECT:
      type = "cselect";
      break;
    case NO_JOIN:
    default:
      type = "unknown";
      break;
    }

  outer = qo_plan_print_json (plan->plan_un.join.outer);
  inner = qo_plan_print_json (plan->plan_un.join.inner);

  if (outer == NULL || inner == NULL)
    {
      /* A plan type this dump has nothing to say about. The pack stops at the
       * NULL one and never reads the argument behind it, so the operand that
       * did come out is released here: left owned, one node holds the thread's
       * node pool open for good. */
      trace_json_decref (outer);
      trace_json_decref (inner);
      return NULL;
    }

  sprintf (buf, "%s (%s)", method, type);

  join = trace_json_pack ("{s:[o,o]}", buf, outer, inner);

  return join;
}

/*
 * qo_plan_follow_print_json ()
 *   return:
 *   plan(in):
 */
static trace_json_t *
qo_plan_follow_print_json (QO_PLAN * plan)
{
  trace_json_t *head, *follow;
  char buf[257] = { '\0', };

  head = qo_plan_print_json (plan->plan_un.follow.head);

  follow = trace_json_object ();
  trace_json_object_set_new (follow, "edge", trace_json_string (qo_term_string (plan->plan_un.follow.path, buf)));
  trace_json_object_set_new (follow, "head", head);

  return trace_json_pack ("{s:o}", "FOLLOW", follow);
}

/*
 * qo_plan_print_json ()
 *   return:
 *   plan(in):
 */
static trace_json_t *
qo_plan_print_json (QO_PLAN * plan)
{
  trace_json_t *json = NULL;

  switch (plan->plan_type)
    {
    case QO_PLANTYPE_SCAN:
      json = qo_plan_scan_print_json (plan);
      break;

    case QO_PLANTYPE_SORT:
      json = qo_plan_sort_print_json (plan);
      break;

    case QO_PLANTYPE_JOIN:
      json = qo_plan_join_print_json (plan);
      break;

    case QO_PLANTYPE_FOLLOW:
      json = qo_plan_follow_print_json (plan);
      break;

    default:
      break;
    }

  return json;
}

/*
 * qo_top_plan_print_json ()
 *   return:
 *   parser(in):
 *   xasl(in):
 *   select(in):
 *   plan(in):
 */
void
qo_top_plan_print_json (PARSER_CONTEXT * parser, xasl_node * xasl, PT_NODE * select, QO_PLAN * plan)
{
  trace_json_t *json;
  unsigned int save_custom;

  assert (parser != NULL && xasl != NULL && plan != NULL && select != NULL);

  if (parser->num_plan_trace >= MAX_NUM_PLAN_TRACE)
    {
      return;
    }

  json = qo_plan_print_json (plan);
  if (json == NULL)
    {
      /* a plan type this dump has nothing to say about; recording an empty
       * entry would only make every reader of plan_trace guard against it */
      return;
    }

  if (select->info.query.order_by)
    {
      if (xasl && xasl->spec_list && xasl->spec_list->indexptr && xasl->spec_list->indexptr->orderby_skip
	  && qo_plan_skip_orderby (plan))
	{
	  trace_json_object_set_new (json, "skip order by", trace_json_true ());
	}
    }

  if (select->info.query.q.select.group_by)
    {
      if (xasl && xasl->spec_list && xasl->spec_list->indexptr && xasl->spec_list->indexptr->groupby_skip)
	{
	  trace_json_object_set_new (json, "group by nosort", trace_json_true ());
	}
    }

  save_custom = parser->custom_print;
  const unsigned save_source = parser->flag.print_host_var_source;
  parser->custom_print |= PT_CONVERT_RANGE | PT_PRINT_SUPPRESS_DBLINK_PUSHED;
  parser->flag.print_host_var_source = 1;

  trace_json_object_set_new (json, "rewritten query", trace_json_string (parser_print_tree (parser, select)));

  parser->custom_print = save_custom;
  parser->flag.print_host_var_source = save_source;

  parser->plan_trace[parser->num_plan_trace].format = QUERY_TRACE_JSON;
  parser->plan_trace[parser->num_plan_trace].trace.json_plan = json;
  parser->num_plan_trace++;

  return;
}

/*
 * qo_plan_scan_print_text ()
 *   return:
 *   fp(in):
 *   plan(in):
 *   indent(in):
 */
static void
qo_plan_scan_print_text (FILE * fp, QO_PLAN * plan, int indent)
{
  BITSET_ITERATOR bi;
  QO_ENV *env;
  bool natural_desc_index = false;
  const char *class_name;
  char buf[257] = { '\0', };
  int i;

  indent += 2;
  fprintf (fp, "%*c", indent, ' ');

  class_name = QO_NODE_NAME (plan->plan_un.scan.node);
  if (class_name == NULL)
    {
      class_name = "unknown";
    }

  switch (plan->plan_un.scan.scan_method)
    {
    case QO_SCANMETHOD_SEQ_SCAN:
      fprintf (fp, "TABLE SCAN (%s)", class_name);
      break;

    case QO_SCANMETHOD_INDEX_SCAN:
    case QO_SCANMETHOD_INDEX_ORDERBY_SCAN:
    case QO_SCANMETHOD_INDEX_GROUPBY_SCAN:
    case QO_SCANMETHOD_INDEX_SCAN_INSPECT:
    case QO_SCANMETHOD_INDEX_ANALYTIC_SCAN:
      fprintf (fp, "INDEX SCAN (%s.%s)", class_name, plan->plan_un.scan.index->head->constraints->name);

      env = (plan->info)->env;
      fprintf (fp, " (");

      bool first = true;

      for (i = bitset_iterate (&(plan->plan_un.scan.terms), &bi); i != -1; i = bitset_next_member (&bi))
	{
	  fprintf (fp, "key range: %s", qo_term_string (QO_ENV_TERM (env, i), buf));
	  first = false;
	}

      if (bitset_cardinality (&(plan->plan_un.scan.kf_terms)) > 0)
	{
	  for (i = bitset_iterate (&(plan->plan_un.scan.kf_terms), &bi); i != -1; i = bitset_next_member (&bi))
	    {
	      fprintf (fp, "%skey filter: %s", first ? "" : ", ", qo_term_string (QO_ENV_TERM (env, i), buf));
	    }
	  first = false;
	}

      if (qo_is_index_covering_scan (plan))
	{
	  fprintf (fp, "%scovered: true", first ? "" : ", ");
	  first = false;
	}

      if (plan->plan_un.scan.index && plan->plan_un.scan.index->head->use_descending)
	{
	  fprintf (fp, "%sdesc_index: true", first ? "" : ", ");
	  natural_desc_index = true;
	  first = false;
	}

      if (!natural_desc_index && (QO_ENV_PT_TREE (plan->info->env)->info.query.q.select.hint & PT_HINT_USE_IDX_DESC))
	{
	  fprintf (fp, "%sdesc_index forced: true", first ? "" : ", ");
	  first = false;
	}

      if (qo_is_index_iss_scan (plan))
	{
	  fprintf (fp, "%siss: true", first ? "" : ", ");
	  first = false;
	}

      if (qo_is_index_loose_scan (plan))
	{
	  fprintf (fp, "%sloose: true", first ? "" : ", ");
	  first = false;
	}

      fprintf (fp, ")");
      break;
    }

  fprintf (fp, "\n");
}

/*
 * qo_plan_sort_print_text ()
 *   return:
 *   fp(in):
 *   plan(in):
 *   indent(in):
 */
static void
qo_plan_sort_print_text (FILE * fp, QO_PLAN * plan, int indent)
{
  const char *type;

  indent += 2;

  switch (plan->plan_un.sort.sort_type)
    {
    case SORT_TEMP:
      type = "SORT (temp)";
      break;

    case SORT_GROUPBY:
      type = "SORT (group by)";
      break;

    case SORT_ORDERBY:
      type = "SORT (order by)";
      break;

    case SORT_DISTINCT:
      type = "SORT (distinct)";
      break;

    case SORT_LIMIT:
      type = "SORT (limit)";
      break;

    default:
      assert (false);
      type = "";
      break;
    }

  fprintf (fp, "%*c%s\n", indent, ' ', type);

  if (plan->plan_un.sort.subplan)
    {
      qo_plan_print_text (fp, plan->plan_un.sort.subplan, indent);
    }
}

/*
 * qo_plan_join_print_text ()
 *   return:
 *   fp(in):
 *   plan(in):
 *   indent(in):
 */
static void
qo_plan_join_print_text (FILE * fp, QO_PLAN * plan, int indent)
{
  const char *type, *method = "";

  indent += 2;

  switch (plan->plan_un.join.join_method)
    {
    case QO_JOINMETHOD_NL_JOIN:
    case QO_JOINMETHOD_IDX_JOIN:
      method = "NESTED LOOPS";
      break;

    case QO_JOINMETHOD_MERGE_JOIN:
      method = "MERGE JOIN";
      break;

    case QO_JOINMETHOD_HASH_JOIN:
      method = "HASH JOIN";
      break;

    default:
      method = "UNKNOWN";
      break;
    }

  switch (plan->plan_un.join.join_type)
    {
    case JOIN_INNER:
      {
	PT_JOIN_TYPE semi_anti = qo_plan_semi_anti_join_type (plan->plan_un.join.inner);
	if (semi_anti == PT_JOIN_SEMI)
	  {
	    type = "semi join";
	    break;
	  }
	if (semi_anti == PT_JOIN_ANTI)
	  {
	    type = "anti join";
	    break;
	  }
      }
      if (!bitset_is_empty (&(plan->plan_un.join.join_terms)))
	{
	  type = "inner join";
	}
      else
	{
	  if (plan->plan_un.join.join_method == QO_JOINMETHOD_IDX_JOIN)
	    {
	      type = "inner join";
	    }
	  else
	    {
	      type = "cross join";
	    }
	}
      break;
    case JOIN_LEFT:
      type = "left outer join";
      break;
    case JOIN_RIGHT:
      type = "right outer join";
      break;
    case JOIN_OUTER:		/* not used */
      type = "full outer join";
      break;
    case JOIN_CSELECT:
      type = "cselect";
      break;
    case NO_JOIN:
    default:
      type = "unknown";
      break;
    }

  fprintf (fp, "%*c%s (%s)\n", indent, ' ', method, type);
  qo_plan_print_text (fp, plan->plan_un.join.outer, indent);
  qo_plan_print_text (fp, plan->plan_un.join.inner, indent);
}

/*
 * qo_plan_follow_print_text ()
 *   return:
 *   fp(in):
 *   plan(in):
 *   indent(in):
 */
static void
qo_plan_follow_print_text (FILE * fp, QO_PLAN * plan, int indent)
{
  char buf[257] = { '\0', };
  indent += 2;

  fprintf (fp, "%*cFOLLOW (edge: %s)\n", indent, ' ', qo_term_string (plan->plan_un.follow.path, buf));

  qo_plan_print_text (fp, plan->plan_un.follow.head, indent);
}

/*
 * qo_plan_print_text ()
 *   return:
 *   fp(in):
 *   plan(in):
 *   indent(in):
 */
static void
qo_plan_print_text (FILE * fp, QO_PLAN * plan, int indent)
{
  switch (plan->plan_type)
    {
    case QO_PLANTYPE_SCAN:
      qo_plan_scan_print_text (fp, plan, indent);
      break;

    case QO_PLANTYPE_SORT:
      qo_plan_sort_print_text (fp, plan, indent);
      break;

    case QO_PLANTYPE_JOIN:
      qo_plan_join_print_text (fp, plan, indent);
      break;

    case QO_PLANTYPE_FOLLOW:
      qo_plan_follow_print_text (fp, plan, indent);
      break;

    default:
      break;
    }
}

/*
 * qo_top_plan_print_text ()
 *   return:
 *   parser(in):
 *   xasl(in):
 *   select(in):
 *   plan(in):
 */
void
qo_top_plan_print_text (PARSER_CONTEXT * parser, xasl_node * xasl, PT_NODE * select, QO_PLAN * plan)
{
  size_t sizeloc;
  char *ptr, *sql;
  FILE *fp;
  int indent;
  unsigned int save_custom;

  assert (parser != NULL && xasl != NULL && plan != NULL && select != NULL);

  if (parser->num_plan_trace >= MAX_NUM_PLAN_TRACE)
    {
      return;
    }

  fp = port_open_memstream (&ptr, &sizeloc);
  if (fp == NULL)
    {
      return;
    }

  indent = 0;
  qo_plan_print_text (fp, plan, indent);

  indent += 2;

  if (select->info.query.order_by)
    {
      if (xasl && xasl->spec_list && xasl->spec_list->indexptr && xasl->spec_list->indexptr->orderby_skip
	  && qo_plan_skip_orderby (plan))
	{
	  fprintf (fp, "%*cskip order by: true\n", indent, ' ');
	}
    }

  if (select->info.query.q.select.group_by)
    {
      if (xasl && xasl->spec_list && xasl->spec_list->indexptr && xasl->spec_list->indexptr->groupby_skip)
	{
	  fprintf (fp, "%*cgroup by nosort: true\n", indent, ' ');
	}
    }

  save_custom = parser->custom_print;
  const unsigned save_source = parser->flag.print_host_var_source;
  parser->custom_print |= PT_CONVERT_RANGE | PT_PRINT_SUPPRESS_DBLINK_PUSHED;
  parser->flag.print_host_var_source = 1;
  sql = parser_print_tree (parser, select);
  parser->custom_print = save_custom;
  parser->flag.print_host_var_source = save_source;

  if (sql != NULL)
    {
      fprintf (fp, "\n%*crewritten query: %s\n", indent, ' ', sql);
    }

  port_close_memstream (fp, &ptr, &sizeloc);

  if (ptr != NULL)
    {
      parser->plan_trace[parser->num_plan_trace].format = QUERY_TRACE_TEXT;
      parser->plan_trace[parser->num_plan_trace].trace.text_plan = ptr;
      parser->num_plan_trace++;
    }

  return;
}

/*
 * qo_check_next_value () - parser_walk_tree callback looking for a serial NEXT_VALUE
 *   return:
 *   parser(in):
 *   tree(in):
 *   arg(in/out): bool *, set when a NEXT_VALUE is found
 *   continue_walk(in/out):
 */
static PT_NODE *
qo_check_next_value (PARSER_CONTEXT * parser, PT_NODE * tree, void *arg, int *continue_walk)
{
  bool *has_next_value = (bool *) arg;

  *continue_walk = PT_CONTINUE_WALK;

  if (tree != NULL && tree->node_type == PT_EXPR && tree->info.expr.op == PT_NEXT_VALUE)
    {
      *has_next_value = true;
      *continue_walk = PT_STOP_WALK;
    }

  return tree;
}

/*
 * qo_check_method_call_parallel_eligibility () - parser_walk_tree callback looking for a
 *   PT_METHOD_CALL node that may not run inside a parallel hash join worker: a method, a
 *   stored procedure without the PARALLEL_ENABLE declaration, or one whose arguments hold a
 *   serial NEXT_VALUE
 *   return:
 *   parser(in):
 *   tree(in):
 *   arg(in/out): bool *, set when such a node is found
 *   continue_walk(in/out):
 */
PT_NODE *
qo_check_method_call_parallel_eligibility (PARSER_CONTEXT * parser, PT_NODE * tree, void *arg, int *continue_walk)
{
  bool *has_ineligible = (bool *) arg;

  *continue_walk = PT_CONTINUE_WALK;

  if (tree != NULL && tree->node_type == PT_METHOD_CALL)
    {
      const char *name = NULL;

      if (!PT_IS_METHOD (tree) && tree->info.method_call.method_name != NULL)
	{
	  PT_NODE *method_name_node = tree->info.method_call.method_name;

	  if (PT_NAME_RESOLVED (method_name_node))
	    {
	      int custom_print_saved = parser->custom_print;
	      parser->custom_print |= PT_SUPPRESS_QUOTES;
	      parser->custom_print &= ~PT_PRINT_QUOTES;
	      name = parser_print_tree (parser, method_name_node);
	      parser->custom_print = custom_print_saved;
	    }
	  else
	    {
	      name = PT_NAME_ORIGINAL (method_name_node);
	    }
	}

      if (name == NULL || !jsp_is_sp_parallel_eligible (name))
	{
	  *has_ineligible = true;
	  *continue_walk = PT_STOP_WALK;
	}
      else
	{
	  /* CBRD-27561: a worker evaluates the arguments after it registers in the PL session, so
	   * a NEXT_VALUE there opens the serial update's system operation with a registered owner
	   * of rmutex_topop, and log_tdes::lock_topop () lets the other workers re-enter that
	   * mutex instead of waiting. A NEXT_VALUE outside the arguments runs unregistered. */
	  bool has_next_value = false;

	  (void) parser_walk_tree (parser, tree->info.method_call.arg_list, qo_check_next_value, &has_next_value,
				   NULL, NULL);
	  if (has_next_value)
	    {
	      *has_ineligible = true;
	      *continue_walk = PT_STOP_WALK;
	    }
	}
      /* eligible: keep walking, an argument may hold another method call */
    }

  return tree;
}

/*
 * qo_check_hjoin_for_parallel_opt() -
 *   return: One of the following QO_PLAN_PARALLEL_OPT_USE values:
 *           - PLAN_PARALLEL_OPT_USE: Parallel hash join is enabled by hint.
 *           - PLAN_PARALLEL_OPT_NO: Parallel hash join is disabled by hint.
 *           - PLAN_PARALLEL_OPT_CANNOT_USE: Parallel hash join not possible.
 *           - PLAN_PARALLEL_OPT_CAN_USE: Parallel hash join is possible; depends on runtime conditions.
 *   plan(in): Query plan node to check (must be a hash join plan).
 */
QO_PLAN_PARALLEL_OPT_USE
qo_check_hjoin_for_parallel_opt (QO_PLAN * plan)
{
  PARSER_CONTEXT *parser = NULL;
  PT_NODE *tree = NULL, *expr = NULL;

  QO_ENV *env = NULL;
  QO_TERM *term = NULL;
  BITSET_ITERATOR bitset_iter;
  int bitset_index;

  bool has_ineligible_node = false;
  BITSET *term_sets[3];
  int set_index;

  if (plan == NULL || plan->info == NULL || plan->plan_type != QO_PLANTYPE_JOIN
      || plan->plan_un.join.join_method != QO_JOINMETHOD_HASH_JOIN)
    {
      return PLAN_PARALLEL_OPT_CANNOT_USE;
    }

  env = plan->info->env;
  if (env == NULL)
    {
      /* impossible case */
      assert (false);
      return PLAN_PARALLEL_OPT_CANNOT_USE;
    }

  parser = QO_ENV_PARSER (env);
  if (parser == NULL)
    {
      /* impossible case */
      assert (false);
      return PLAN_PARALLEL_OPT_CANNOT_USE;
    }

  tree = QO_ENV_PT_TREE (env);
  if (tree == NULL)
    {
      /* impossible case */
      assert (false);
      return PLAN_PARALLEL_OPT_CANNOT_USE;
    }

  if (!PT_IS_SELECT (tree))	// TODO: check merge, update, delete
    {
      /* impossible case */
      assert (false);
      return PLAN_PARALLEL_OPT_CANNOT_USE;
    }

  if (PT_SELECT_INFO_IS_FLAGED (tree, PT_SELECT_INFO_IS_MERGE_QUERY))
    {
      /* MERGE queries cannot use parallel execution because they use xtran_server_start_topop () to ensure statement
       * atomicity, as each row may require both UPDATE and INSERT operations to be performed atomically.
       *
       * xtran_server_start_topop () internally calls log_sysop_start (). log_sysop_start () uses a transaction-level
       * mutex (rmutex_topop) that does not support concurrent access from multiple worker threads sharing the same
       * transaction.
       */
      return PLAN_PARALLEL_OPT_CANNOT_USE;
    }

  /* during/after join terms become the join predicates the parallel hash join workers evaluate per row, so the terms in
   * both sets must hold only parallel-eligible nodes.
   *
   * The plan's sarged_terms must be checked as well: for an inner join the residual (non-equi) join terms are never
   * classified as during/after join terms but stay in sarged_terms, and qo_init_projection_info () moves any of them
   * whose columns both children project into the hash join proc's after_join_pred, which the workers evaluate.
   *
   * hash_terms are excluded on purpose: a key expression is evaluated by the scan that probes or builds with it, and
   * an SP in it is judged with that scan (the scan-path judge reads the probe keys too).
   */
  term_sets[0] = &plan->plan_un.join.during_join_terms;
  term_sets[1] = &plan->plan_un.join.after_join_terms;
  term_sets[2] = &plan->sarged_terms;

  for (set_index = 0; set_index < 3; set_index++)
    {
      if (bitset_is_empty (term_sets[set_index]))
	{
	  continue;
	}

      for (bitset_index = bitset_iterate (term_sets[set_index], &bitset_iter); bitset_index != -1;
	   bitset_index = bitset_next_member (&bitset_iter))
	{
	  term = QO_ENV_TERM (env, bitset_index);
	  if (term == NULL)
	    {
	      return PLAN_PARALLEL_OPT_CANNOT_USE;
	    }

	  expr = QO_TERM_PT_EXPR (term);
	  if (expr == NULL)
	    {
	      if (set_index == 0)
		{
		  /* keep the historical during_join_terms behavior */
		  return PLAN_PARALLEL_OPT_CANNOT_USE;
		}
	      /* a term without a parse-tree expression cannot contain an ineligible node */
	      continue;
	    }

	  (void) parser_walk_tree (parser, expr, qo_skip_subquery, NULL, qo_check_hjoin_term_expr,
				   &has_ineligible_node);

	  if (has_ineligible_node)
	    {
	      return PLAN_PARALLEL_OPT_CANNOT_USE;
	    }
	}
    }

  if (tree->info.query.q.select.hint & PT_HINT_NO_PARALLEL_HASH_JOIN)
    {
      return PLAN_PARALLEL_OPT_NO;
    }

  if (tree->info.query.q.select.hint & PT_HINT_PARALLEL)
    {
      assert (tree->info.query.q.select.num_parallel_threads >= 0);

      if (tree->info.query.q.select.num_parallel_threads > 1)
	{
	  return PLAN_PARALLEL_OPT_USE;
	}
      else
	{
	  /* hint 0 or 1 disables parallel execution */
	  return PLAN_PARALLEL_OPT_NO;
	}
    }

  return PLAN_PARALLEL_OPT_CAN_USE;
}
