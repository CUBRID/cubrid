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
* histogram_cl.hpp - Histogram class declaration
*/

#ifndef _HISTOGRAM_CL_HPP_
#define _HISTOGRAM_CL_HPP_

#include <cstdio>
#include <cstdint>
#include <string>
#include "dbtype_def.h"
#include "statistics.h"
#include "thread_compat.hpp"
#include "bind_variant.h"

// Forward declaration for PT_NODE
struct parser_node;
typedef struct parser_node PT_NODE;
struct parser_context;
typedef struct parser_context PARSER_CONTEXT;
typedef struct hist_stats HIST_STATS;
typedef struct db_value DB_VALUE;


/* histogram key kind */
namespace hist
{

  enum class histogram_key_kind
  {
    invalid,
    i64,
    dbl,
    str,
    u64
  };

  struct histogram_key
  {
    histogram_key_kind kind = histogram_key_kind::invalid;
    std::int64_t i64 = 0;
    double dbl = 0.0;
    std::string str;
    std::uint64_t u64 = 0;
  };

}				// namespace hist

/* Collected-but-not-yet-stored per-column histogram blobs. Lets the caller defer the _db_histogram
 * catalog write until after UPDATE STATISTICS succeeds, so a failed statistics update never leaves
 * new histograms beside stale class statistics. Ownership is the caller's; free with
 * histogram_collect_clear (). */
typedef struct histogram_collect
{
  int count;
  char **names;			/* attribute names */
  char **blobs;			/* histogram blobs (NULL entry = no blob for that column) */
  int *lens;			/* blob lengths (same unit passed to store_one_histogram) */
  double *null_freqs;		/* exact null frequency per column */
} HISTOGRAM_COLLECT;
#define HISTOGRAM_COLLECT_INITIALIZER { 0, NULL, NULL, NULL, NULL }

/* histogram analysis functions */
int analyze_classes (THREAD_ENTRY *thread_p, const char *tbl_name, const char *attr_name, int max_number_of_buckets,
		     bool with_fullscan, MOP classop);
/* server-side full-scan + reservoir sampling histogram collection (replaces the query-based path) */
int analyze_classes_by_reservoir (THREAD_ENTRY *thread_p, const char *tbl_name, const char *attr_name,
				  int max_number_of_buckets, int with_fullscan, MOP classop);
/* single-scan variant: build histograms for all histogrammable columns of the class in one heap scan.
 * Also surfaces the per-column NDV + exact row count derived from the same scan (out_ndv_info /
 * out_total_rows, may be NULL) so the caller can feed them to UPDATE STATISTICS and skip its NDV scan.
 * If out_collect is non-NULL the per-column blobs are NOT written to the catalog; they are handed to
 * the caller (transfer of ownership) so it can store them only after UPDATE STATISTICS succeeds --
 * store with store_collected_histograms () and release with histogram_collect_clear (). When
 * out_collect is NULL the blobs are stored immediately (legacy behavior).
 * out_pages_seen / out_pages_kept (may be NULL) report the scan's realized page coverage:
 * kept == seen means the collection was a full scan, kept < seen means page sampling ran. */
int analyze_classes_multi_by_reservoir (THREAD_ENTRY *thread_p, const char *tbl_name, int max_number_of_buckets,
					int with_fullscan, int random_seed, MOP classop, CLASS_ATTR_NDV *out_ndv_info,
					INT64 *out_total_rows, HISTOGRAM_COLLECT *out_collect,
					INT64 *out_pages_seen = NULL, INT64 *out_pages_kept = NULL);
/* structural (value-independent): true if the statement has a (column op ?) predicate the
 * bind-sensitive planner could price. Used at plan generation to flag a plan built with
 * unbound host-variable markers so the first execution replans under the real values. */
bool histogram_stmt_has_hv_predicate (PARSER_CONTEXT *parser, PT_NODE *statement);
/* true if HAVING compares an aggregate the planner prices with a value against a host variable (CBRD-27811) */
bool histogram_stmt_has_having_hv_predicate (PARSER_CONTEXT *parser, PT_NODE *statement);
/* CBRD-28656: true if a histogram prices one of the statement's (column op ?) predicates: the first execution of
 * a plan made without values replans it. Reads no value. Checks the statistics of the predicates' classes against
 * the server as a fingerprint does; false with histogram_bind_check_aborted () when a check ended the transaction */
bool histogram_stmt_has_histogram_hv_predicate (PARSER_CONTEXT *parser, PT_NODE *statement);

