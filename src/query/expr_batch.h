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
 * expr_batch.h - page-at-a-time evaluation of a heap scan's filter and aggregate operands
 *
 * A parallel heap-scan worker that feeds a BUILDVALUE aggregate (no GROUP BY) runs, per
 * row, a long chain: visibility, a decode into DB_VALUEs, the compiled filter leaf by leaf,
 * the compiled operand program step by step, and the accumulator.  This module turns that
 * loop inside out for one page: the rows the page yields are collected first, then every
 * operation runs over all of them in a short typed loop.
 *
 *   page -> rows[], a chunk at a time      (expr_batch_run: the caller collected them)
 *        -> column arrays for the columns the filter and the operands use ("usecols")
 *        -> the filter's terms in order, each over the surviving rows -> sel[]
 *        -> the operand steps in order, each over sel[] -> vector cells
 *        -> the accumulators, one typed loop per aggregate (expr_batch_agg_*)
 *
 * Nothing is interpreted anew here.  The plan (expr_batch_plan_build) reads what the
 * expression compiler resolved once per clone -- which column a filter leaf compares and
 * against which constant, which typed kernel each operand step was given -- through the
 * views expr_compile.h exports, and reproduces those kernels over arrays.  A term or step
 * it cannot reproduce makes the whole plan decline (the caller keeps the row path), and a
 * page on which a vector step would raise an error (an overflow, a comparison the leaf
 * rejects) is handed back as EXPR_BATCH_FALLBACK before anything is accumulated, so the
 * row path re-runs it and raises the error exactly where the interpreter would.
 *
 * The page batch works a page at a time: it pins the page, points the columns the node
 * uses, keeps the filter's survivors as a selection vector over the page's row positions,
 * and runs the evaluation itself over the arrays rather than per pointed row.
 *
 * Visibility is not part of this module: the caller's rows come from
 * heap_page_collect_visible (), which decides it for a whole page as heap_next_1page () does
 * record by record.
 */

#ifndef _EXPR_BATCH_H_
#define _EXPR_BATCH_H_

#include <stdio.h>

#include "dbtype_def.h"
#include "storage_common.h"
#include "query_hash_join.h"
#include "query_sum_accumulator.h"
#include "thread_compat.hpp"

struct heap_cache_attrinfo;
struct tp_domain;
struct heap_page_row;
struct heap_rec_layout;
struct access_spec_node;
struct val_descr;
struct val_list_node;
struct xasl_node;
struct hjoin_rtf_list;
struct hjoin_key_domain;
struct qfile_tuple_value_type_list;
struct valptr_list_node;
namespace cubxasl
{
  struct aggregate_list_node;
  struct aggregate_accumulator;
}
namespace cubquery
{
  struct agg_key_column;
}

/* one row the page yielded (HEAP_PAGE_ROW, heap_file.h): its identity and the record bytes
 * (PEEK, valid while the page is latched) */
typedef struct heap_page_row EXPR_BATCH_ROW;

struct pgbuf_watcher;

/* the rows of one page and, after expr_batch_run (), the ones the filter kept */
typedef struct expr_batch EXPR_BATCH;
struct expr_batch
{
  EXPR_BATCH_ROW *rows;
  int n_rows;
  int cap;			/* rows a chunk holds: EXPR_BATCH_CHUNK_BYTES at the plan's bytes per row */
  int *sel;			/* indexes into rows[] that passed the filter, in row order */
  int n_sel;
  struct heap_rec_layout *layout;	/* per row: its record's layout, found once a chunk (expr_batch_run ()) */
  unsigned char *repr_ix;	/* per row: the index of its record's representation among the plan's */
  INT64 rtf_rows[HJOIN_RTF_MAX_PER_SCAN];	/* per RTF entry in this chunk: rows probed and dropped */
  INT64 rtf_dropped[HJOIN_RTF_MAX_PER_SCAN];
  const struct pgbuf_watcher *page_watcher;	/* the scan cache's watcher that holds the rows' page, or NULL (no
						 * watcher, or the rows point into a copy of the page): a chunk whose
						 * page it let go and fixed again (page_was_unfixed) is handed back
						 * by expr_batch_run () */
};