/*===========================================================================*/
/* bind-value plans (per-predicate fingerprint)
 *
 * The fingerprint of one set of bind values: the rows each histogram-priceable host-variable
 * predicate is expected to scan (its selectivity times the rows its histogram was built from),
 * in tree order. Two fingerprints are as far apart as the predicate that moved most, either
 * way. The unit is the predicate, not the FROM node: what a node produces decides the join
 * order, but which predicate the node is scanned by -- the index choice -- is decided predicate
 * by predicate, and combining a node's predicates into one number hides exactly the change
 * that flips it (two predicates moving opposite ways leave the product untouched while the
 * optimizer swaps the index; measured at 10.7 s against 8.6 ms). A range term (IN-list,
 * BETWEEN) is still one predicate: the optimizer prices it as one number too.
 *
 * Two users of the fingerprint:
 *   - plan variants (bind_variant.h): SELECT statements picked by target selection, while
 *     plan_cache_bind_variants > 0. A query keeps several plans, chosen by fingerprint
 *     with BIND_WATCH_BAND; it learns up to that many distinct plans, shared by its clients.
 *   - the hint (BIND_SENSITIVE / plan_cache_bind_sensitivity): SELECT, UPDATE and DELETE, every
 *     execution, no limit, with the narrower BIND_WATCH_HINT_BAND -- the user said the
 *     statement is value-sensitive. The statement replans in place.
 */

/* "alias.column op" for the log; longer labels are truncated */
#define BIND_WATCH_NAME_LEN 32

/* the last pricing of each predicate slot of a statement: an execution re-prices only the
 * predicates whose values changed since (bind_term_key), and reads each column's row count once.
 * Probing a histogram is not free -- a string column's equality compares against every
 * most-common value under the collation -- and most executions change only some of the values. */
struct bind_term_memo
{
  UINT64 key[BIND_WATCH_MAX_TERMS];	/* what the slot was priced under; 0 = nothing */
  double rows[BIND_WATCH_MAX_TERMS];
  PT_NODE *name[BIND_WATCH_MAX_TERMS];	/* the column node total_rows was read for */
  DB_VALUE *histogram[BIND_WATCH_MAX_TERMS];	/* ... and the histogram it carried */
  double total_rows[BIND_WATCH_MAX_TERMS];
  UINT64 refresh_generation;	/* the statistics checks of this client the statement's histogram copies are up to
				 * date with (bind_refresh_histograms ()); 0 = none yet */

  /* the predicates the fingerprint prices and the specs of their columns, in tree order: an execution takes them
   * from here instead of walking the statement, while the tree has not changed (bind_term_vector ()) */
  UINT64 tree_changes;		/* parser_tree_change_count () they were found at; 0 = none kept */
  int n_term_nodes;
  int n_spec_nodes;
  PT_NODE *term_node[BIND_WATCH_MAX_TERMS];
  PT_NODE *spec_node[BIND_WATCH_MAX_TERMS];

  /* the sums over every bucket and MCV of the histogram copies on the statement's columns, each computed once
   * (histogram_init_reader_from_lhs ()); a copy made after new statistics takes the oldest slot */
  int next_sum;
  DB_VALUE *sum_histogram[BIND_WATCH_MAX_TERMS];
  INT64 sum_nonmcv_distinct[BIND_WATCH_MAX_TERMS];
  double sum_mcv_freq[BIND_WATCH_MAX_TERMS];
};
typedef struct bind_term_memo BIND_TERM_MEMO;

struct bind_watch_state
{
  /* the fingerprint of the plan the statement holds (the hint compares against it) */
  int terms;			/* recorded predicates; -1 = nothing recorded yet */
  int replans;			/* replans the hint has caused (observability) */
  UINT64 value_hash;		/* hash of the packed values the last check ran on; 0 = none yet */
  INT64 value_hash_ms;		/* when that check ran (steady clock, milliseconds) */
  double rows[BIND_WATCH_MAX_TERMS];	/* rows each predicate was expected to scan */
  char name[BIND_WATCH_MAX_TERMS][BIND_WATCH_NAME_LEN];