/* A hash GROUP BY over the scan (a BUILDLIST with GROUP BY, expr_batch_gby in query_executor.c): its aggregates
 * read projection columns -- the tuple the row path writes and reads back -- and its groups are keyed by
 * columns of the scan.  The plan computes each aggregate's column as the projection's compiled program does and
 * casts it into the list column's domain, as the tuple write does (qdata_valptr_column_domain ()). */
typedef struct expr_batch_gby_map EXPR_BATCH_GBY_MAP;
struct expr_batch_gby_map
{
  void *proj_prog;		/* the projection list's compiled program (EXPR_PROG), or NULL */
  int n_aggs;
  const int *agg_root;		/* per aggregate: its column's root in proj_prog, or -1 */
  DB_VALUE *const *agg_slot;	/* per aggregate: else its column's value-list slot; NULL for COUNT (*) */
  struct tp_domain *const *agg_domain;	/* per aggregate: the list column's domain */
  int n_keys;
  DB_VALUE *const *key_slot;	/* per key: the key column's value-list slot */
};

/* A HASHBUILD_PROC over the scan: key domains and MinimalTuple layout for direct vectorized hashing and packing. */
typedef struct expr_batch_hbuild_map EXPR_BATCH_HBUILD_MAP;
struct expr_batch_hbuild_map
{
  int key_cnt;
  const struct hjoin_key_domain *key_domains;	/* [key_cnt] */
  const struct qfile_tuple_value_type_list *type_list;	/* MinimalTuple column layouts */
};

typedef enum expr_batch_hbuild_col_kind
{
  EB_HBC_FIXED_I64 = 0,		/* int64_t data[] + isnull[] -> SHORT/INTEGER/BIGINT/DATE */
  EB_HBC_FIXED_F64,		/* double data[] + isnull[] -> FLOAT/DOUBLE */
  EB_HBC_VAR_PACK		/* NUMERIC / CHAR / VARCHAR: packed via expr_batch_hbuild_pack_col () */
} EXPR_BATCH_HBUILD_COL_KIND;

typedef struct expr_batch_hbuild_col_view EXPR_BATCH_HBUILD_COL_VIEW;
struct expr_batch_hbuild_col_view
{
  EXPR_BATCH_HBUILD_COL_KIND kind;
  DB_TYPE dbtype;
  bool is_scalar;
  const void *data;		/* EB_HBC_FIXED_I64: const int64_t *; EB_HBC_FIXED_F64: const double * */
  const unsigned char *isnull;
};

/* what the plan is built from: the worker's own clone state, settled for this execution */
typedef struct expr_batch_inputs EXPR_BATCH_INPUTS;
struct expr_batch_inputs
{
  struct heap_cache_attrinfo *pred_attr_cache;	/* the filter's attribute cache (may be NULL) */
  struct heap_cache_attrinfo *rest_attr_cache;	/* the rest columns' attribute cache (may be NULL) */
  bool pred_has_regu_list;	/* the filter arms its cache per row (eval_data_filter ()) */
  const struct access_spec_node *spec;	/* the scan's spec: its regu lists map value-list slots to attributes */
  void *scan_pred_compiled;	/* PRED_EXPR.scan_prog when scan_prog_state == 1, else NULL */
  const void *pred_expr;	/* the filter itself (PRED_EXPR): read when it stayed interpreted */
  bool has_filter;		/* the scan has a data filter at all */
    cubxasl::aggregate_list_node * agg_list;	/* the BUILDVALUE list (operand program state settled), or
						 * NULL: a projection, which takes the rows the filter keeps */
  struct val_descr *vd;
  const EXPR_BATCH_GBY_MAP *gby;	/* a hash GROUP BY's mapping (agg_list is its g_agg_list), or NULL */
  const EXPR_BATCH_HBUILD_MAP *hbuild;	/* a HASHBUILD_PROC's direct build mapping (with proj == outptr_list), or NULL */
  /* a projecting block's output list (agg_list NULL, gby NULL), its program settled for this execution
   * (qdata_valptr_prog_settle ()): the plan computes its columns as vectors where it can (expr_batch_proj_row ()) */
  const struct valptr_list_node *proj;
  bool is_peeking;		/* records are peeked, not copied into one buffer */
  bool page_is_copy;		/* the rows point into a copy of the page the scan took (a cached scan,
				 * heap_page_collect_visible ()), not into the page: no latch is held while the chunk is
				 * evaluated */
  /* Multi-stage Blocked Bloom runtime filters pushed onto this driving scan (query_hash_join.h), or NULL.
   * Eligible entries are marked in_batch=true and evaluated as the AND chain's trailing terms. */
  struct hjoin_rtf_list *rtf_list;
  const struct val_list_node *scan_val_list;	/* this scan's own val_list (guards outer TYPE_CONSTANT leaves) */
  const struct xasl_node *xasl;	/* enclosing block (guards per-row counter slots on outer TYPE_CONSTANT leaves) */
};