  /* plan variants: the query's base entry, and its directory as last seen from the server */
  bool base_known;
  SHA1Hash base_sha1;
  CACHE_TIME base_time;
  int state;			/* BIND_VARIANT_STATE */
  int cur_variant;		/* the variant the statement's XASL_ID belongs to; -1 = the base entry */
  bool variant_missed;		/* the variant was not in the cache and had to be compiled again */
  int polls;			/* times the query was found done learning with a compile still in flight */
  int checks;			/* sets of new values fingerprinted while learning (BIND_VARIANT_SETTLE_CHECKS) */
  int plans;			/* distinct plans of the query, as last heard from the server */
  int n_records;
  BIND_VARIANT_RECORD records[BIND_VARIANT_MAX_COMPILES];
  /* the XASL_ID each variant was last prepared to, so moving between variants needs no prepare
   * round trip; a stale one fails the execution with ER_QPROC_INVALID_XASLNODE, whose retry
   * chooses again from the query's base entry (db_bind_variant_restart) */
  bool id_known[BIND_VARIANT_MAX_COMPILES];
  XASL_ID variant_id[BIND_VARIANT_MAX_COMPILES];
  /* the LIMIT marks of that plan's XASL header (limit_opt_flags of the statement), which the statement takes again
   * when it moves to the variant without a prepare: the LIMIT check of an execution reads them */
  int variant_limit_flags[BIND_VARIANT_MAX_COMPILES];
  /* the hash-text key of each variant of the generation, built once: a statement that moves
   * between variants on every execution would otherwise add a key to the parser arena each time */
  const char *variant_key[BIND_VARIANT_MAX_COMPILES];
  bool dir_from_prepare;	/* the directory came with the prepare, and no execution has chosen from it yet */
  BIND_TERM_MEMO memo;
};
typedef struct bind_watch_state BIND_WATCH_STATE;

/* a plan variant suits a fingerprint when every predicate is within this factor of the one the
 * variant was planned under. The phase-1 measurement on JOB (CBRD-27490) found no plan change
 * for a move between 2x and 5x, and every band from 2x to 10x lost the same 742 s of 2,392 s at
 * stake to statements whose estimate moved 1.79x across a cost tie (19d: 505 s on the stale plan
 * against 11 s); 1.5x recovered 99% of it. */
#define BIND_WATCH_BAND 1.5
/* the hint's band: the user asked for sensitivity, so nearly any real move replans -- but not
 * the 1% steps a range bound takes inside one histogram bucket, which the old hash fingerprint
 * recompiled on (17 recompiles for 17 nearby bounds, none of which changed the plan) */
#define BIND_WATCH_HINT_BAND 1.1
/* a predicate expected to scan fewer rows than this on both sides is not compared: 1 row
 * becoming 3 moves no plan. Applied at comparison time, never at recording time -- 10 rows
 * today can be 200,000 on the next value, and that move must be seen. */
#define BIND_WATCH_ROW_FLOOR 1000.0

/* target selection for plan variants: a histogram-priceable host-variable predicate on a
 * column that has most-common values without that predicate pinning its node through a unique
 * key. In a statement over one real class (counted over the whole statement, subqueries
 * included) the predicate must also be able to move the plan: its rows can reach
 * BIND_WATCH_ROW_FLOOR, and an index gives the planner a choice (CBRD-29324). No condition
 * looks at the values, so every compile of the statement under the same statistics gives the
 * same answer; a compile after the statistics changed may not, and the statement takes the
 * answer of the plan it was prepared to last. Judged even when the session has the feature
 * off: the answer travels with the shared cached plan. */
bool histogram_bind_watch_candidate (PARSER_CONTEXT *parser, PT_NODE *statement);

/* the bind-value state of a statement that has none yet, in the memory of parser; NULL when out of memory */
BIND_WATCH_STATE *histogram_bind_watch_state_alloc (PARSER_CONTEXT *parser);

/* the fingerprint of the statement under the values currently bound in parser.
 * return     : false when nothing in the statement can be priced by a histogram
 * names (out): "alias.column op" label of each predicate, for the log (may be NULL)
 * memo (in/out): the statement's last pricing per predicate, updated (may be NULL) */
bool histogram_bind_fingerprint (PARSER_CONTEXT *parser, PT_NODE *statement, BIND_FINGERPRINT *fp,
				 char (*names)[BIND_WATCH_NAME_LEN], BIND_TERM_MEMO *memo);

/* "label then->now, ..." for the log: every predicate of now against ref */
void histogram_bind_describe (char *buf, size_t size, const BIND_FINGERPRINT *now,
			      char (*names)[BIND_WATCH_NAME_LEN], const BIND_FINGERPRINT *ref);