typedef struct expr_batch_plan EXPR_BATCH_PLAN;

/* expr_batch_run () asks the caller to run the chunk (and the rest of its page) on the row
 * path; no error is set */
#define EXPR_BATCH_FALLBACK (1)

/* The bytes one chunk takes: a page is collected and evaluated in chunks, each accumulated
 * before the next is collected (a fixed-size chunk is filled and handed to the next node;
 * only a blocking node gathers chunks).  The chunk's
 * rows are as many as these bytes hold at the plan's bytes per row -- its row references,
 * selection, vectors and their NULL and scale bytes -- so most plans take a page's rows in one
 * chunk, and the chunk's fixed work (the constants reloaded, the layout prepared, the steps'
 * prologues) runs once a page.  Against 8 KB chunks on a 6M-row table, 32 KB took 0.81 of the
 * time of a scan aggregating seven columns (0.84 with parallel workers), 0.96 of a scan with four
 * filter terms and 0.97 to 1.00 of the rest; 4 KB took 1.24 of the first. */
#define EXPR_BATCH_CHUNK_BYTES (32768)

/* The bytes a string column's scratch may take: for a VARCHAR or CHAR whose values may be stored compressed
 * (OR_MINIMUM_STRING_LENGTH_FOR_COMPRESSION bytes or more), a slot of its widest value per row of the chunk, where
 * the batch decompresses the row's value.  A column whose scratch would be larger at the rows it is sized for at
 * least (EB_STR_SCRATCH_ROWS) is read as before: a CHAR of that width keeps the plan from being built, a compressed
 * VARCHAR value hands its chunk to the row path.  A plan with a scratch holds its chunk to the rows the scratch
 * takes, so a column's scratch grows with the chunk up to this bound.  It is allocated when the scan meets the first
 * compressed value of the column, for the rows of that chunk. */
#define EB_STR_SCRATCH_MAX (1024 * 1024)

extern EXPR_BATCH_PLAN *expr_batch_plan_build (THREAD_ENTRY * thread_p, const EXPR_BATCH_INPUTS * in,
					       const char **why_not);
extern void expr_batch_plan_free (THREAD_ENTRY * thread_p, EXPR_BATCH_PLAN * plan);

/* the batch's arrays for one chunk (EXPR_BATCH_CHUNK_BYTES), carved from the plan's blocks (which own them) */
extern int expr_batch_init (EXPR_BATCH_PLAN * plan, EXPR_BATCH * batch);
extern void expr_batch_final (EXPR_BATCH * batch);

/* decode the use columns, filter, run the operand steps: NO_ERROR, EXPR_BATCH_FALLBACK, or an error */
extern int expr_batch_run (EXPR_BATCH_PLAN * plan, EXPR_BATCH * batch, THREAD_ENTRY * thread_p, struct val_descr *vd);

/* Per aggregate node (node_ord = its position in the list), after a successful run.  The
 * consumer (qdata_evaluate_aggregate_batch ()) seeds an accumulator with the first value the
 * row path would have given it, as a DB_VALUE, and lets the typed loop add the rest. */
extern bool expr_batch_agg_covered (const EXPR_BATCH_PLAN * plan, int node_ord);
/* COUNT: the values that are not NULL (COUNT(*): the selected rows) */
extern int expr_batch_agg_count (const EXPR_BATCH_PLAN * plan, const EXPR_BATCH * batch, int node_ord);
/* the next non-NULL value at or after selection position *pos, packed as the row path's DB_VALUE;
 * *pos advances past it; false when there is none */
extern bool expr_batch_agg_next_value (const EXPR_BATCH_PLAN * plan, const EXPR_BATCH * batch, int node_ord,
				       int *pos, DB_VALUE * out);
/* SUM/AVG: add the values from selection position pos on to an active word accumulator of the
 * vector's type; n_added counts them.  NO_ERROR, or the overflow the row path's add raises. */
extern int expr_batch_agg_sum_rest (const EXPR_BATCH_PLAN * plan, const EXPR_BATCH * batch, int node_ord, int pos,
				    SUM_ACC * sum, INT64 * n_added);
/* MIN/MAX: the page's extreme value and how many values were not NULL (0: out is untouched) */
extern int expr_batch_agg_extremum (const EXPR_BATCH_PLAN * plan, const EXPR_BATCH * batch, int node_ord,
				    bool is_min, DB_VALUE * out);
/* row r's operand value, packed as expr_batch_agg_next_value () packs it; false when it is NULL */
extern bool expr_batch_agg_value_at (const EXPR_BATCH_PLAN * plan, const EXPR_BATCH * batch, int node_ord, int r,
				     DB_VALUE * out);
/* COUNT(*), COUNT, SUM, AVG (function, a FUNC_CODE) over rows[*pos .. n), each into its own group's accumulators (accs[t][cell]), in
 * order.  *pos stops at a SUM/AVG row whose accumulator is not open in the vector's type (the caller seeds it as
 * the row path does and goes on from the next row), or reaches n.  grown[t]: the accumulator's DB_VALUE changed
 * size.  NO_ERROR, or the overflow the row path's add raises. */
extern int expr_batch_agg_scatter (const EXPR_BATCH_PLAN * plan, const EXPR_BATCH * batch, int node_ord,
				   int function, const int *rows, cubxasl::aggregate_accumulator * const *accs,
				   int cell, int n, int *pos, unsigned char *grown);
/* The GROUP BY key of row r of the chunk, equal to the values the row path reads, and its hash
 * (qdata_hash_agg_hkey ()).  A string or a NUMERIC stays in the record; other values that are not in a cell are read.
 * With a compressed string or a NUMERIC (packed), the hash is of the bytes until expr_batch_key_unpack () reads it as
 * a value too.  A key that may hold memory of its own (expr_batch_keys_need_clear ()) is cleared after use.  NO_ERROR,
 * or the error a read raises, which leaves nothing to clear. */
extern int expr_batch_key_load (const EXPR_BATCH_PLAN * plan, const EXPR_BATCH * batch, int r,
				cubquery::agg_key_column * cols, unsigned int *hash, bool * packed);
extern int expr_batch_key_unpack (const EXPR_BATCH_PLAN * plan, cubquery::agg_key_column * cols, unsigned int *hash);
extern void expr_batch_key_clear (const EXPR_BATCH_PLAN * plan, cubquery::agg_key_column * cols);
extern bool expr_batch_keys_need_clear (const EXPR_BATCH_PLAN * plan);