/* the hint's check under the values currently bound in parser.
 * return            : true when some predicate's expected scan is out of band (caller replans);
 *                     ws is then updated to the current values
 * ws (in/out)       : the statement's watch state
 * band (in)         : BIND_WATCH_HINT_BAND (BIND_WATCH_BAND for the first peek)
 * out_usable (out)  : false when nothing in the statement can be priced by a histogram, which
 *                     cannot change while this plan lives */
bool histogram_bind_watch_check (PARSER_CONTEXT *parser, PT_NODE *statement, BIND_WATCH_STATE *ws, double band,
				 bool *out_usable);

/* hash of the user host-variable values themselves, so a check can be skipped when the
 * execution re-binds the same values. 0 when there are none. */
UINT64 histogram_bind_value_hash (PARSER_CONTEXT *parser);

/* are these the values of the statement's last check, and is that check recent enough to stand? Records the
 * values and the time when not. */
bool histogram_bind_same_values (BIND_WATCH_STATE *ws, UINT64 value_hash);

/* did the last histogram_bind_fingerprint () or histogram_bind_watch_check () of this thread stop because a
 * statistics check ended the transaction (a deadlock victim, the server down)? Its false then is not "nothing
 * here is priced": the error is left set and the statement must fail with it. */
bool histogram_bind_check_aborted (void);

/* store all collected per-column histograms into the catalog; returns the first error, if any. */
int store_collected_histograms (MOP classop, HISTOGRAM_COLLECT *hc, bool with_fullscan);
/* free everything owned by a HISTOGRAM_COLLECT and reset it. */
void histogram_collect_clear (HISTOGRAM_COLLECT *hc);

/* histogram selectivity evaluation functions */
void histogram_get_equal_selectivity (PT_NODE *lhs, DB_VALUE *rhs_db_value, double *selectivity,
				      bool *success);
/* the sum of the equality estimates of n constants against one column, the histogram opened once */
void histogram_get_equal_selectivity_sum (PT_NODE *lhs, DB_VALUE **values, int n, double *sum, bool *success);
void histogram_get_comp_selectivity (PT_NODE *lhs, DB_VALUE *rhs_db_value, bool is_ge, bool include_equal,
				     double *selectivity,
				     bool *success);
void histogram_get_join_selectivity (PT_NODE *lhs, PT_NODE *rhs, double *selectivity, bool *success);
void histogram_get_like_selectivity (PT_NODE *lhs, DB_VALUE *rhs_db_value, double *selectivity, bool *success);
void histogram_get_rlike_selectivity (PT_NODE *lhs, DB_VALUE *rhs_db_value, bool case_sensitive,
				      double fallback_sel, double *selectivity, bool *success);
/* distinct value count of the column the node resolves to (MCV entries + non-MCV distinct) */
void histogram_get_column_ndv (PT_NODE *attr, double *ndv, bool *success);
/* fraction of the groups of GROUP BY attr that hold min_rows rows or more, the value counts scaled by scale */
void histogram_get_group_size_selectivity (PT_NODE *attr, double min_rows, double scale, double *selectivity,
    bool *success);
/* the row count the column's histogram was built from, for callers that combine two probes and
 * need the same one-row floor the single probes apply. Returns false when the column has no
 * usable histogram. */
bool histogram_get_total_rows (PT_NODE *lhs, double *total_rows);
bool histogram_get_stale_upper_selectivity (PT_NODE *lhs, DB_VALUE *lo, DB_VALUE *hi, bool hi_unbounded,
    bool (*live_extent) (void *arg, double *current_rows, DB_VALUE *max_value), void *arg,
    double *selectivity);
/* histogram utility functions */
int db_get_histogram (MOP classop, const char *attr_name, DB_OBJECT **histogram_obj);
int db_get_histogram_for_optimizer (MOP classop, const char *attr_name, DB_OBJECT **histogram_obj);
bool is_histogrammable_type (DB_TYPE type);
/* stats_get_histogram () sets *histogram only when it succeeds. On a failure it leaves *histogram alone, since the
 * failure may have aborted the transaction (ER_IS_ABORTED_DUE_TO_DEADLOCK ()), and the abort frees the class
 * structure that usually holds *histogram: the caller must then neither touch that class structure nor clear the
 * error (CBRD-28653) */
int stats_get_histogram (MOP classop, HIST_STATS **histogram);
int stats_free_histogram_and_init (HIST_STATS *histogram);
int dump_histogram (MOP classop, const char *attr_name, DB_TYPE attr_type, bool detailed, int error, FILE *f);
int histogram_info_dump (const char *class_name, const char *attr_name, FILE *fpp);

#endif // _HISTOGRAM_CL_HPP_