/* the DB type of the node's operand vector (what its values would carry) */
extern DB_TYPE expr_batch_agg_type (const EXPR_BATCH_PLAN * plan, int node_ord);
/* The projection as vectors (EXPR_BATCH_INPUTS.proj): the plan computes the output list's program over the chunk
 * and decodes the plain columns it reads into vectors.  expr_batch_proj_row () packs row r's elements into the
 * values the list's evaluation reads -- a program root's cell, a plain column's value-list slot -- and marks the
 * list's program as holding the row, so the row's tuple is built from them without decoding the record or
 * running the program for the row.  false: the list's program is not the one the plan was built over (the caller
 * reads the row as the row path does).  expr_batch_proj_needs_values (): a column stays on the row path (a
 * string, a function, a subquery), so the row's record is decoded into the value list for it first -- the plain
 * columns' slots are filled by that decode, so the caller packs the program roots only (columns_too false); the
 * caller clears eval_prog_row_external after the row. */
extern bool expr_batch_proj_active (const EXPR_BATCH_PLAN * plan);
extern bool expr_batch_proj_needs_values (const EXPR_BATCH_PLAN * plan);
extern bool expr_batch_proj_row (const EXPR_BATCH_PLAN * plan, int r, struct valptr_list_node *list, bool columns_too);
/* Dedicated HASHBUILD_PROC batch consumer accessors (EXPR_BATCH_INPUTS.hbuild). */
extern bool expr_batch_hbuild_direct (const EXPR_BATCH_PLAN * plan);
extern bool expr_batch_hbuild_all_fixed (const EXPR_BATCH_PLAN * plan);
extern int expr_batch_hbuild_col_count (const EXPR_BATCH_PLAN * plan);
extern void expr_batch_hbuild_col_views (const EXPR_BATCH_PLAN * plan, EXPR_BATCH_HBUILD_COL_VIEW * views,
					 int max_cols);
extern int expr_batch_hbuild_hash_chunk (EXPR_BATCH_PLAN * plan, const EXPR_BATCH * batch, int *kept_rows,
					 UINT32 * kept_h32, int *n_kept_out, int *n_null_out);
extern bool expr_batch_hbuild_pack_col (const EXPR_BATCH_PLAN * plan, const EXPR_BATCH * batch, int col_idx, int r,
					DB_VALUE * out);
/* Row r of the chunk goes to the row path's consumers (its values read into the value list, its tuple built by
 * the row path's programs): the values the filter computed for it and shares with those programs, back into the
 * filter's slots, where the row path's programs read them.  Nothing to do for a plan without shared values. */
extern void expr_batch_row_restore_shared (const EXPR_BATCH_PLAN * plan, int r);

/* ---------------------------------------------------------------------------------------- */
/* Chunks between nodes.  The heap scan produces a page's rows a chunk at a time and pushes
 * each into the first node of a chain; a node consumes the chunk and pushes it on
 * (expr_chunk_push () on its next), or, being a blocking node -- an aggregate, later a hash
 * GROUP BY or a join's build side -- ends the chain and keeps what it needs.  A chunk's rows
 * are peeked, valid only until the producer moves on, so a node that keeps anything of them
 * copies it (a blocking node gathers what the chunks bring into blocks of its own).
 *
 * consume returns NO_ERROR, an error, or EXPR_BATCH_FALLBACK: the chunk goes to the row path.
 * Only the blocking node at the end changes state, and only after every node before it took
 * the chunk, so a FALLBACK from any node leaves nothing of the chunk anywhere. */
typedef struct expr_chunk_node EXPR_CHUNK_NODE;
typedef int (*EXPR_CHUNK_CONSUME) (THREAD_ENTRY * thread_p, EXPR_CHUNK_NODE * node, EXPR_BATCH_PLAN * plan,
				   EXPR_BATCH * batch);
struct expr_chunk_node
{
  const char *name;
  EXPR_CHUNK_CONSUME consume;
  EXPR_CHUNK_NODE *next;
  void *state;			/* the node's own */
  INT64 chunks;			/* trace: chunks taken, rows in */
  INT64 rows;
};

extern void expr_chunk_node_init (EXPR_CHUNK_NODE * node, const char *name, EXPR_CHUNK_CONSUME consume, void *state,
				  EXPR_CHUNK_NODE * next);
extern int expr_chunk_push (THREAD_ENTRY * thread_p, EXPR_CHUNK_NODE * node, EXPR_BATCH_PLAN * plan,
			    EXPR_BATCH * batch);
/* the evaluation node: the filter, then the operand steps over the rows it kept (expr_batch_run ());
 * its state is the execution's struct val_descr; an empty selection ends the chunk here */
extern int expr_chunk_eval_consume (THREAD_ENTRY * thread_p, EXPR_CHUNK_NODE * node, EXPR_BATCH_PLAN * plan,
				    EXPR_BATCH * batch);

/* The representations the plan decodes (their ids, *n of them; NULL and 0 when no attribute cache reads the rows): a
 * page's visible record of another one ends the chunk before it (heap_page_collect_visible ()).  The first is the
 * one the plan was built from (the attribute caches' last); the scan adds the ones it meets with
 * expr_batch_plan_learn_repr (): NO_ERROR when the plan decodes that representation (its columns and keys sit in it
 * with the same type and domain) and the representation cache holds it until the plan is freed, ER_FAILED when not
 * (no error set); the row path takes a page from a record of a representation it cannot learn.  So reading a
 * collected row never fetches a representation, whose class record fix may let the rows' page go (CBRD-29127). */
extern const REPR_ID *expr_batch_plan_repids (const EXPR_BATCH_PLAN * plan, int *n);
extern int expr_batch_plan_learn_repr (THREAD_ENTRY * thread_p, EXPR_BATCH_PLAN * plan, REPR_ID repid);

/* trace: pages taken and pages handed back to the row path -- a declined chunk, or off_page: a record whose visible
 * version the page does not hold (EXPR_BATCH_WHY_OFF_PAGE).  Counting the pages, the plan gives up on the scan
 * when the row path keeps taking them for the plan's own declines: expr_batch_plan_gave_up () is true from then on,
 * and the scan's remaining pages go to the row path without a batch try. */
#define EXPR_BATCH_WHY_OFF_PAGE "visible version off the page"
extern void expr_batch_plan_note_page (EXPR_BATCH_PLAN * plan, bool fallback, bool off_page);
extern bool expr_batch_plan_gave_up (const EXPR_BATCH_PLAN * plan);
/* why the last chunk went to the row path, or NULL */
extern const char *expr_batch_fallback_why (const EXPR_BATCH_PLAN * plan);
extern void expr_batch_dump (FILE * fp, const EXPR_BATCH_PLAN * plan, const char *why_not, int indent);
/* the plan's shape for the trace's plan section (SCAN_BATCH_SHAPE, scan_manager.h) */
extern void expr_batch_plan_shape (const EXPR_BATCH_PLAN * plan, struct scan_batch_shape *shape);

/* A plan kept between two opens of the same scan (SCAN_BATCH_KEEP, scan_manager.h).  reset: the chunk's per-scan
 * state (its lines stay); reset_scan: the plan's per-scan state -- the trace's page counts, the give-up, the last
 * fallback cause -- while what it learned of the class and built from the clone stays; rebind: the runtime filter
 * of the open that reuses the plan (the filter is the execution's), false when the plan's shape does not take it
 * (built with a filter term and there is none now, or the other way round, or the key compares otherwise): the
 * caller builds anew then. */
extern void expr_batch_reset (EXPR_BATCH * batch);
extern void expr_batch_plan_reset_scan (EXPR_BATCH_PLAN * plan);
extern void expr_batch_plan_reset_consts (EXPR_BATCH_PLAN * plan);
extern bool expr_batch_plan_rebind_rtfs (EXPR_BATCH_PLAN * plan, struct hjoin_rtf_list *rtf_list);
extern void expr_batch_plan_rtf_off_mask (EXPR_BATCH_PLAN * plan, unsigned int disabled_mask);

#endif /* _EXPR_BATCH_H_ */
