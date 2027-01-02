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
 * expr_batch.c - page-at-a-time evaluation of a heap scan's filter and aggregate operands
 *
 * See expr_batch.h for the shape of the whole thing.  Inside:
 *
 *   - a COLUMN is one attribute the page decodes ("usecol"): where it sits in a record of
 *     the plan's representation (HEAP_RAW_LOCATOR) and the vector it fills;
 *   - a VECTOR is one value per row of the page -- a column, a step's result slot, or a
 *     scalar broadcast (a literal, a host variable, a prologue-computed constant) -- in one
 *     of four element types: int64 (every integer type and DATE), double (FLOAT, DOUBLE),
 *     and a NUMERIC as its signed coefficient -- int64 for a column of at most 18 digits,
 *     int128 otherwise -- whose scale is the vector's (a column's, a scalar's) or, for a
 *     step's result, one byte per element (a product with a zero operand has scale 0, as in
 *     the word domain, NUMERIC_AGG_EXPR_VAL in numeric_opfunc.h); a NULL byte per element;
 *   - a STEP is one operation over the selection: a typed add/sub/mul, a widening, or a
 *     NULL-mask push/pop that reproduces a lazy right-hand side;
 *   - a KID is one term of the filter's AND chain: either a RAW leaf, "column op constant"
 *     over a vector, a ROW term the compiled filter evaluates per surviving row, or -- last,
 *     when the scan carries one -- a hash join's RUNTIME FILTER looked up on the key column
 *     (expr_batch_inputs.rtf: the lookup is the caller's, the plan only reads the column).
 *
 * Each row's layout (where its fixed area, offset table and bound bits are) is found once,
 * when the chunk starts.  A column is then either POINTED or decoded:
 *   - pointed: its consumers read it straight from the record when they need a value -- a
 *     fixed-area column that only raw leaves read (a byte swap per comparison), or a NUMERIC
 *     with one consumer (a leaf or an arithmetic step): nothing is written for it;
 *   - decoded: into its vector, when something first reads it, over the rows still selected
 *     at that point -- a raw leaf's column just before the leaf runs, the operands' columns
 *     after the filter.  The selection only shrinks, so a column decoded for a leaf covers
 *     every row the operands later read.
 *
 * Every typed loop mirrors one row kernel and declines (EXPR_BATCH_FALLBACK) where that
 * kernel would raise an error, so the row path re-runs the page and raises it.
 */

#ident "$Id$"

#include "config.h"

#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <string.h>

#include "expr_batch.h"

#include "compressor.hpp"
#include "db_function.hpp"
#include "dbtype.h"
#include "error_manager.h"
#include "expr_compile.h"
#include "fetch.h"
#include "heap_file.h"
#include "memory_alloc.h"
#include "memory_private_allocator.hpp"
#include "memory_hash.h"
#include "numeric_opfunc.h"
#include "object_primitive.h"
#include "object_representation.h"
#include "qfile_tuple_layout.h"
#include "query_hash_join.h"
#include "query_opfunc.h"
#include "query_sum_accumulator.h"
#include "language_support.h"
#include "regu_var.hpp"
#include "set_object.h"
#include "string_opfunc.h"
#include "system_parameter.h"
#include "xasl.h"
#include "xasl_aggregate.hpp"
#include "xasl_predicate.hpp"

// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

/* element types of a vector */
enum eb_etype
{
  EB_I64 = 0,			/* SHORT, INTEGER, BIGINT, DATE */
  EB_F64,			/* FLOAT, DOUBLE */
  EB_NUM,			/* NUMERIC: an int128 coefficient */
  EB_N64,			/* NUMERIC column of at most 18 digits: an int64 coefficient */
  EB_STR			/* VARCHAR, CHAR: pointed only, read from the record by string leaves and MIN/MAX */
};

#define EB_IS_NUM(etype) ((etype) == EB_NUM || (etype) == EB_N64)
#define EB_N64_MAX_PRECISION (18)

enum eb_vec_kind
{
  EB_VK_COL = 0,		/* a decoded column */
  EB_VK_SLOT,			/* a step's result */
  EB_VK_SCALAR,			/* one value for every row: read from a DB_VALUE when the page starts */
  EB_VK_PTR,			/* a column its consumers read from the record (no data, no NULL bytes) */
  EB_VK_SHARED			/* a value the filter computes per row for other programs (EB_SHARE): read from its slot
				 * after the filter term that writes it, written back for a row the row path takes */
};

/* how a scalar's DB_VALUE is converted into its element type */
enum eb_scalar_conv
{
  EB_SC_EXACT = 0,		/* the DB_VALUE's type must be the vector's dbtype (a program kernel's operand) */
  EB_SC_NUMERIC_FROM_DBV,	/* numeric_agg_expr_from_dbv () (a fused tree's NUMERIC leaf) */
  EB_SC_SLOT			/* a value-list slot typed by the value the build saw: one of another type at the load
				 * sends the chunk to the row path */
};

enum eb_op
{
  EB_OP_ADD = 0,
  EB_OP_SUB,
  EB_OP_MUL,
  EB_OP_MOD,			/* integers only; a zero divisor gives the dividend (db_mod_dbval ()) */
  EB_OP_INT2NUM,		/* int64 -> NUMERIC word, scale 0 (an integer wrapped for a NUMERIC operator) */
  EB_OP_I2F,			/* int64 -> double (an integer widened for a DOUBLE tree) */
  EB_OP_MASK_PUSH,		/* rows whose in1 is NULL leave the mask until the matching pop */
  EB_OP_MASK_POP,
  EB_OP_NUM_CAST		/* NUMERIC into a (precision, scale) domain: a scale raised exactly, else the row path */
};

#define EB_MASK_DEPTH (8)

/* kid_leaf: runtime filter slot s is encoded as EB_KID_RTF_BASE - s (i.e. -2, -3, ...) */
#define EB_KID_RTF_BASE (-2)

/* the type group of a fused operand tree (eb_fused_tree ()) */
enum eb_group
{
  EB_GROUP_INT = 1,
  EB_GROUP_DOUBLE,
  EB_GROUP_NUMERIC
};

typedef enum eb_rtf_key_mode
{
  EB_RTF_KEY_INT64 = 0,		/* EB_I64 -> SMALLINT, INTEGER, BIGINT or DATE */
  EB_RTF_KEY_NUM,		/* EB_N64 / EB_NUM -> NUMERIC (value hash, independent of precision/scale) */
  EB_RTF_KEY_DOUBLE,		/* EB_F64 -> FLOAT or DOUBLE, EB_I64 -> DOUBLE (canon -0.0/NaN) */
  EB_RTF_KEY_STR,		/* EB_STR -> CHAR / VARCHAR same codeset, target_collation */
  EB_RTF_KEY_OUTER_VAL,		/* invariant outer-stage DB_VALUE hashed once per batch */
  EB_RTF_KEY_EXPR		/* an expression evaluated per row over the columns in EB_RTF_SLOT.args */
} EB_RTF_KEY_MODE;

typedef struct eb_rtf_key EB_RTF_KEY;
struct eb_rtf_key
{
  int vec;
  int col;
  EB_RTF_KEY_MODE mode;
  int target_collation;
  const DB_VALUE *outer_val;
  const HJOIN_KEY_DOMAIN *outer_kd;	/* EB_RTF_KEY_OUTER_VAL, EB_RTF_KEY_EXPR */
  REGU_VARIABLE *regu;		/* EB_RTF_KEY_EXPR */
};

#define EB_RTF_MAX_ARGS (16)

/* a column the slot's expression keys read */
typedef struct eb_rtf_arg EB_RTF_ARG;
struct eb_rtf_arg
{
  int vec;
  int col;
  DB_VALUE *slot;		/* the value-list slot the expression reads it from */
  bool per_row;			/* an EB_RTF_KEY_EXPR key reads it: its slot is written for each row */
};

typedef struct eb_rtf_slot EB_RTF_SLOT;
struct eb_rtf_slot
{
  const HJOIN_RUNTIME_FILTER *rtf;
  int entry_idx;		/* index in HJOIN_RTF_LIST::entries[] */
  int key_cnt;
  HJOIN_RTF_ENTRY *entry;	/* its active: the row path and the chunks' counts turn the filter off */
  EB_RTF_KEY keys[HJOIN_RTF_MAX_KEYS];
  EB_RTF_ARG args[EB_RTF_MAX_ARGS];
  int n_args;
  int step_from;		/* plan->steps [step_from, step_to) compute its integer expression keys */
  int step_to;
};

typedef struct eb_hbuild_col EB_HBUILD_COL;
struct eb_hbuild_col
{
  int vec;
  int col;			/* plan->cols index for EB_STR, else -1 */
  EXPR_BATCH_HBUILD_COL_KIND kind;
  DB_TYPE dbtype;
};

/* The per-page loops read only these four words per vector; what a vector is made of
 * (its column, its scalar's source, a NUMERIC column's domain) sits in EB_VEC_SRC, read
 * when the plan is built, when a page starts and when a value is packed. */
typedef struct eb_vec EB_VEC;
struct eb_vec
{
  void *data;			/* the plan's cap elements, or 1 for a scalar */
  unsigned char *isnull;	/* the plan's cap bytes, or 1 for a scalar */
  short *scales;		/* NUMERIC step result: the scale of each element, negative for NUMERIC (p, -s); else NULL */
  unsigned char *precs;		/* NUMERIC shared value: the precision of each element's DB_VALUE, EB_PREC_FLOAT
				 * set for a floating one (its precision the header's); else NULL */
  short scale;			/* NUMERIC column or scalar: the scale of every element */
  short col;			/* EB_VK_COL / EB_VK_PTR: the column (plan->cols) */
  unsigned char kind;		/* eb_vec_kind */
  unsigned char etype;		/* eb_etype */
  unsigned char dbtype;		/* DB_TYPE: the type a value of this vector would carry */
};

typedef struct eb_vec_src EB_VEC_SRC;
struct eb_vec_src
{
  const DB_VALUE *value;	/* EB_VK_SCALAR: the DB_VALUE, or ... */
  DB_VALUE *const *cell;	/* ... the program cell holding its address (read after the prologues ran) */
  int precision;		/* column/cast domain precision (NUMERIC precision or CHAR/VARCHAR length) */
  short scale;			/* NUMERIC column/cast domain scale */
  unsigned char conv;		/* eb_scalar_conv */
  unsigned char packed_domain;	/* a NUMERIC cast into (precision, scale): packed as that domain, as a column is */
};

/* where one column or key sits in a record of one representation (EB_REPR): the fixed area at
 * location, or the variable area through the offset table at location */
typedef struct eb_loc EB_LOC;
struct eb_loc
{
  int location;			/* fixed: byte offset in the fixed area; variable: offset-table index */
  int position;			/* fixed: bound-bit index */
  int size;			/* a key in the fixed area: its bytes */
};

/* One representation the plan decodes: its constants and where each use column and key sits in
 * its records.  Entry 0 is the one the plan was built from (the attribute caches' last); the
 * others were learned from records the scan met (expr_batch_plan_learn_repr ()), each with every
 * column and key present in the same type, width and domain, so a cell reads the same whichever
 * representation its record carries. */
typedef struct eb_repr EB_REPR;
struct eb_repr
{
  REPR_ID repid;
  int n_variable;		/* representation constants heap_rec_layout_init_repr_hdr () takes */
  int fixed_length;
  EB_LOC *cols;			/* the plan's columns, in their order */
  EB_LOC *keys;			/* the plan's keys, in their order */
  /* a learned representation, held in the representation cache until the plan is freed (NULL for entry 0, the
   * attribute caches' last).  The class's cache entry keeps every representation it read while the attribute caches'
   * last_classrepr fixes it; the hold matters when that one got no entry (the cache was full as the scan started), so
   * that the entry is not given to another class between reads and reading a collected row never fetches */
  OR_CLASSREP *rep;
  int idx_incache;
};

#define EB_MAX_REPRS (8)

/* where a chunk's compressed values of one string column are decompressed: a slot of the column's widest value per row.
 * The slots are allocated when the first compressed value is met (eb_str_scratch_slots ()), as most scans meet none. */
typedef struct eb_str_scratch EB_STR_SCRATCH;
struct eb_str_scratch
{
  EXPR_BATCH_PLAN *plan;	/* its arena holds the slots */
  char *slots;			/* n_slots slots of EB_COL.max_bytes bytes; NULL until a compressed value is met */
  int n_slots;
  int n_rows;			/* rows of the chunk */
  unsigned char *set;		/* per row of the chunk: 1 once its slot holds the row's value */
};

/* one use column: its type and domain, the same in every representation the plan decodes (where
 * it sits in a record is the representation's, EB_REPR) */
typedef struct eb_col EB_COL;
struct eb_col
{
  ATTR_ID attrid;
  int vec;
  unsigned char type;		/* DB_TYPE on disk */
  unsigned char is_fixed;
  unsigned char decoded;	/* this page: decoded already, for the rows selected at that point */
  short scale;			/* NUMERIC: the stored scale must be the domain's */
  int collation;		/* VARCHAR, CHAR: the domain's collation and codeset */
  int codeset;
  int max_bytes;		/* VARCHAR, CHAR whose values may be stored in the long format (eb_cell_str ()): the bytes its
				 * widest value takes (the precision at the codeset's widest character), one slot of its
				 * scratch; 0 for a column the batch reads in the short format only */
  EB_STR_SCRATCH *scratch;	/* the chunk's decompressed values; NULL when max_bytes is 0 (expr_batch_init ()) */
  unsigned char agg_read;	/* a MIN/MAX operand: its cells read before the consumer runs (eb_load_agg_strs ()) */
  const char **agg_str;		/* per row of the chunk: its value, NULL for NULL */
  int *agg_len;
};

/* a GROUP BY key column: its type and domain (where its bytes sit in a record is the representation's, EB_REPR) */
typedef struct eb_key EB_KEY;
struct eb_key
{
  ATTR_ID attrid;
  int size;			/* fixed: bytes */
  unsigned char is_fixed;
  unsigned char type;		/* DB_TYPE on disk */
  int precision;		/* the domain's */
  int scale;
  int collation;
  int codeset;
};

typedef struct eb_step EB_STEP;
struct eb_step
{
  int in1;
  int in2;
  int out;
  unsigned char op;		/* eb_op */
  unsigned char etype;
  unsigned char result_type;	/* DB_TYPE; EB_I64 arithmetic: the result must fit it (the kernel's or the node's) */
};

/* an integer IN list this long or longer is searched by bisection (eb_load_in_list ()): below it the row's walk
 * over the list costs less than the search */
#define EB_IN_SORTED_MIN 16
/* the most values an IN leaf holds; an OR of equalities is collected up to as many (expr_pred_eq_list ()) */
#define EB_IN_LIST_MAX 1024
#if EXPR_EQ_LIST_MAX > EB_IN_LIST_MAX
#error "an equality list longer than an IN leaf holds"
#endif

/* a raw filter term "column op constant"; the constant's source is in EB_LEAF_SRC */
typedef struct eb_leaf EB_LEAF;
struct eb_leaf
{
  int vec;			/* the column, always on the left here */
  int col;			/* its index in the plan's columns */
  int vec2;			/* another column on the right instead of the constant ("a < b"), or -1 */
  int col2;
  /* EB_STR: "=", "<>" or an order ("<", "<=", ">", ">=") against the constant (rel_op), or [NOT] LIKE a pattern */
  unsigned char like;
  unsigned char negate;
  const char *k_str;		/* the constant's bytes for the current page */
  int k_len;
  unsigned char ti;		/* the comparison ignores trailing spaces (eb_str_ti ()) */
  unsigned char eq_kind;	/* "=", "<>", IN: the equality kernel for the column's collation (eb_str_eq_kind ()) */
  QSTR_LIKE_MATCH_FN like_fn;	/* a LIKE: the matcher for the column's codeset and collation (qstr_like_match_resolve ()) */
  /* "IN (list)": the list's values (their DB_VALUEs, fixed for the execution), loaded a page at a time */
  int k_n;
  const DB_VALUE **k_list;
  int64_t *k_i64;
  int64_t *k_sorted;		/* an integer list of EB_IN_SORTED_MIN values or more: its values, sorted, without NULLs */
  int k_sorted_n;		/* their count, 0 when the row loop walks k_i64 */
  const char **k_strs;
  int *k_lens;
  unsigned char k_has_null;
  /* "SUBSTRING (column, start, length) IN (list)": the two constants, and their values this page */
  const DB_VALUE *sub_start_v;
  const DB_VALUE *sub_len_v;
  int sub_start;
  int sub_len;
  bool sub_substr;		/* the function is SUBSTR (misc_operand), not SUBSTRING */
  bool sub_empty_is_null;	/* an empty result is NULL (SUBSTR, or oracle_style_empty_string), not the empty string */
  /* an OR of AND chains of leaves: or_n disjuncts, or_len[d] leaves each, their indexes in or_leaf (vec is -1) */
  int or_n;
  const int *or_len;
  const int *or_leaf;
  unsigned char etype;
  unsigned char rel_op;		/* REL_OP, with the column on the left */
  unsigned char k_type;		/* DB_TYPE the constant must carry (EB_NUM: expr_numeric_cmp_const_ok ()) */
  unsigned char k_null;		/* the constant is NULL this page: every row is UNKNOWN */
  /* EB_NUM: the constant brought to the column's scale, which may change the operator
   * ("n < 2.345" over scale 2 is "n <= 234") or settle it for every row ("n = 2.345") */
  unsigned char k_op;
  unsigned char k_all;		/* EB_NUM, or an EB_STR order against the maximum string: 0, or the result of every
				 * non-NULL row (EB_ALL_FALSE / EB_ALL_TRUE) */
  union
  {
    int64_t i;
    double d;
    __int128 n;			/* EB_NUM: the signed coefficient at the column's scale */
  } k;				/* the constant for the current page */
};

#define EB_ALL_FALSE (1)
#define EB_ALL_TRUE (2)

typedef struct eb_leaf_src EB_LEAF_SRC;
struct eb_leaf_src
{
  const DB_VALUE *value;	/* a value the leaf holds, or ... */
  DB_VALUE *const *cell;	/* ... a program cell (read after the filter's prologues ran) */
  int step_start, step_end;	/* CBRD-28249: 0 and 0, or the filter's steps [step_start, step_end) compute the cell: the
				 * row loop runs them once per execution, and eb_load_leaf_constants () runs them first */
  bool runs_per_row;		/* CBRD-29195: the steps failed for this scan, so its filter term runs per row
				 * (eb_kid_leaf ()) */
  bool is_outer_const;		/* true when value points into an outer val_list slot (correlated/join outer) */
};

typedef struct eb_agg EB_AGG;
struct eb_agg
{
  int vec;			/* the operand vector; -1 for COUNT(*) or a node the batch does not touch */
  unsigned char func;		/* FUNC_CODE */
  unsigned char covered;
};

/* A value the filter computes that other programs of the scan read from its slot (the filter's share registry,
 * expr_scan_pred_share_info ()).  A node a filter term computes per row has a vector: eb_filter () reads the slot
 * into it right after that term accepted the row, a program of the chunk reads the vector where its cell is wired
 * to the slot, and expr_batch_row_restore_shared () writes the row's element back into the slot for a row the row
 * path takes.  A node the prologues compute, or eb_load_leaf_constants () for a leaf's constant, holds one value for
 * the execution: its scalar is made when a program asks for it. */
typedef struct eb_share EB_SHARE;
struct eb_share
{
  DB_VALUE *slot;		/* the filter's result slot */
  int vec;			/* its vector (EB_VK_SHARED), or its scalar, or -1 until a program asks */
  int kid;			/* the filter term whose per-row evaluation writes the slot, or -1 for a prologue node */
  unsigned char in_prologue;	/* one value for the execution, there before the chunk's rows */
};

/* one output column of a projecting block (EXPR_BATCH_INPUTS.proj): the vector that computes it and the DB_VALUE
 * the list's evaluation reads it from (a program root's cell, a plain column's value-list slot); vec -1 for a
 * column the row path evaluates, target NULL for a root whose cell already holds the execution's constant */
typedef struct eb_proj EB_PROJ;
struct eb_proj
{
  DB_VALUE *target;
  int vec;
  unsigned char is_root;	/* a program root (else a plain column, whose slot the record decode fills too) */
};

/* a value-list slot the scan fetches a column into (the TYPE_CONSTANT operands of the aggregates) */
typedef struct eb_slot_map EB_SLOT_MAP;
struct eb_slot_map
{
  const DB_VALUE *slot;
  ATTR_ID attrid;
  HEAP_CACHE_ATTRINFO *attr_cache;
};

/* The per-chunk areas (the chunk's rows: the vectors, their NULL bytes, the UNKNOWN
 * marks, the masks, the rows and the selection) are 64-byte lines bumped out of the plan's
 * arena, carved once when the scan opens and reused by every chunk.  The arena is the engine's
 * obstack heap (db_create_ostk_heap (), memory_alloc.c): EB_BLOCK_BYTES chunks, a larger request
 * gets a chunk of its own, everything returned at destroy (expr_batch_plan_free ()).  It aligns
 * to MAX_ALIGNMENT only, so a line is over-allocated by EB_LINE - 1 and aligned here. */
#define EB_LINE (64)
#define EB_BLOCK_BYTES (4096)

struct expr_batch_plan
{
  int cap;			/* rows a chunk holds (expr_batch_init ()) */
  HL_HEAPID arena;		/* the lines (eb_arena_alloc ()), 0 until the first */
  int n_masks;			/* the NULL-mask depth the steps reach */
  REPR_ID repid;		/* build time: the representation the attribute caches describe (reprs[0] once built) */
  int n_variable;
  int fixed_length;
  bool repid_set;
  OID class_oid;		/* the class scanned (the attribute caches'), whose representations are learned */
  /* the representations the plan decodes (reprs[0] the one it was built from) and, parallel to
   * them, their ids for the page collector; a representation the plan cannot decode is remembered
   * in rejected[] so it is not fetched again */
  EB_REPR reprs[EB_MAX_REPRS];
  REPR_ID repids[EB_MAX_REPRS];
  int n_reprs;
  REPR_ID rejected[EB_MAX_REPRS];
  int n_rejected;

  EB_COL *cols;
  int n_cols;
  EB_VEC *vecs;
  EB_VEC_SRC *vsrc;		/* parallel to vecs */
  int n_vecs;
  EB_STEP *steps;
  int n_steps;
  EB_LEAF *leaves;
  EB_LEAF_SRC *lsrc;		/* parallel to leaves */
  int n_leaves;
  int *kid_leaf;		/* per filter term, in order: its leaf, -1 for a term the compiled filter runs per row, or
				 * EB_KID_RTF for the runtime filter's lookup */
  int n_kids;
  EB_AGG *aggs;
  int n_aggs;
  EB_KEY *keys;			/* a hash GROUP BY's key columns */
  int n_keys;
  EB_SHARE *shared;		/* the filter's shared values (the share registry, in its order) */
  int n_shared;
  int n_shared_rows;		/* of them, the ones a term computes per row (they have a vector) */
  int n_shared_used;		/* the shared values a program of the chunk reads */
  EB_PROJ *proj;		/* a projecting block's output columns, hidden ones left out */
  int n_proj;
  int n_proj_vec;		/* of them, the ones a vector computes */
  int n_proj_rows;		/* and the ones the row path evaluates */
  const void *proj_prog;	/* the output list's program the plan computes (EXPR_PROG), or NULL */
  const char *proj_why_not;	/* why the output list's program stays on the row path, or NULL */
  EB_RTF_KEY *hbuild_keys;	/* dedicated HASHBUILD_PROC direct key hashers [n_hbuild_keys] */
  int n_hbuild_keys;
  EB_HBUILD_COL *hbuild_cols;	/* dedicated HASHBUILD_PROC direct output columns [n_hbuild_cols] */
  int n_hbuild_cols;
  bool hbuild_direct;		/* true when all keys & cols can be hashed/packed directly from vectors */
  bool hbuild_all_fixed;	/* true when every hbuild_col is EB_HBC_FIXED_I64 or EB_HBC_FIXED_F64 */

  void *filter;			/* the compiled scan filter (EXPR_PRED) */
  EXPR_PROG *prog;		/* the aggregate operand program, when one is active */
  /* Multi-stage Blocked Bloom runtime filters evaluated as trailing AND terms. */
  EB_RTF_SLOT rtfs[HJOIN_RTF_MAX_PER_SCAN];
  int n_rtfs;
  int n_rtf_steps;		/* the first steps are the runtime filters' keys, run with the filter, ... */
  int n_rtf_vecs;		/* ... and their scalars are among the first vectors */
  HEAP_CACHE_ATTRINFO *pred_attr_cache;	/* armed per surviving row for the per-row terms */
  bool arm_pred_cache;

  /* per-page work areas */
  unsigned char *unk;		/* a term returned UNKNOWN for the row (not TRUE, but later terms still run) */
  int *or_sel;			/* an OR leaf's work areas: its selection, each row's result so far, the rows' UNKNOWN */
  unsigned char *or_res;
  unsigned char *or_unk;
  unsigned char *mask[EB_MASK_DEPTH];
  int mask_depth;

  /* trace */
  int n_raw_kids;
  int n_row_kids;
  INT64 pages;
  INT64 pages_fallback;
  INT64 pages_off_page;		/* of pages_fallback: at a record whose visible version is not on the page */
  const char *fallback_why;	/* the last chunk's cause for the row path */
  bool gave_up;			/* the rest of the scan goes to the row path (expr_batch_plan_note_page ()) */
  /* the leaves' constants (eb_load_leaf_constants ()) are the scan's: loaded at its first chunk, the cause kept when
   * they sent it to the row path */
  bool consts_loaded;
  const char *consts_why;
};

/* the batch gives up on a scan once this many pages are in and the row path took more than half of them */
#define EB_GIVE_UP_MIN_PAGES (32)

/* the build: a few growable arrays, an address map for the program's wired cells, and the
 * vector each program cell was given */
typedef struct eb_build EB_BUILD;
struct eb_build
{
  THREAD_ENTRY *thread_p;
  EXPR_BATCH_PLAN *plan;
  const EXPR_BATCH_INPUTS *in;
  const char *why_not;
  EB_SLOT_MAP *slots;
  int n_slots;
  int cap_slots;
  int cap_cols;			/* capacities of the plan's growable arrays, build time only */
  int cap_vecs;
  int cap_steps;
  int cap_leaves;
  EB_LOC *col_loc;		/* parallel to the plan's cols, build time only: the locators that become reprs[0].cols */
  int *cell_vec;		/* program cell -> vector, or -1 */
  int n_cell_vec;
  bool *step_needed;		/* the program steps to translate (NULL: all) */
  bool allow_str;		/* a VARCHAR or CHAR column may be placed (a string leaf, a hash build or a MIN/MAX asks) */
  int pending_pop[EB_MASK_DEPTH];	/* step index at which a pushed mask pops */
  int n_pending;
};

static int eb_elem_size (int etype);
struct expr_raw_leaf_info;
static int eb_add_str_leaf (EB_BUILD * b, const EXPR_RAW_LEAF_INFO * info, int *out);
static int eb_add_in_leaf (EB_BUILD * b, const EXPR_RAW_LEAF_INFO * info, const DB_VALUE * const *values,
			   int n_values, int *out);
static inline int eb_leaf_side (const EXPR_BATCH_PLAN * plan, const EXPR_BATCH * batch, int vec, int col, int r,
				int64_t * i, double *d);
static int eb_grow (THREAD_ENTRY * thread_p, void **arr, int *cap, int n, size_t elem);
static int eb_new_vec (EB_BUILD * b, int kind, int etype, DB_TYPE dbtype);
static int eb_new_col_vec (EB_BUILD * b, HEAP_CACHE_ATTRINFO * attr_cache, ATTR_ID attrid);
static int eb_col_of_vec (const EXPR_BATCH_PLAN * plan, int vec);
static int eb_new_scalar_vec (EB_BUILD * b, int etype, DB_TYPE dbtype, const DB_VALUE * value,
			      DB_VALUE * const *cell, int conv);
static int eb_emit (EB_BUILD * b, int op, int in1, int in2, int etype, DB_TYPE result_type, int *out_vec);
static bool eb_etype_of (DB_TYPE type, int *etype);
static int eb_build_slot_map (EB_BUILD * b);
static bool eb_slot_lookup (const EB_BUILD * b, const DB_VALUE * slot, ATTR_ID * attrid,
			    HEAP_CACHE_ATTRINFO ** attr_cache);
static int eb_build_filter (EB_BUILD * b);
static int eb_build_rtf_leaf (EB_BUILD * b);
static int eb_build_shared (EB_BUILD * b);
static int eb_build_proj (EB_BUILD * b);
static EB_SHARE *eb_share_find (EB_BUILD * b, const DB_VALUE * slot);
static int eb_share_snapshot (EXPR_BATCH_PLAN * plan, int kid, int r, DB_LOGICAL ev);
static int eb_build_aggs (THREAD_ENTRY * thread_p, EB_BUILD * b);
static int eb_build_program (EB_BUILD * b);
static bool *eb_program_needed (const EXPR_PROG * prog, const int *roots, int n_roots);
static int eb_build_gby (EB_BUILD * b);
static int eb_program_cell_vec (EB_BUILD * b, int cell);
static int eb_fused_tree (EB_BUILD * b, const REGU_VARIABLE * regu, int group, int *out_vec);
static int eb_fused_leaf (EB_BUILD * b, const REGU_VARIABLE * regu, int group, bool wrapped, int *out_vec);
static int eb_decline (EB_BUILD * b, const char *why);

static void *eb_arena_alloc (EXPR_BATCH_PLAN * plan, size_t bytes);
static int eb_fallback (EXPR_BATCH_PLAN * plan, const char *why);
static int eb_load_scalars (EXPR_BATCH_PLAN * plan, int from, int to);
static int eb_load_leaf_constants (EXPR_BATCH_PLAN * plan, THREAD_ENTRY * thread_p, struct val_descr *vd);
static int eb_extract (EXPR_BATCH_PLAN * plan, const EXPR_BATCH * batch, const int *rows, int n, int only_col);
static int eb_num_leaf_constant (EB_LEAF * leaf, const DB_VALUE * k, int col_scale);
static int eb_filter (EXPR_BATCH_PLAN * plan, EXPR_BATCH * batch, THREAD_ENTRY * thread_p, struct val_descr *vd);
static int eb_layout_rows (EXPR_BATCH_PLAN * plan, EXPR_BATCH * batch);
static void eb_choose_pointed (EXPR_BATCH_PLAN * plan);
static int eb_run_steps (EXPR_BATCH_PLAN * plan, const EXPR_BATCH * batch, int from, int to);
static void eb_pack_dbv (const EXPR_BATCH_PLAN * plan, const EB_VEC * vec, int r, DB_VALUE * out);

/* a shared NUMERIC element read from a floating NUMERIC (domain precision DB_DEFAULT_NUMERIC_PRECISION, its own
 * precision and scale in the value's header -- what a node of the floating NUMERIC domain computes): the element's
 * precs keeps the header's precision with this mark, so the element packs back into the same value */
#define EB_PREC_FLOAT (0x80)

/* ---------------------------------------------------------------------------------------- */
/* element access: a scalar has one element at index 0 */

#define EB_IDX(vec, r) (((vec)->kind == EB_VK_SCALAR) ? 0 : (r))
#define EB_I64_AT(vec, r) (((int64_t *) (vec)->data)[EB_IDX (vec, r)])
#define EB_F64_AT(vec, r) (((double *) (vec)->data)[EB_IDX (vec, r)])
#define EB_NULL_AT(vec, r) ((vec)->isnull[EB_IDX (vec, r)])

/* a NUMERIC element as the word domain sees it */
static inline void
eb_num_get (const EB_VEC * vec, int r, NUMERIC_AGG_EXPR_VAL * out)
{
  int i = EB_IDX (vec, r);
  __int128 c = (vec->etype == EB_N64) ? (__int128) ((const int64_t *) vec->data)[i] : ((const __int128 *) vec->data)[i];

  out->coefficient = (uint128_t) ((c < 0) ? -c : c);
  out->scale = (vec->scales != NULL) ? vec->scales[i] : vec->scale;
  out->is_negative = (c < 0);
}

/* a word-domain value into an int128 element; false when its magnitude needs the 128th bit */
static inline bool
eb_num_put (EB_VEC * vec, int r, const NUMERIC_AGG_EXPR_VAL * val)
{
  int i = EB_IDX (vec, r);

  if (val->coefficient >> 127)
    {
      return false;
    }
  ((__int128 *) vec->data)[i] = val->is_negative ? -(__int128) val->coefficient : (__int128) val->coefficient;
  if (vec->scales != NULL)
    {
      vec->scales[i] = (short) val->scale;
    }
  else
    {
      vec->scale = (short) val->scale;
    }
  return true;
}

/* a NUMERIC element as a signed coefficient and its scale: eb_num_get () without splitting the sign off */
static inline __int128
eb_num_signed (const EB_VEC * vec, int i, int *scale)
{
  *scale = (vec->scales != NULL) ? vec->scales[i] : vec->scale;
  return (vec->etype == EB_N64) ? (__int128) ((const int64_t *) vec->data)[i] : ((const __int128 *) vec->data)[i];
}

/* a NUMERIC key element's hash as mht_valhash64 () gives its value: the magnitude of 38 digits fits 128 bits (top 0) */
static inline UINT64
eb_num_hash (const EB_VEC * vec, int i)
{
  int scale = 0;
  __int128 c = eb_num_signed (vec, i, &scale);
  uint128_t mag = (c < 0) ? (uint128_t) (-c) : (uint128_t) c;

  assert (scale >= DB_MIN_NUMERIC_SCALE && scale <= DB_MAX_NUMERIC_SCALE);
  return mht_hash_numeric (0, (uint64_t) (mag >> 64), (uint64_t) mag, scale, c < 0);
}

/* the signed coefficient eb_num_put () refuses (its magnitude needs the 128th bit) */
#define EB_I128_MIN ((__int128) ((uint128_t) 1 << 127))

/* 10^e as a signed coefficient, or 0 past 10^38 (NUMERIC_POW10_U128_MAX) */
static inline __int128
eb_pow10_i128 (int e)
{
  if (e > NUMERIC_POW10_U128_MAX)
    {
      return 0;
    }
  return (e <= 0) ? 1 : (__int128) numeric_pow10_u128.value[e];
}

/* numeric_agg_expr_mul () and then eb_num_put () on signed coefficients, into *z at scale *zs: false where either
 * refuses, and the chunk goes to the row path.  A zero operand gives the operator's (1 digit, scale 0) zero. */
static inline bool
eb_num_mul_signed (__int128 x, int xs, __int128 y, int ys, __int128 * z, int *zs)
{
  if (x == 0 || y == 0)
    {
      *z = 0;
      *zs = 0;
      return true;
    }
  *zs = xs + ys;
  if (*zs > DB_MAX_NUMERIC_SCALE || *zs < DB_MIN_NUMERIC_SCALE || __builtin_mul_overflow (x, y, z))
    {
      return false;
    }
  return *z != EB_I128_MIN;
}

/* numeric_agg_expr_add () and then eb_num_put () on signed coefficients (y already negated for a subtraction), into *z
 * at the wider scale *zs, the narrower operand raised by 10^*pow10_exp (*pow10, kept from the row before): false where
 * either refuses, and the chunk goes to the row path.  The raised operand alone must fit a signed coefficient, which
 * the calls do not ask when the other operand's opposite sign brings the sum back under 2^127: the row path computes
 * such a row as they would. */
static inline bool
eb_num_add_signed (__int128 x, int xs, __int128 y, int ys, __int128 * z, int *zs, __int128 * pow10, int *pow10_exp)
{
  if (xs != ys)
    {
      __int128 *lo = (xs < ys) ? &x : &y;
      const int d = (xs < ys) ? ys - xs : xs - ys;

      if (d != *pow10_exp)
	{
	  *pow10 = eb_pow10_i128 (d);
	  *pow10_exp = d;
	}
      if (*pow10 == 0 || __builtin_mul_overflow (*lo, *pow10, lo))
	{
	  return false;
	}
    }
  *zs = (xs > ys) ? xs : ys;
  return !__builtin_add_overflow (x, y, z) && *z != EB_I128_MIN;
}

/* where column c sits in row r's record: the locator of the row's representation */
static inline const EB_LOC *
eb_col_loc (const EXPR_BATCH_PLAN * plan, const EXPR_BATCH * batch, int c, int r)
{
  return &plan->reprs[batch->repr_ix[r]].cols[c];
}

/* inlined into the per-row loops of its callers, whatever the size of this file leaves of the inlining budget */
static inline int eb_cell_fixed (const EB_COL * col, const EB_LOC * loc, const HEAP_REC_LAYOUT * lay, int64_t * i,
				 double *d) __attribute__ ((ALWAYS_INLINE));

/* One cell of a column straight from its record (loc: where it sits in that record's
 * representation): 1 a value, 0 NULL, -1 the chunk is for the row path (a type or a stored
 * value the batch does not reproduce). */
static inline int
eb_cell_fixed (const EB_COL * col, const EB_LOC * loc, const HEAP_REC_LAYOUT * lay, int64_t * i, double *d)
{
  const char *p;

  if (lay->bound_bits != NULL && !OR_GET_BOUND_BIT (lay->bound_bits, loc->position))
    {
      return 0;
    }
  p = lay->fixed_base + loc->location;
  switch (col->type)
    {
    case DB_TYPE_SHORT:
      *i = OR_GET_SHORT (p);
      return 1;
    case DB_TYPE_INTEGER:
      *i = OR_GET_INT (p);
      return 1;
    case DB_TYPE_BIGINT:
      {
	INT64 bi;

	OR_GET_BIGINT (p, &bi);
	*i = bi;
	return 1;
      }
    case DB_TYPE_DATE:
      *i = (int64_t) (DB_DATE) OR_GET_INT (p);
      return 1;
    case DB_TYPE_FLOAT:
      {
	float f;

	OR_GET_FLOAT (p, &f);
	*d = (double) f;
	return 1;
      }
    case DB_TYPE_DOUBLE:
      OR_GET_DOUBLE (p, d);
      return 1;
    default:
      return -1;
    }
}

/* numeric_agg_expr_from_disk () for a coefficient of at most 8 bytes, here: the same fields read the same way --
 * the value's size and sign in byte 0, the scale's sign in byte 1, the scale in byte 2, then the magnitude's bytes,
 * big-endian, into the coefficient (zero takes no sign) -- with the magnitude in one 64-bit word instead of the
 * 128-bit shifts; a wider value, or a header the bytes do not hold, goes to the call, which decides as it always
 * did.  The two read the same value for every input. */
static inline bool
eb_num_from_disk (const unsigned char *disk, int avail, NUMERIC_AGG_EXPR_VAL * num)
{
  uint64_t c = 0;
  int size, nbytes, i;

  if (avail < NUMERIC_HEADER_SIZE)
    {
      return numeric_agg_expr_from_disk (disk, avail, num);
    }
  size = disk[0] & 0x7F;
  nbytes = size - NUMERIC_HEADER_SIZE;
  if (nbytes < 0 || nbytes > (int) sizeof (c) || size > avail)
    {
      return numeric_agg_expr_from_disk (disk, avail, num);
    }
  for (i = 0; i < nbytes; i++)
    {
      c = (c << 8) | disk[NUMERIC_HEADER_SIZE + i];
    }
  num->coefficient = c;
  num->scale = (disk[1] & NUMERIC_HEADER_SCALE_SIGN_BIT_MASK) ? -((int) disk[2]) : (int) disk[2];
  num->is_negative = (c != 0 && (disk[0] & NUMERIC_VALUE_SIGN_BIT_MASK) != 0);
  return true;
}

/* inlined into the per-row loops of its callers, as eb_cell_fixed () */
static inline int eb_cell_num (const EB_COL * col, const EB_LOC * loc, const HEAP_REC_LAYOUT * lay,
			       NUMERIC_AGG_EXPR_VAL * num) __attribute__ ((ALWAYS_INLINE));

/* a NUMERIC in the variable area: the offset table brackets its bytes (heap_attrvalue_point_variable) */
static inline int
eb_cell_num (const EB_COL * col, const EB_LOC * loc, const HEAP_REC_LAYOUT * lay, NUMERIC_AGG_EXPR_VAL * num)
{
  int this_off = OR_VAR_TABLE_ELEMENT_OFFSET_INTERNAL (lay->var_table, loc->location, lay->offset_size);
  int next_off = OR_VAR_TABLE_ELEMENT_OFFSET_INTERNAL (lay->var_table, loc->location + 1, lay->offset_size);

  if (next_off - this_off == 0)
    {
      return 0;
    }
  if (!eb_num_from_disk ((const unsigned char *) lay->var_table + this_off, next_off - this_off, num)
      || num->scale != col->scale)
    {
      /* wider than the word domain, or a stored scale the domain does not describe */
      return -1;
    }
  return 1;
}

/* eb_cell_num () as a signed coefficient at the column's scale, straight into *v: 1 a value, 0 NULL, -1 a cell it
 * refuses.  A coefficient of at most 8 bytes is read here, the fields eb_num_from_disk () reads, without the
 * NUMERIC_AGG_EXPR_VAL a caller reads back: its halves stored and then loaded as one 16-byte value stalled the
 * filter leaf over a NUMERIC column for half its time. */
static inline int
eb_cell_num_signed (const EB_COL * col, const EB_LOC * loc, const HEAP_REC_LAYOUT * lay, __int128 * v)
{
  const int this_off = OR_VAR_TABLE_ELEMENT_OFFSET_INTERNAL (lay->var_table, loc->location, lay->offset_size);
  const int next_off = OR_VAR_TABLE_ELEMENT_OFFSET_INTERNAL (lay->var_table, loc->location + 1, lay->offset_size);
  const int avail = next_off - this_off;
  const unsigned char *disk = (const unsigned char *) lay->var_table + this_off;

  if (avail == 0)
    {
      return 0;
    }
  if (avail >= NUMERIC_HEADER_SIZE)
    {
      const int size = disk[0] & 0x7F;
      const int nbytes = size - NUMERIC_HEADER_SIZE;

      if (nbytes >= 0 && nbytes <= (int) sizeof (uint64_t) && size <= avail)
	{
	  const int scale = (disk[1] & NUMERIC_HEADER_SCALE_SIGN_BIT_MASK) ? -((int) disk[2]) : (int) disk[2];
	  uint64_t c = 0;
	  int i;

	  if (scale != col->scale)
	    {
	      return -1;
	    }
	  for (i = 0; i < nbytes; i++)
	    {
	      c = (c << 8) | disk[NUMERIC_HEADER_SIZE + i];
	    }
	  *v = (c != 0 && (disk[0] & NUMERIC_VALUE_SIGN_BIT_MASK) != 0) ? -(__int128) c : (__int128) c;
	  return 1;
	}
    }
  {
    NUMERIC_AGG_EXPR_VAL num;
    const int rc = eb_cell_num (col, loc, lay, &num);

    if (rc > 0)
      {
	*v = num.is_negative ? -(__int128) num.coefficient : (__int128) num.coefficient;
      }
    return rc;
  }
}

/* a NUMERIC operand of an arithmetic step: 1 a value, 0 NULL, -1 the chunk is for the row path */
static inline int
eb_num_load (const EXPR_BATCH_PLAN * plan, const EXPR_BATCH * batch, const EB_VEC * vec, int r,
	     NUMERIC_AGG_EXPR_VAL * out)
{
  if (vec->kind == EB_VK_PTR)
    {
      return eb_cell_num (&plan->cols[vec->col], eb_col_loc (plan, batch, vec->col, r), &batch->layout[r], out);
    }
  if (EB_NULL_AT (vec, r))
    {
      return 0;
    }
  eb_num_get (vec, r, out);
  return 1;
}

static int
eb_elem_size (int etype)
{
  switch (etype)
    {
    case EB_I64:
      return (int) sizeof (int64_t);
    case EB_F64:
      return (int) sizeof (double);
    case EB_N64:
      return (int) sizeof (int64_t);
    default:
      return (int) sizeof (__int128);
    }
}

static int
eb_grow (THREAD_ENTRY * thread_p, void **arr, int *cap, int n, size_t elem)
{
  void *p;
  int new_cap;

  if (n < *cap)
    {
      return NO_ERROR;
    }
  new_cap = (*cap == 0) ? 8 : (*cap * 2);
  p = db_private_realloc (thread_p, *arr, elem * new_cap);
  if (p == NULL)
    {
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  memset ((char *) p + elem * (*cap), 0, elem * (new_cap - *cap));
  *arr = p;
  *cap = new_cap;
  return NO_ERROR;
}

/* a 64-byte aligned area of at least bytes, from the plan's arena, which exists; NULL (no error set) on OOM */
static void *
eb_arena_try_alloc (EXPR_BATCH_PLAN * plan, size_t bytes)
{
  char *p = (char *) db_ostk_alloc (plan->arena, bytes + EB_LINE - 1);

  return (p == NULL) ? NULL : (void *) (((uintptr_t) p + EB_LINE - 1) & ~((uintptr_t) EB_LINE - 1));
}

/* a 64-byte aligned area of at least bytes, from the plan's arena; NULL (error set) on OOM */
static void *
eb_arena_alloc (EXPR_BATCH_PLAN * plan, size_t bytes)
{
  void *p;

  bytes = (bytes + EB_LINE - 1) & ~((size_t) EB_LINE - 1);
  if (plan->arena == 0)
    {
      plan->arena = db_create_ostk_heap (EB_BLOCK_BYTES);
      if (plan->arena == 0)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (size_t) EB_BLOCK_BYTES);
	  return NULL;
	}
    }
  p = eb_arena_try_alloc (plan, bytes);
  if (p == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, bytes + EB_LINE - 1);
    }
  return p;
}

/* The rows a chunk holds: as many as EXPR_BATCH_CHUNK_BYTES holds at per_row bytes, in whole 8-row steps (an
 * int64 vector's cache line), 8 at least.  A row takes EB_ROW_BASE_BYTES (its reference, its layout, its selection
 * entry, its UNKNOWN and NULL-mask bytes) plus the plan's vectors: expr_batch_init () passes this plan's bytes. */
#define EB_ROW_BASE_BYTES (sizeof (EXPR_BATCH_ROW) + sizeof (HEAP_REC_LAYOUT) + sizeof (int) + 2)
/* the most rows a chunk holds (eb_cap_of ()): its arrays on the stack are this long */
#define EB_CAP_MAX ((int) MAX (8, (EXPR_BATCH_CHUNK_BYTES / EB_ROW_BASE_BYTES) & ~7))
/* the rows a string scratch (EB_STR_SCRATCH_MAX) is sized for at least: the rows 8 KB hold at the base bytes.  A
 * column takes a scratch when its widest value fits the scratch this many times, and the plan's chunk then holds no
 * more rows than every scratch takes (expr_batch_init ()) -- a scratch never holds it below this many, the plan's
 * bytes per row may. */
#define EB_STR_SCRATCH_ROWS ((int) MAX (8, (8192 / EB_ROW_BASE_BYTES) & ~7))

static inline int
eb_cap_of (size_t per_row)
{
  int cap = (int) (EXPR_BATCH_CHUNK_BYTES / per_row);

  return MAX (8, cap & ~7);
}

static int
eb_decline (EB_BUILD * b, const char *why)
{
  if (b->why_not == NULL)
    {
      b->why_not = why;
    }
  return EXPR_BATCH_FALLBACK;
}

static bool
eb_etype_of (DB_TYPE type, int *etype)
{
  switch (type)
    {
    case DB_TYPE_SHORT:
    case DB_TYPE_INTEGER:
    case DB_TYPE_BIGINT:
    case DB_TYPE_DATE:
      *etype = EB_I64;
      return true;
    case DB_TYPE_FLOAT:
    case DB_TYPE_DOUBLE:
      *etype = EB_F64;
      return true;
    case DB_TYPE_NUMERIC:
      *etype = EB_NUM;
      return true;
    default:
      return false;
    }
}

static int
eb_new_vec (EB_BUILD * b, int kind, int etype, DB_TYPE dbtype)
{
  EXPR_BATCH_PLAN *plan = b->plan;
  EB_VEC *v;
  int cap = b->cap_vecs;

  if (eb_grow (b->thread_p, (void **) &plan->vecs, &cap, plan->n_vecs, sizeof (EB_VEC)) != NO_ERROR
      || eb_grow (b->thread_p, (void **) &plan->vsrc, &b->cap_vecs, plan->n_vecs, sizeof (EB_VEC_SRC)) != NO_ERROR)
    {
      return -1;
    }
  v = &plan->vecs[plan->n_vecs];
  memset (v, 0, sizeof (*v));
  memset (&plan->vsrc[plan->n_vecs], 0, sizeof (EB_VEC_SRC));
  v->kind = (unsigned char) kind;
  v->etype = (unsigned char) etype;
  v->dbtype = (unsigned char) dbtype;
  return plan->n_vecs++;
}

/* the vector of a column: one per (attribute, cache), created on first use */
static int
eb_new_col_vec (EB_BUILD * b, HEAP_CACHE_ATTRINFO * attr_cache, ATTR_ID attrid)
{
  EXPR_BATCH_PLAN *plan = b->plan;
  HEAP_RAW_LOCATOR loc;
  EB_COL *col;
  int i, etype, vec, max_bytes = 0;

  for (i = 0; i < plan->n_cols; i++)
    {
      if (plan->cols[i].attrid == attrid)
	{
	  if (plan->vecs[plan->cols[i].vec].etype == EB_STR && !b->allow_str)
	    {
	      eb_decline (b, "unsupported column type");
	      return -1;
	    }
	  return plan->cols[i].vec;
	}
    }
  if (attr_cache == NULL || heap_attrinfo_raw_locator (attr_cache, attrid, &loc) != NO_ERROR)
    {
      eb_decline (b, "column not decodable from record");
      return -1;
    }
  if (loc.type == DB_TYPE_NUMERIC && loc.precision == DB_DEFAULT_NUMERIC_PRECISION)
    {
      /* a floating NUMERIC column's DB_VALUE carries the value's own digits as precision */
      eb_decline (b, "floating NUMERIC column");
      return -1;
    }
  if ((loc.type == DB_TYPE_VARCHAR || loc.type == DB_TYPE_CHAR) && b->allow_str)
    {
      /* A value of OR_MINIMUM_STRING_LENGTH_FOR_COMPRESSION bytes or more is stored in the long format, compressed
       * when that gains (or_put_varchar_internal ()); the batch decompresses it into the column's scratch, a slot of
       * the widest value per row of the chunk (eb_cell_str_long ()).  The scratch is bounded by EB_STR_SCRATCH_MAX
       * at EB_STR_SCRATCH_ROWS rows: a column it does not fit keeps the long format on the row path -- a CHAR is
       * padded to its precision before it is written (mr_writeval_char_internal ()), so every row of such a CHAR
       * would send its chunk there, and the plan is not built. */
      size_t widest = (size_t) loc.precision * INTL_CODESET_MULT ((INTL_CODESET) loc.codeset);

      if (widest >= OR_MINIMUM_STRING_LENGTH_FOR_COMPRESSION)
	{
	  if ((size_t) EB_STR_SCRATCH_ROWS * widest <= EB_STR_SCRATCH_MAX)
	    {
	      max_bytes = (int) widest;
	    }
	  else if (loc.type == DB_TYPE_CHAR)
	    {
	      eb_decline (b, "CHAR column too wide");
	      return -1;
	    }
	}
      etype = EB_STR;
    }
  else if (!eb_etype_of (loc.type, &etype))
    {
      eb_decline (b, "unsupported column type");
      return -1;
    }
  if (plan->repid_set && (plan->repid != loc.repid || !OID_EQ (&plan->class_oid, &attr_cache->class_oid)))
    {
      eb_decline (b, "attribute caches disagree");
      return -1;
    }
  plan->repid = loc.repid;
  plan->n_variable = loc.n_variable;
  plan->fixed_length = loc.fixed_length;
  plan->repid_set = true;
  COPY_OID (&plan->class_oid, &attr_cache->class_oid);

  if (etype == EB_NUM && loc.precision <= EB_N64_MAX_PRECISION)
    {
      etype = EB_N64;
    }
  vec = eb_new_vec (b, (etype == EB_STR) ? EB_VK_PTR : EB_VK_COL, etype, loc.type);
  if (vec < 0)
    {
      return -1;
    }
  plan->vecs[vec].scale = (short) loc.scale;
  plan->vecs[vec].col = (short) plan->n_cols;
  {
    int cap = b->cap_cols;

    if (eb_grow (b->thread_p, (void **) &plan->cols, &cap, plan->n_cols, sizeof (EB_COL)) != NO_ERROR
	|| eb_grow (b->thread_p, (void **) &b->col_loc, &b->cap_cols, plan->n_cols, sizeof (EB_LOC)) != NO_ERROR)
      {
	return -1;
      }
  }
  col = &plan->cols[plan->n_cols];
  b->col_loc[plan->n_cols].location = loc.location;
  b->col_loc[plan->n_cols].position = loc.position;
  b->col_loc[plan->n_cols].size = 0;
  plan->n_cols++;
  col->attrid = attrid;
  col->vec = vec;
  col->type = (unsigned char) loc.type;
  col->is_fixed = loc.is_fixed;
  col->decoded = 0;
  col->scale = (short) loc.scale;
  col->collation = loc.collation;
  col->codeset = loc.codeset;
  col->max_bytes = max_bytes;
  col->scratch = NULL;
  col->agg_read = 0;
  col->agg_str = NULL;
  col->agg_len = NULL;
  plan->vsrc[vec].precision = loc.precision;
  plan->vsrc[vec].scale = (short) loc.scale;
  return vec;
}

static int
eb_col_of_vec (const EXPR_BATCH_PLAN * plan, int vec)
{
  int c;

  for (c = 0; c < plan->n_cols; c++)
    {
      if (plan->cols[c].vec == vec)
	{
	  return c;
	}
    }
  return -1;
}

static int
eb_new_scalar_vec (EB_BUILD * b, int etype, DB_TYPE dbtype, const DB_VALUE * value, DB_VALUE * const *cell, int conv)
{
  int vec = eb_new_vec (b, EB_VK_SCALAR, etype, dbtype);

  if (vec >= 0)
    {
      b->plan->vsrc[vec].value = value;
      b->plan->vsrc[vec].cell = cell;
      b->plan->vsrc[vec].conv = (unsigned char) conv;
    }
  return vec;
}

static int
eb_emit (EB_BUILD * b, int op, int in1, int in2, int etype, DB_TYPE result_type, int *out_vec)
{
  EXPR_BATCH_PLAN *plan = b->plan;
  EB_STEP *step;
  int out = -1;

  if (op != EB_OP_MASK_PUSH && op != EB_OP_MASK_POP)
    {
      out = eb_new_vec (b, EB_VK_SLOT, etype, result_type);
      if (out < 0)
	{
	  return ER_FAILED;
	}
    }
  if (eb_grow (b->thread_p, (void **) &plan->steps, &b->cap_steps, plan->n_steps, sizeof (EB_STEP)) != NO_ERROR)
    {
      return ER_FAILED;
    }
  step = &plan->steps[plan->n_steps++];
  step->op = (unsigned char) op;
  step->in1 = in1;
  step->in2 = in2;
  step->out = out;
  step->etype = (unsigned char) etype;
  step->result_type = (unsigned char) result_type;
  if (out_vec != NULL)
    {
      *out_vec = out;
    }
  return NO_ERROR;
}

/* ---------------------------------------------------------------------------------------- */
/* the scan's value-list slots: which attribute each TYPE_CONSTANT operand really reads */

static int
eb_build_slot_map (EB_BUILD * b)
{
  const ACCESS_SPEC_TYPE *spec = b->in->spec;
  REGU_VARIABLE_LIST l[2];
  HEAP_CACHE_ATTRINFO *caches[2];
  int k, n = 0;
  REGU_VARIABLE_LIST r;

  if (spec == NULL || spec->type != TARGET_CLASS)
    {
      return NO_ERROR;
    }
  l[0] = spec->s.cls_node.cls_regu_list_pred;
  l[1] = spec->s.cls_node.cls_regu_list_rest;
  caches[0] = b->in->pred_attr_cache;
  caches[1] = b->in->rest_attr_cache;
  for (k = 0; k < 2; k++)
    {
      for (r = l[k]; r != NULL; r = r->next)
	{
	  if (r->value.type == TYPE_ATTR_ID && r->value.vfetch_to != NULL)
	    {
	      if (eb_grow (b->thread_p, (void **) &b->slots, &b->cap_slots, n, sizeof (EB_SLOT_MAP)) != NO_ERROR)
		{
		  return ER_FAILED;
		}
	      b->slots[n].slot = r->value.vfetch_to;
	      b->slots[n].attrid = r->value.value.attr_descr.id;
	      b->slots[n].attr_cache = caches[k];
	      n++;
	    }
	}
    }
  b->n_slots = n;
  return NO_ERROR;
}

static bool
eb_slot_lookup (const EB_BUILD * b, const DB_VALUE * slot, ATTR_ID * attrid, HEAP_CACHE_ATTRINFO ** attr_cache)
{
  int i;

  for (i = 0; i < b->n_slots; i++)
    {
      if (b->slots[i].slot == slot)
	{
	  *attrid = b->slots[i].attrid;
	  *attr_cache = b->slots[i].attr_cache;
	  return true;
	}
    }
  return false;
}

/* ---------------------------------------------------------------------------------------- */
/* the filter: the AND chain's terms in order, raw where "column op constant" */

/* the leaf's REL_OP with the column on the left: "constant op column" reads as "column op' constant" */
static int
eb_rel_op_column_left (const EXPR_RAW_LEAF_INFO * info)
{
  if (info->col_is_lhs)
    {
      return info->rel_op;
    }
  switch (info->rel_op)
    {
    case R_LT:
      return R_GT;
    case R_LE:
      return R_GE;
    case R_GT:
      return R_LT;
    case R_GE:
      return R_LE;
    default:
      return info->rel_op;
    }
}

/* true when val points to a slot populated per row of this scan (its own val_list, fetched attribute slots, or
 * per-row XASL counters): such a TYPE_CONSTANT cannot be loaded once per scan pass as an outer constant. */
static bool
eb_val_is_local_slot (const EB_BUILD * b, const DB_VALUE * val)
{
  if (val == NULL)
    {
      return true;
    }
  for (int i = 0; i < b->n_slots; i++)
    {
      if (b->slots[i].slot == val)
	{
	  return true;
	}
    }
  if (b->in->scan_val_list != NULL)
    {
      for (QPROC_DB_VALUE_LIST vp = b->in->scan_val_list->valp; vp != NULL; vp = vp->next)
	{
	  if (vp->val == val)
	    {
	      return true;
	    }
	}
    }
  const XASL_NODE *xasl = b->in->xasl;
  if (xasl != NULL
      && (val == xasl->instnum_val || val == xasl->ordbynum_val || val == xasl->level_val || val == xasl->isleaf_val
	  || val == xasl->iscycle_val))
    {
      return true;
    }
  return false;
}

/* A raw leaf for one filter term: *out the leaf's index, or -1 when the term is not one the batch runs as a leaf
 * (the compiled filter runs it per row).  NO_ERROR, or an allocation error. */
static int
eb_add_raw_leaf (EB_BUILD * b, const EXPR_RAW_LEAF_INFO * info, int *out)
{
  EXPR_BATCH_PLAN *plan = b->plan;
  EB_LEAF *leaf;
  int etype, vec, vec2 = -1, cap;

  *out = -1;
  if (info->k_is_outer_const && eb_val_is_local_slot (b, info->k_value))
    {
      return NO_ERROR;
    }
  if (info->k_set != NULL)
    {
      return eb_add_in_leaf (b, info, NULL, 0, out);
    }
  if (info->fast_type == DB_TYPE_VARCHAR || info->fast_type == DB_TYPE_CHAR)
    {
      return eb_add_str_leaf (b, info, out);
    }
  switch (info->fast_type)
    {
    case DB_TYPE_INTEGER:
    case DB_TYPE_BIGINT:
    case DB_TYPE_DATE:
    case DB_TYPE_DOUBLE:
    case DB_TYPE_NUMERIC:
      break;
    default:
      /* the constants eb_load_leaf_constants () loads; eb_etype_of () admits more (SHORT, FLOAT) for the aggregate
       * columns, and a leaf of such a type would fall back on every chunk */
      return NO_ERROR;
    }
  if (!eb_etype_of (info->fast_type, &etype) || info->col_regu->value.attr_descr.cache_attrinfo == NULL
      || (etype == EB_NUM && !info->k_is_outer_const && info->k_value != NULL && !DB_IS_NULL (info->k_value)
	  && !expr_numeric_cmp_const_ok (info->k_value)))
    {
      return NO_ERROR;
    }
  vec = eb_new_col_vec (b, info->col_regu->value.attr_descr.cache_attrinfo, info->col_regu->value.attr_descr.id);
  if (vec < 0)
    {
      /* the column is not one the batch decodes: the term can still run per row */
      b->why_not = NULL;
      return NO_ERROR;
    }
  if (plan->vecs[vec].dbtype != info->fast_type)
    {
      return NO_ERROR;
    }
  if (info->col2_regu != NULL)
    {
      if (etype == EB_NUM || info->col2_regu->value.attr_descr.cache_attrinfo == NULL)
	{
	  return NO_ERROR;
	}
      vec2 = eb_new_col_vec (b, info->col2_regu->value.attr_descr.cache_attrinfo, info->col2_regu->value.attr_descr.id);
      if (vec2 < 0)
	{
	  b->why_not = NULL;
	  return NO_ERROR;
	}
      if (plan->vecs[vec2].dbtype != info->fast_type)
	{
	  return NO_ERROR;
	}
    }
  cap = b->cap_leaves;
  if (eb_grow (b->thread_p, (void **) &plan->leaves, &cap, plan->n_leaves, sizeof (EB_LEAF)) != NO_ERROR
      || eb_grow (b->thread_p, (void **) &plan->lsrc, &b->cap_leaves, plan->n_leaves, sizeof (EB_LEAF_SRC)) != NO_ERROR)
    {
      return ER_FAILED;
    }
  leaf = &plan->leaves[plan->n_leaves];
  memset (leaf, 0, sizeof (*leaf));
  leaf->vec = vec;
  leaf->col = eb_col_of_vec (plan, vec);
  leaf->vec2 = vec2;
  leaf->col2 = (vec2 >= 0) ? eb_col_of_vec (plan, vec2) : -1;
  leaf->etype = (unsigned char) etype;
  leaf->k_type = (unsigned char) info->fast_type;
  plan->lsrc[plan->n_leaves].value = info->k_value;
  plan->lsrc[plan->n_leaves].cell = info->k_cell;
  plan->lsrc[plan->n_leaves].step_start = info->k_cell_start;
  plan->lsrc[plan->n_leaves].step_end = info->k_cell_end;
  plan->lsrc[plan->n_leaves].runs_per_row = false;
  plan->lsrc[plan->n_leaves].is_outer_const = info->k_is_outer_const;
  leaf->rel_op = (unsigned char) eb_rel_op_column_left (info);
  plan->n_raw_kids++;
  *out = plan->n_leaves++;
  return NO_ERROR;
}

/* ---------------------------------------------------------------------------------------- */
/* string leaves: a VARCHAR or CHAR column read from the record, against a string constant */

/* The slots of a column's scratch for the chunk being run, allocated for its rows when it has fewer; false on OOM (no
 * error set).  A chunk that comes with more rows than the first one gets the slots of a full chunk, so a scan allocates
 * them twice at most.  A caller may still hold a value of the slots before: they stay in the plan's arena. */
static bool
eb_str_scratch_slots (const EB_COL * col)
{
  EB_STR_SCRATCH *scratch = col->scratch;
  int n_slots;
  char *slots;

  if (scratch->n_slots >= scratch->n_rows)
    {
      return true;
    }
  n_slots = (scratch->slots == NULL) ? scratch->n_rows : scratch->plan->cap;
  /* the rows go one by one without them, but a statement that was refused memory must fail */
  cubmem::no_refusal scope ((size_t) n_slots * (size_t) col->max_bytes);
  slots = (char *) eb_arena_try_alloc (scratch->plan, (size_t) n_slots * (size_t) col->max_bytes);
  if (slots == NULL)
    {
      er_clear ();
      return false;
    }
  scratch->slots = slots;
  scratch->n_slots = n_slots;
  memset (scratch->set, 0, (size_t) scratch->plan->cap);
  return true;
}

/* A string stored in the long format (or_put_varchar_internal ()): after the first byte,
 * OR_MINIMUM_STRING_LENGTH_FOR_COMPRESSION, two network-order ints give the compressed and the decompressed length,
 * then come the bytes -- the string itself when the compressed length is 0 (compression off, or no gain), else its
 * compressed bytes.  Those are decompressed once per chunk into the row's slot of the column's scratch, with the
 * engine's decompressor (the one the row path's pr_get_compressed_data_from_buffer () calls); a later read of the
 * same cell (another leaf over the column) takes the slot as it is.  d: the cell's first byte, avail: the bytes
 * the cell has in the record.  1 the value, -1 a cell the batch does not read (the column has no scratch or its slots
 * cannot be allocated, or the lengths do not fit the record or the slot), -2 the bytes did not decompress to the stored length: the chunk is
 * the row path's, which raises the error for the record. */
static int
eb_cell_str_long (const EB_COL * col, int r, const unsigned char *d, int avail, const char **str, int *len)
{
  int net, clen, dlen;
  char *slot;

  if (avail < 1 + 2 * OR_INT_SIZE)
    {
      return -1;
    }
  memcpy (&net, d + 1, OR_INT_SIZE);
  clen = OR_GET_INT (&net);
  memcpy (&net, d + 1 + OR_INT_SIZE, OR_INT_SIZE);
  dlen = OR_GET_INT (&net);
  d += 1 + 2 * OR_INT_SIZE;
  avail -= 1 + 2 * OR_INT_SIZE;
  if (clen < 0 || dlen < 0 || (clen == 0 ? dlen : clen) > avail)
    {
      return -1;
    }
  if (clen == 0)
    {
      /* stored as it is: the record's bytes, whatever the column's scratch */
      *str = (const char *) d;
      *len = dlen;
      return 1;
    }
  if (col->max_bytes == 0 || dlen > col->max_bytes)
    {
      /* compressed, and no slot of the column's scratch holds it */
      return -1;
    }
  if (!eb_str_scratch_slots (col))
    {
      return -1;
    }
  slot = col->scratch->slots + (size_t) col->max_bytes * (size_t) r;
  if (!col->scratch->set[r])
    {
      int got;

      // *INDENT-OFF*
      got = cubcompress::decompress<cubcompress::LZ4> (d, clen, slot, dlen);
      // *INDENT-ON*
      if (got != dlen)
	{
	  return -2;
	}
      col->scratch->set[r] = 1;
    }
  *str = slot;
  *len = dlen;
  return 1;
}

/* a VARCHAR or CHAR in the variable area (a CHAR padded to its precision): 1 its bytes, 0 NULL, -1 a cell the batch
 * does not read, -2 one it could not decompress (both the row path's chunk).  A value shorter than
 * OR_MINIMUM_STRING_LENGTH_FOR_COMPRESSION bytes is its length byte and its bytes; a longer one is in the long
 * format (eb_cell_str_long ()).  An empty string is NULL under oracle_style_empty_string, as the row path reads it
 * (db_make_db_char ()): such a value is on disk only when it was stored before the parameter was set. */
static inline int
eb_cell_str (const EB_COL * col, int r, const EB_LOC * loc, const HEAP_REC_LAYOUT * lay, const char **str, int *len)
{
  int this_off = OR_VAR_TABLE_ELEMENT_OFFSET_INTERNAL (lay->var_table, loc->location, lay->offset_size);
  int next_off = OR_VAR_TABLE_ELEMENT_OFFSET_INTERNAL (lay->var_table, loc->location + 1, lay->offset_size);
  const unsigned char *d;

  if (next_off - this_off == 0)
    {
      return 0;
    }
  d = (const unsigned char *) lay->var_table + this_off;
  if (d[0] >= OR_MINIMUM_STRING_LENGTH_FOR_COMPRESSION)
    {
      return eb_cell_str_long (col, r, d, next_off - this_off, str, len);
    }
  if (d[0] + 1 > next_off - this_off)
    {
      return -1;
    }
  if (d[0] == 0 && prm_get_bool_value (PRM_ID_ORACLE_STYLE_EMPTY_STRING))
    {
      return 0;
    }
  *len = d[0];
  *str = (const char *) d + 1;
  return 1;
}

/* a string leaf (expr_pred_term_string_info ()): -1 when the term stays with the row path */
static int
eb_add_str_leaf (EB_BUILD * b, const EXPR_RAW_LEAF_INFO * info, int *out)
{
  EXPR_BATCH_PLAN *plan = b->plan;
  const DB_VALUE *k = info->k_value;
  EB_LEAF *leaf;
  const EB_COL *col;
  int vec, cap;

  if (info->col_regu->value.attr_descr.cache_attrinfo == NULL || (k == NULL && info->k_cell == NULL)
      || info->col2_regu != NULL)
    {
      return NO_ERROR;
    }
  b->allow_str = true;
  vec = eb_new_col_vec (b, info->col_regu->value.attr_descr.cache_attrinfo, info->col_regu->value.attr_descr.id);
  b->allow_str = false;
  if (vec < 0 || plan->vecs[vec].etype != EB_STR)
    {
      b->why_not = NULL;
      return NO_ERROR;
    }
  col = &plan->cols[eb_col_of_vec (plan, vec)];
  /* the constant must read as the column does: its codeset and its collation.  A LIKE pattern is matched by the
   * engine's own qstr_like_match () under that collation (eb_raw_kid_str ()), which takes '%' and '_' as the row
   * path does; no ESCAPE clause reaches here (expr_pred_term_string_info ()), so a backslash is a literal.  A NULL
   * host variable compares as UNKNOWN for every row, whatever the collation (k_null).  A value a program cell holds
   * is not known yet: eb_load_leaf_constants () checks it */
  if (!info->k_is_outer_const && k != NULL && !DB_IS_NULL (k)
      && (db_get_string_codeset (k) != col->codeset || db_get_string_collation (k) != col->collation))
    {
      return NO_ERROR;
    }
  cap = b->cap_leaves;
  if (eb_grow (b->thread_p, (void **) &plan->leaves, &cap, plan->n_leaves, sizeof (EB_LEAF)) != NO_ERROR
      || eb_grow (b->thread_p, (void **) &plan->lsrc, &b->cap_leaves, plan->n_leaves, sizeof (EB_LEAF_SRC)) != NO_ERROR)
    {
      return ER_FAILED;
    }
  leaf = &plan->leaves[plan->n_leaves];
  memset (leaf, 0, sizeof (*leaf));
  leaf->vec = vec;
  leaf->col = eb_col_of_vec (plan, vec);
  leaf->vec2 = -1;
  leaf->col2 = -1;
  leaf->etype = EB_STR;
  leaf->k_type = (unsigned char) info->fast_type;
  leaf->rel_op = (unsigned char) eb_rel_op_column_left (info);
  leaf->like = info->like ? 1 : 0;
  leaf->negate = info->negate ? 1 : 0;
  plan->lsrc[plan->n_leaves].value = info->k_value;
  plan->lsrc[plan->n_leaves].cell = info->k_cell;
  plan->lsrc[plan->n_leaves].step_start = info->k_cell_start;
  plan->lsrc[plan->n_leaves].step_end = info->k_cell_end;
  plan->lsrc[plan->n_leaves].runs_per_row = false;
  plan->lsrc[plan->n_leaves].is_outer_const = info->k_is_outer_const;
  plan->n_raw_kids++;
  *out = plan->n_leaves++;
  return NO_ERROR;
}

/* whether a string comparison with the constant k ignores trailing spaces, as mr_cmpval_char () and
 * mr_cmpval_string () decide: always between two fixed-length strings (a CHAR column and a CHAR literal), else by
 * the system parameter */
static unsigned char
eb_str_ti_of (DB_TYPE k_type, const DB_VALUE * k)
{
  static const bool ti = prm_get_bool_value (PRM_ID_IGNORE_TRAILING_SPACE);

  return (ti || (k_type == DB_TYPE_CHAR && DB_VALUE_DOMAIN_TYPE (k) == DB_TYPE_CHAR)) ? 1 : 0;
}

/* whether eb_load_in_list () takes every value of an OR of equalities: the values are fixed for the execution
 * (expr_raw_info_is_col_eq_const ()), so this is known at build.  A list it would refuse at the first chunk sends
 * the whole scan to the row path (consts_why), where the OR's own disjuncts (eb_add_or_leaf ()) are each taken or
 * left by themselves -- a mix of CHAR and VARCHAR constants each with its own trailing-space rule, a constant of
 * another codeset or collation compared by the row path alone */
static bool
eb_eq_list_loadable (const EB_COL * col, int etype, DB_TYPE k_type, const DB_VALUE * const *values, int n)
{
  int i, ti = -1;

  for (i = 0; i < n; i++)
    {
      const DB_VALUE *k = values[i];
      DB_TYPE t;

      if (k == NULL)
	{
	  return false;
	}
      if (DB_IS_NULL (k))
	{
	  continue;
	}
      t = DB_VALUE_DOMAIN_TYPE (k);
      if (etype == EB_STR)
	{
	  if ((t != DB_TYPE_VARCHAR && t != DB_TYPE_CHAR) || db_get_string_codeset (k) != col->codeset
	      || db_get_string_collation (k) != col->collation)
	    {
	      return false;
	    }
	  if (ti >= 0 && eb_str_ti_of (k_type, k) != ti)
	    {
	      return false;
	    }
	  ti = eb_str_ti_of (k_type, k);
	}
      else if (k_type == DB_TYPE_DATE ? (t != DB_TYPE_DATE)
	       : (t != DB_TYPE_INTEGER && t != DB_TYPE_SHORT && t != DB_TYPE_BIGINT))
	{
	  return false;
	}
    }
  return true;
}

/* an IN leaf (expr_pred_term_in_info ()): the column, and the list's values for this execution; -1 when the term
 * stays with the row path */
static int
eb_add_in_leaf (EB_BUILD * b, const EXPR_RAW_LEAF_INFO * info, const DB_VALUE * const *values, int n_values, int *out)
{
  EXPR_BATCH_PLAN *plan = b->plan;
  REGU_VARIABLE_LIST op;
  EB_LEAF *leaf;
  int vec, cap, n = 0, etype;
  bool is_str = (info->fast_type == DB_TYPE_VARCHAR || info->fast_type == DB_TYPE_CHAR);

  if (info->col_regu->value.attr_descr.cache_attrinfo == NULL)
    {
      return NO_ERROR;
    }
  if (is_str)
    {
      b->allow_str = true;
    }
  vec = eb_new_col_vec (b, info->col_regu->value.attr_descr.cache_attrinfo, info->col_regu->value.attr_descr.id);
  b->allow_str = false;
  if (vec < 0)
    {
      b->why_not = NULL;
      return NO_ERROR;
    }
  etype = plan->vecs[vec].etype;
  if (is_str ? (etype != EB_STR) : (etype != EB_I64 || plan->vecs[vec].dbtype != info->fast_type))
    {
      return NO_ERROR;
    }
  if (values != NULL
      && !eb_eq_list_loadable (&plan->cols[eb_col_of_vec (plan, vec)], etype, info->fast_type, values, n_values))
    {
      return NO_ERROR;
    }
  if (values != NULL)
    {
      /* "col = c1 OR ... OR col = cn" over one column -- what "col IN (c1, ..., cn)" arrives as when no index
       * serves the column (expr_pred_eq_list ()): the constants themselves.  One leaf that looks the row's
       * value up in the list, where the OR's disjuncts (eb_add_or_leaf ()) are each compared for every row and
       * are taken only up to PRED_OR_RAW_MAX_DISJUNCTS of them */
      n = n_values;
    }
  else if (info->k_set->type == TYPE_DBVAL)
    {
      n = set_size (db_get_set (&info->k_set->value.dbval));
    }
  for (op = (values == NULL && info->k_set->type == TYPE_FUNC) ? info->k_set->value.funcp->operand : NULL;
       op != NULL; op = op->next)
    {
      n++;
    }
  if (n <= 0 || n > EB_IN_LIST_MAX)
    {
      return NO_ERROR;
    }
  cap = b->cap_leaves;
  if (eb_grow (b->thread_p, (void **) &plan->leaves, &cap, plan->n_leaves, sizeof (EB_LEAF)) != NO_ERROR
      || eb_grow (b->thread_p, (void **) &plan->lsrc, &b->cap_leaves, plan->n_leaves, sizeof (EB_LEAF_SRC)) != NO_ERROR)
    {
      return ER_FAILED;
    }
  leaf = &plan->leaves[plan->n_leaves];
  memset (leaf, 0, sizeof (*leaf));
  leaf->k_list = (const DB_VALUE **) eb_arena_alloc (plan, sizeof (DB_VALUE *) * n);
  leaf->k_i64 = (int64_t *) eb_arena_alloc (plan, sizeof (int64_t) * n);
  leaf->k_sorted = (n >= EB_IN_SORTED_MIN) ? (int64_t *) eb_arena_alloc (plan, sizeof (int64_t) * n) : NULL;
  leaf->k_strs = (const char **) eb_arena_alloc (plan, sizeof (char *) * n);
  leaf->k_lens = (int *) eb_arena_alloc (plan, sizeof (int) * n);
  if (leaf->k_list == NULL || leaf->k_i64 == NULL || leaf->k_strs == NULL || leaf->k_lens == NULL)
    {
      return ER_FAILED;
    }
  if (values != NULL)
    {
      int e;

      for (e = 0; e < n; e++)
	{
	  leaf->k_list[e] = values[e];
	}
    }
  else if (info->k_set->type == TYPE_DBVAL)
    {
      /* a set literal: its elements peeked into the plan's arena, the set living as long as the plan */
      DB_COLLECTION *coll = db_get_set (&info->k_set->value.dbval);
      DB_VALUE *elems = (DB_VALUE *) eb_arena_alloc (plan, sizeof (DB_VALUE) * n);
      int e;

      if (elems == NULL)
	{
	  return ER_FAILED;
	}
      for (e = 0; e < n; e++)
	{
	  if (set_get_element_nocopy (coll, e, &elems[e]) != NO_ERROR)
	    {
	      /* the term stays with the row path */
	      er_clear ();
	      return NO_ERROR;
	    }
	  leaf->k_list[e] = &elems[e];
	}
    }
  if (values == NULL)
    {
      n = 0;
      for (op = (info->k_set->type == TYPE_FUNC) ? info->k_set->value.funcp->operand : NULL; op != NULL; op = op->next)
	{
	  leaf->k_list[n++] = expr_raw_const_value (&op->value, b->in->vd);
	}
      if (info->k_set->type == TYPE_DBVAL)
	{
	  n = set_size (db_get_set (&info->k_set->value.dbval));
	}
    }
  leaf->k_n = n;
  leaf->sub_start_v = info->sub_start;
  leaf->sub_len_v = info->sub_len;
  leaf->sub_substr = info->sub_substr;
  leaf->vec = vec;
  leaf->col = eb_col_of_vec (plan, vec);
  leaf->vec2 = -1;
  leaf->col2 = -1;
  leaf->etype = (unsigned char) etype;
  leaf->k_type = (unsigned char) info->fast_type;
  leaf->rel_op = R_EQ;
  plan->lsrc[plan->n_leaves].value = NULL;
  plan->lsrc[plan->n_leaves].cell = NULL;
  plan->lsrc[plan->n_leaves].step_start = 0;
  plan->lsrc[plan->n_leaves].step_end = 0;
  plan->lsrc[plan->n_leaves].runs_per_row = false;
  plan->lsrc[plan->n_leaves].is_outer_const = false;
  plan->n_raw_kids++;
  *out = plan->n_leaves++;
  return NO_ERROR;
}

/* whether a string leaf's comparison ignores trailing spaces (eb_str_ti_of ()) */
static unsigned char
eb_str_ti (const EB_LEAF * leaf, const DB_VALUE * k)
{
  return eb_str_ti_of ((DB_TYPE) leaf->k_type, k);
}

/* The equality kernels of a string leaf ("=", "<>", IN): what the collation's comparison (QSTR_COMPARE ()) returns
 * zero for, decided on the bytes when the collation is a built-in byte-lockstep one, where that comparison is a
 * byte or codepoint walk over identity weights:
 *   - EB_STR_EQ_CLASS, the UTF-8 and ISO88591 kinds (utf8_bin, utf8_en_cs, utf8_ko_cs, iso88591_bin,
 *     iso88591_en_cs).  Their comparison (lang_fastcmp_byte (), or lang_strmatch_utf8 () comparing) weighs a
 *     space as zero, the weight of NUL, and every other byte or codepoint as itself, so two strings are equal when
 *     their bytes agree pairwise or both are in the space class {0x00, 0x20}; a length difference is unequal
 *     unless the comparison ignores trailing spaces, when the longer one's tail must be of the space class (the
 *     weights with trailing spaces ignored give 0x20 and 0x00 weight zero and nothing else).  Codepoints compare
 *     as their bytes do for the well-formed UTF-8 the column stores, which the lockstep LIKE relies on too.
 *   - EB_STR_EQ_BINARY, the binary kind: lang_fastcmp_binary () takes the bytes as they are and lets a tail of
 *     NULs, and only NULs, go, whether trailing spaces are ignored or not.
 * Any other collation, and any collation a locale library loaded, compares through its own function. */
#define EB_STR_EQ_COLL (0)
#define EB_STR_EQ_CLASS (1)
#define EB_STR_EQ_BINARY (2)

static unsigned char
eb_str_eq_kind (const EB_COL * col)
{
  const LANG_COLLATION *lang_coll = lang_get_collation (col->collation);

  if (lang_coll == NULL || !lang_coll->built_in)
    {
      return EB_STR_EQ_COLL;
    }
  switch (lang_coll->byte_lockstep_kind)
    {
    case LANG_LOCKSTEP_UTF8:
      return (col->codeset == INTL_CODESET_UTF8) ? EB_STR_EQ_CLASS : EB_STR_EQ_COLL;
    case LANG_LOCKSTEP_SB:
      return (col->codeset == INTL_CODESET_ISO88591) ? EB_STR_EQ_CLASS : EB_STR_EQ_COLL;
    case LANG_LOCKSTEP_BINARY:
      return (col->codeset == INTL_CODESET_BINARY) ? EB_STR_EQ_BINARY : EB_STR_EQ_COLL;
    default:
      return EB_STR_EQ_COLL;
    }
}

static inline bool
eb_str_is_space_class (unsigned char c)
{
  return c == 0x20 || c == 0x00;
}

/* EB_STR_EQ_CLASS: pairwise equal bytes, or both of the space class; a longer one's tail of the space class only
 * when trailing spaces are ignored */
static inline bool
eb_str_eq_class (const unsigned char *a, int na, const unsigned char *b, int nb, bool ti)
{
  int n = (na < nb) ? na : nb, i;
  const unsigned char *tail;

  if (!ti && na != nb)
    {
      /* trailing spaces count: strings of other lengths differ, whatever their bytes */
      return false;
    }
  if (memcmp (a, b, (size_t) n) != 0)
    {
      for (i = 0; i < n; i++)
	{
	  if (a[i] != b[i] && !(eb_str_is_space_class (a[i]) && eb_str_is_space_class (b[i])))
	    {
	      return false;
	    }
	}
    }
  if (na == nb)
    {
      return true;
    }
  if (!ti)
    {
      return false;
    }
  tail = (na > nb) ? a + n : b + n;
  for (i = 0; i < ((na > nb) ? na - nb : nb - na); i++)
    {
      if (!eb_str_is_space_class (tail[i]))
	{
	  return false;
	}
    }
  return true;
}

/* EB_STR_EQ_BINARY: equal bytes, a longer one's tail of NULs only */
static inline bool
eb_str_eq_binary (const unsigned char *a, int na, const unsigned char *b, int nb)
{
  int n = (na < nb) ? na : nb, i;
  const unsigned char *tail;

  if (memcmp (a, b, (size_t) n) != 0)
    {
      return false;
    }
  tail = (na > nb) ? a + n : b + n;
  for (i = 0; i < ((na > nb) ? na - nb : nb - na); i++)
    {
      if (tail[i] != 0x00)
	{
	  return false;
	}
    }
  return true;
}

/* the leaf's equality of a string of the column with a constant of the list or the term */
static inline bool
eb_str_equal (const EB_LEAF * leaf, const EB_COL * col, const char *str, int len, const char *k, int k_len)
{
  switch (leaf->eq_kind)
    {
    case EB_STR_EQ_CLASS:
      return eb_str_eq_class ((const unsigned char *) str, len, (const unsigned char *) k, k_len, leaf->ti != 0);
    case EB_STR_EQ_BINARY:
      return eb_str_eq_binary ((const unsigned char *) str, len, (const unsigned char *) k, k_len);
    default:
      return QSTR_COMPARE (col->collation, (const unsigned char *) str, len, (const unsigned char *) k, k_len,
			   leaf->ti) == 0;
    }
}

/* the end of the character at p, stepping as intl_char_count () and intl_char_size () step: one byte for ISO88591
 * and binary, the lead byte's length for UTF-8, the EUC-KR widths; NULL when the string ends inside it (a cut
 * character is not one of the string's, intl_char_count ()) */
static inline const char *
eb_char_end (const char *p, const char *end, INTL_CODESET codeset)
{
  int w;

  switch (codeset)
    {
    case INTL_CODESET_UTF8:
      w = intl_Len_utf8_char[(unsigned char) *p];
      break;
    case INTL_CODESET_KSC5601_EUC:
      (void) intl_nextchar_euc ((const unsigned char *) p, &w);
      break;
    default:
      /* INTL_CODESET_ISO88591, INTL_CODESET_RAW_BYTES (eb_load_in_list () admits no other) */
      w = 1;
      break;
    }
  return (p + w <= end) ? p + w : NULL;
}

static int
eb_cmp_i64 (const void *a, const void *b)
{
  int64_t x = *(const int64_t *) a, y = *(const int64_t *) b;

  return (x > y) - (x < y);
}

/* an IN leaf's list for this page: each value of the column's kind (an exact integer for an integer column, a
 * string of its codeset and collation for a string one), else the page goes to the row path */
static int
eb_load_in_list (EXPR_BATCH_PLAN * plan, EB_LEAF * leaf)
{
  const EB_COL *col = &plan->cols[leaf->col];
  int i, n_str = 0;

  leaf->k_has_null = 0;
  leaf->sub_len = 0;
  leaf->eq_kind = (leaf->etype == EB_STR) ? eb_str_eq_kind (col) : EB_STR_EQ_COLL;
  if (leaf->sub_start_v != NULL)
    {
      /* a start and a length the two SUBSTRING modes agree on (SUBSTR differs below 1), INTEGERs as the build took
       * them (expr_pred_term_in_info ()) */
      assert (DB_IS_NULL (leaf->sub_start_v) || DB_VALUE_DOMAIN_TYPE (leaf->sub_start_v) == DB_TYPE_INTEGER);
      assert (DB_IS_NULL (leaf->sub_len_v) || DB_VALUE_DOMAIN_TYPE (leaf->sub_len_v) == DB_TYPE_INTEGER);
      if (DB_IS_NULL (leaf->sub_start_v) || DB_IS_NULL (leaf->sub_len_v) || db_get_int (leaf->sub_start_v) < 1
	  || db_get_int (leaf->sub_len_v) < 1)
	{
	  return eb_fallback (plan, "unsupported SUBSTRING position");
	}
      if (col->codeset != INTL_CODESET_UTF8 && col->codeset != INTL_CODESET_KSC5601_EUC
	  && col->codeset != INTL_CODESET_ISO88591 && col->codeset != INTL_CODESET_RAW_BYTES)
	{
	  /* the codesets eb_char_end () walks as the row path's character counting does */
	  return eb_fallback (plan, "unsupported SUBSTRING codeset");
	}
      leaf->sub_start = db_get_int (leaf->sub_start_v);
      leaf->sub_len = db_get_int (leaf->sub_len_v);
      /* the row path's empty SUBSTRING is a zero-size string, which this parameter makes NULL (db_make_db_char ());
       * SUBSTR returns NULL for a start past the string's last character (db_string_substring ()), the only way a
       * start and a length of 1 or more leave it empty */
      leaf->sub_empty_is_null = leaf->sub_substr || prm_get_bool_value (PRM_ID_ORACLE_STYLE_EMPTY_STRING);
    }
  for (i = 0; i < leaf->k_n; i++)
    {
      const DB_VALUE *k = leaf->k_list[i];
      DB_TYPE t;

      if (k == NULL)
	{
	  return eb_fallback (plan, "IN list value not set");
	}
      if (DB_IS_NULL (k))
	{
	  leaf->k_has_null = 1;
	  leaf->k_lens[i] = -1;
	  continue;
	}
      leaf->k_lens[i] = 0;
      t = DB_VALUE_DOMAIN_TYPE (k);
      if (leaf->etype == EB_STR)
	{
	  if ((t != DB_TYPE_VARCHAR && t != DB_TYPE_CHAR) || db_get_string_codeset (k) != col->codeset
	      || db_get_string_collation (k) != col->collation)
	    {
	      return eb_fallback (plan, "incomparable IN list value");
	    }
	  if (n_str++ > 0 && eb_str_ti (leaf, k) != leaf->ti)
	    {
	      return eb_fallback (plan, "IN list mixes fixed and varying strings");
	    }
	  leaf->ti = eb_str_ti (leaf, k);
	  leaf->k_strs[i] = db_get_string (k);
	  leaf->k_lens[i] = db_get_string_size (k);
	}
      else if (leaf->k_type == DB_TYPE_DATE)
	{
	  if (t != DB_TYPE_DATE)
	    {
	      return eb_fallback (plan, "incomparable IN list value");
	    }
	  leaf->k_i64[i] = (int64_t) * db_get_date (k);
	}
      else if (t == DB_TYPE_INTEGER)
	{
	  leaf->k_i64[i] = db_get_int (k);
	}
      else if (t == DB_TYPE_SHORT)
	{
	  leaf->k_i64[i] = db_get_short (k);
	}
      else if (t == DB_TYPE_BIGINT)
	{
	  leaf->k_i64[i] = db_get_bigint (k);
	}
      else
	{
	  return eb_fallback (plan, "incomparable IN list value");
	}
    }
  leaf->k_sorted_n = 0;
  if (leaf->etype != EB_STR && leaf->k_sorted != NULL)
    {
      /* a long list: its values sorted once here, each row bisects them instead of walking the list */
      int m = 0;

      for (i = 0; i < leaf->k_n; i++)
	{
	  if (leaf->k_lens[i] >= 0)
	    {
	      leaf->k_sorted[m++] = leaf->k_i64[i];
	    }
	}
      qsort (leaf->k_sorted, (size_t) m, sizeof (int64_t), eb_cmp_i64);
      leaf->k_sorted_n = m;
    }
  return NO_ERROR;
}

/* is v one of the sorted values */
static inline bool
eb_sorted_has (const int64_t * a, int n, int64_t v)
{
  int lo = 0, hi = n;

  while (lo < hi)
    {
      int mid = lo + (hi - lo) / 2;

      if (a[mid] < v)
	{
	  lo = mid + 1;
	}
      else
	{
	  hi = mid;
	}
    }
  return lo < n && a[lo] == v;
}

/* an IN leaf over the selection: TRUE on a value of the list, UNKNOWN on a NULL column or (no value matching) a
 * list with a NULL, FALSE otherwise -- eval_some_eval () */
static int
eb_raw_kid_in (EXPR_BATCH_PLAN * plan, EXPR_BATCH * batch, const EB_LEAF * leaf)
{
  const EB_COL *col = &plan->cols[leaf->col];
  int j, i, n = 0;

  for (j = 0; j < batch->n_sel; j++)
    {
      int r = batch->sel[j];
      int got;
      bool hit = false;

      if (leaf->etype == EB_STR)
	{
	  const char *str = NULL;
	  int len = 0;

	  got = eb_cell_str (col, r, eb_col_loc (plan, batch, leaf->col, r), &batch->layout[r], &str, &len);
	  if (got < 0)
	    {
	      return eb_fallback (plan, (got == -2) ? "undecompressable string" : "unreadable string");
	    }
	  if (got > 0 && leaf->sub_len > 0)
	    {
	      /* qstr_substring () on the characters, in one walk: the characters before start are skipped, then up
	       * to sub_len characters are taken, stopping where the string ends (a character the end cuts is not one
	       * of the string's); a start past the last character, or no character to take, is the empty result,
	       * which a parameter may make NULL */
	      const char *p = str, *end = str + len;
	      bool empty = false;
	      int k;

	      for (k = leaf->sub_start - 1; k > 0 && p != NULL && p < end; k--)
		{
		  p = eb_char_end (p, end, (INTL_CODESET) col->codeset);
		}
	      if (k > 0 || p == NULL)
		{
		  empty = true;
		}
	      else
		{
		  str = p;
		  for (k = leaf->sub_len; k > 0 && p < end; k--)
		    {
		      const char *q = eb_char_end (p, end, (INTL_CODESET) col->codeset);

		      if (q == NULL)
			{
			  break;
			}
		      p = q;
		    }
		  empty = (p == str);
		  len = (int) (p - str);
		}
	      if (empty)
		{
		  /* the row's result is the row path's, not a reason to hand the chunk back: NULL for SUBSTR or under
		   * oracle_style_empty_string (UNKNOWN, as a NULL column), else the empty string compared as one */
		  if (leaf->sub_empty_is_null)
		    {
		      got = 0;
		    }
		  len = 0;
		}
	    }
	  for (i = 0; got > 0 && i < leaf->k_n && !hit; i++)
	    {
	      hit = (leaf->k_lens[i] >= 0 && eb_str_equal (leaf, col, str, len, leaf->k_strs[i], leaf->k_lens[i]));
	    }
	}
      else
	{
	  int64_t v = 0;
	  double d = 0;

	  got = eb_leaf_side (plan, batch, leaf->vec, leaf->col, r, &v, &d);
	  if (got < 0)
	    {
	      return eb_fallback (plan, "undecodable pointed cell");
	    }
	  if (got > 0 && leaf->k_sorted_n > 0)
	    {
	      hit = eb_sorted_has (leaf->k_sorted, leaf->k_sorted_n, v);
	    }
	  for (i = 0; got > 0 && leaf->k_sorted_n == 0 && i < leaf->k_n && !hit; i++)
	    {
	      hit = (leaf->k_lens[i] >= 0 && leaf->k_i64[i] == v);
	    }
	}
      if (hit)
	{
	  batch->sel[n++] = r;
	}
      else if (got == 0 || leaf->k_has_null)
	{
	  plan->unk[r] = 1;
	  batch->sel[n++] = r;
	}
    }
  batch->n_sel = n;
  return NO_ERROR;
}

/* a string leaf over the selection: the collation's comparison ("="), or the pattern; NULL is UNKNOWN */
static int
eb_raw_kid_str (EXPR_BATCH_PLAN * plan, EXPR_BATCH * batch, const EB_LEAF * leaf)
{
  const EB_COL *col = &plan->cols[leaf->col];
  int j, n = 0;

  for (j = 0; j < batch->n_sel; j++)
    {
      int r = batch->sel[j];
      const char *str = NULL;
      int len = 0, got;
      bool keep;

      if (leaf->k_null)
	{
	  /* a NULL bound value (eb_load_leaf_constants ()): UNKNOWN, as a NULL column value is */
	  plan->unk[r] = 1;
	  batch->sel[n++] = r;
	  continue;
	}
      got = eb_cell_str (col, r, eb_col_loc (plan, batch, leaf->col, r), &batch->layout[r], &str, &len);
      if (got < 0)
	{
	  return eb_fallback (plan, (got == -2) ? "undecompressable string" : "unreadable string");
	}
      if (got == 0)
	{
	  plan->unk[r] = 1;
	  batch->sel[n++] = r;
	  continue;
	}
      if (leaf->like)
	{
	  /* the engine's LIKE (qstr_like_match (), through the matcher resolved for the column's codeset and
	   * collation at load): a pattern that ends lets trailing spaces of the string match, and the space class of
	   * the collation holds */
	  int m = leaf->like_fn (str, len, leaf->k_str, leaf->k_len, (INTL_CODESET) col->codeset, col->collation);

	  if (m == V_ERROR)
	    {
	      return eb_fallback (plan, "undecidable LIKE");
	    }
	  keep = leaf->negate ? (m != V_TRUE) : (m == V_TRUE);
	}
      else if (leaf->rel_op == R_EQ || leaf->rel_op == R_NE)
	{
	  bool eq = eb_str_equal (leaf, col, str, len, leaf->k_str, leaf->k_len);

	  keep = (leaf->rel_op == R_EQ) ? eq : !eq;
	}
      else if (leaf->k_all != 0)
	{
	  /* the constant is the maximum string (eb_load_leaf_constants ()) */
	  keep = (leaf->k_all == EB_ALL_TRUE);
	}
      else
	{
	  /* CBRD-28249: an order, by the comparison the row path makes (mr_cmpval_string ()): the collation's own,
	   * trailing spaces as eb_str_ti () decided at load */
	  int c = QSTR_COMPARE (col->collation, (const unsigned char *) str, len, (const unsigned char *) leaf->k_str,
				leaf->k_len, leaf->ti);

	  switch (leaf->rel_op)
	    {
	    case R_LT:
	      keep = (c < 0);
	      break;
	    case R_LE:
	      keep = (c <= 0);
	      break;
	    case R_GT:
	      keep = (c > 0);
	      break;
	    default:
	      assert (leaf->rel_op == R_GE);
	      keep = (c >= 0);
	      break;
	    }
	}
      if (keep)
	{
	  batch->sel[n++] = r;
	}
    }
  batch->n_sel = n;
  return NO_ERROR;
}

/* An OR leaf over the disjuncts' leaves (expr_pred_or_raw_leaves ()); -1 in *out, the plan as it was, when one of
 * them is not a leaf the batch runs */
static int
eb_add_or_leaf (EB_BUILD * b, const EXPR_RAW_LEAF_INFO * info, const int *len, int nd, int *out)
{
  EXPR_BATCH_PLAN *plan = b->plan;
  int n_leaves0 = plan->n_leaves, n_raw0 = plan->n_raw_kids;
  int total = 0, d, k, cap, sub;
  int *or_len, *or_leaf;
  EB_LEAF *leaf;

  *out = -1;
  for (d = 0; d < nd; d++)
    {
      total += len[d];
    }
  or_len = (int *) eb_arena_alloc (plan, sizeof (int) * nd);
  or_leaf = (int *) eb_arena_alloc (plan, sizeof (int) * total);
  if (or_len == NULL || or_leaf == NULL)
    {
      return ER_FAILED;
    }
  for (k = 0; k < total; k++)
    {
      if (eb_add_raw_leaf (b, &info[k], &sub) != NO_ERROR)
	{
	  return ER_FAILED;
	}
      if (sub < 0)
	{
	  plan->n_leaves = n_leaves0;
	  plan->n_raw_kids = n_raw0;
	  return NO_ERROR;
	}
      or_leaf[k] = sub;
    }
  memcpy (or_len, len, sizeof (int) * nd);
  cap = b->cap_leaves;
  if (eb_grow (b->thread_p, (void **) &plan->leaves, &cap, plan->n_leaves, sizeof (EB_LEAF)) != NO_ERROR
      || eb_grow (b->thread_p, (void **) &plan->lsrc, &b->cap_leaves, plan->n_leaves, sizeof (EB_LEAF_SRC)) != NO_ERROR)
    {
      return ER_FAILED;
    }
  leaf = &plan->leaves[plan->n_leaves];
  memset (leaf, 0, sizeof (*leaf));
  leaf->vec = -1;
  leaf->col = -1;
  leaf->vec2 = -1;
  leaf->col2 = -1;
  leaf->or_n = nd;
  leaf->or_len = or_len;
  leaf->or_leaf = or_leaf;
  plan->lsrc[plan->n_leaves].value = NULL;
  plan->lsrc[plan->n_leaves].cell = NULL;
  plan->lsrc[plan->n_leaves].step_start = 0;
  plan->lsrc[plan->n_leaves].step_end = 0;
  plan->lsrc[plan->n_leaves].runs_per_row = false;
  plan->lsrc[plan->n_leaves].is_outer_const = false;
  *out = plan->n_leaves++;
  return NO_ERROR;
}

/* an interpreted filter: every term of its AND chain a raw leaf, or no batch (nothing runs its terms per row) */
static int
eb_build_filter_interpreted (EB_BUILD * b)
{
  EXPR_BATCH_PLAN *plan = b->plan;
  EXPR_RAW_LEAF_INFO info[32];
  int n, i, leaf;

  n = expr_pred_raw_leaves (b->in->pred_expr, b->in->vd, info, (int) DIM (info));
  if (n <= 0)
    {
      return eb_decline (b, "interpreted data filter");
    }
  plan->kid_leaf = (int *) db_private_alloc (b->thread_p, sizeof (int) * n);
  if (plan->kid_leaf == NULL)
    {
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  plan->n_kids = n;
  for (i = 0; i < n; i++)
    {
      if (info[i].or_src != NULL)
	{
	  EXPR_RAW_LEAF_INFO sub[PRED_OR_RAW_MAX_LEAVES];
	  EXPR_RAW_LEAF_INFO first;
	  const DB_VALUE *eq_values[EXPR_EQ_LIST_MAX];	/* the constants of an OR of equalities */
	  int len[PRED_OR_RAW_MAX_DISJUNCTS], nd;

	  /* a list of values one column equals is an IN leaf, any other OR its disjuncts */
	  leaf = -1;
	  nd = expr_pred_eq_list (info[i].or_src, b->in->vd, &first, eq_values, EXPR_EQ_LIST_MAX);
	  if (nd >= 2 && eb_add_in_leaf (b, &first, eq_values, nd, &leaf) != NO_ERROR)
	    {
	      return ER_FAILED;
	    }
	  if (leaf < 0)
	    {
	      nd = expr_pred_or_raw_leaves (info[i].or_src, b->in->vd, sub, (int) DIM (sub), len, (int) DIM (len));
	      if (nd < 0)
		{
		  return eb_decline (b, "interpreted data filter");
		}
	      if (eb_add_or_leaf (b, sub, len, nd, &leaf) != NO_ERROR)
		{
		  return ER_FAILED;
		}
	    }
	}
      else if (eb_add_raw_leaf (b, &info[i], &leaf) != NO_ERROR)
	{
	  return ER_FAILED;
	}
      if (leaf < 0)
	{
	  return eb_decline (b, "interpreted data filter");
	}
      plan->kid_leaf[i] = leaf;
    }
  return NO_ERROR;
}

static int
eb_build_filter (EB_BUILD * b)
{
  EXPR_BATCH_PLAN *plan = b->plan;
  int shape, n_kids, i;

  if (!b->in->has_filter)
    {
      plan->n_kids = 0;
      return NO_ERROR;
    }
  if (b->in->scan_pred_compiled == NULL)
    {
      return eb_build_filter_interpreted (b);
    }
  shape = expr_scan_pred_root_shape (b->in->scan_pred_compiled, &n_kids);
  if (shape < 0)
    {
      return eb_decline (b, "filter not an AND of comparisons");
    }
  plan->filter = b->in->scan_pred_compiled;
  plan->kid_leaf = (int *) db_private_alloc (b->thread_p, sizeof (int) * MAX (1, n_kids));
  if (plan->kid_leaf == NULL)
    {
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  plan->n_kids = n_kids;
  for (i = 0; i < n_kids; i++)
    {
      EXPR_RAW_LEAF_INFO info;
      int leaf = -1;

      if (expr_scan_pred_kid_raw_info (b->in->scan_pred_compiled, i, b->in->vd, &info))
	{
	  if (eb_add_raw_leaf (b, &info, &leaf) != NO_ERROR)
	    {
	      return ER_FAILED;
	    }
	}
      else
	{
	  EXPR_RAW_LEAF_INFO sub[PRED_OR_RAW_MAX_LEAVES];
	  EXPR_RAW_LEAF_INFO first;
	  const DB_VALUE *eq_values[EXPR_EQ_LIST_MAX];	/* the constants of an OR of equalities */
	  int len[PRED_OR_RAW_MAX_DISJUNCTS], nd;

	  /* a list of values one column equals is an IN leaf, any other OR its disjuncts */
	  nd = expr_scan_pred_kid_eq_list (b->in->scan_pred_compiled, i, b->in->vd, &first, eq_values,
					   EXPR_EQ_LIST_MAX);
	  if (nd >= 2 && eb_add_in_leaf (b, &first, eq_values, nd, &leaf) != NO_ERROR)
	    {
	      return ER_FAILED;
	    }
	  if (leaf < 0)
	    {
	      nd = expr_scan_pred_kid_or_leaves (b->in->scan_pred_compiled, i, b->in->vd, sub, (int) DIM (sub), len,
						 (int) DIM (len));
	      if (nd > 0 && eb_add_or_leaf (b, sub, len, nd, &leaf) != NO_ERROR)
		{
		  return ER_FAILED;
		}
	    }
	}
      plan->kid_leaf[i] = (leaf >= 0) ? leaf : -1;
      if (leaf < 0)
	{
	  if (expr_scan_pred_kid_has_side_effect (b->in->scan_pred_compiled, i))
	    {
	      /* a chunk the batch hands back to the row path (eb_fallback ()) is evaluated there again from its
	       * first row, so a term that calls a procedure, draws a serial, assigns a session variable or draws
	       * a random number would run twice on the rows the batch had already evaluated it on */
	      return eb_decline (b, "filter term with side effect");
	    }
	  if (!b->in->page_is_copy && expr_scan_pred_kid_runs_query (b->in->scan_pred_compiled, i))
	    {
	      /* the chunk's rows point into the page the batch holds while the compiled filter evaluates this term
	       * on them; a term that runs another query (a linked subquery, a list, a procedure) may open a scan on
	       * this thread whose ordered fix lets the page go and fixes it again (page_was_unfixed), and an update
	       * in between changes the bytes the rows point at.  A cached scan's rows point into its copy of the page,
	       * which no fix changes, and no latch is held while the term runs (heap_page_collect_visible ()) */
	      return eb_decline (b, "filter term runs a subquery");
	    }
	  if (b->in->page_is_copy && expr_scan_pred_kid_runs_linked_query (b->in->scan_pred_compiled, i))
	    {
	      /* the batch evaluates this term on the rest of the chunk, past the row where the row path stops (LIMIT,
	       * ROWNUM, EXISTS): a linked query that fails on such a row is left failed (XASL_FAILURE) when the chunk
	       * goes back to the row path (eb_fallback ()), which does not run it again, so the query fails although
	       * the row path never reaches that row; INDEX_CARDINALITY locks the class it reads to the end of the
	       * transaction and waits behind a schema change, for such a row too.  An operator that reads storage
	       * without a lock (the estimates) is evaluated again by the row path, so a copy takes it */
	      return eb_decline (b, "filter term runs a subquery or takes a lock");
	    }
	  /* evaluated per surviving row by the compiled filter itself */
	  plan->n_row_kids++;
	}
    }
  if (plan->n_row_kids > 0 && b->in->pred_attr_cache == NULL)
    {
      return eb_decline (b, "filter term needs attribute cache");
    }
  /* kept without such a term too: a leaf may run per row for a scan (eb_leaf_runs_per_row ()) */
  plan->pred_attr_cache = b->in->pred_attr_cache;
  plan->arm_pred_cache = b->in->pred_has_regu_list;
  return NO_ERROR;
}

/* Multi-stage Blocked Bloom runtime filter leaves (query_hash_join.h): each eligible entry in b->in->rtf_list becomes
 * a trailing AND term so earlier selective filters shrink the rows before RTF probing. Supports single- and
 * multi-column keys for exact-domain and compile-time fixed converted domains (integers, NUMERIC, FLOAT/DOUBLE,
 * same-codeset CHAR/VARCHAR, DATE). Entries the batch cannot evaluate stay on the row path
 * (entry->in_batch = false) without declining unrelated filter terms. */
static bool
eb_bind_key_hash_mode (const EXPR_BATCH_PLAN * plan, int vec, int col, const TP_DOMAIN * target_dom, EB_RTF_KEY * rk)
{
  const EB_VEC *v = &plan->vecs[vec];
  DB_TYPE target_type = TP_DOMAIN_TYPE (target_dom);
  DB_TYPE col_type = (DB_TYPE) v->dbtype;
  int col_etype = v->etype;

  rk->vec = vec;
  rk->col = col;
  rk->target_collation = 0;
  rk->outer_val = NULL;
  rk->outer_kd = NULL;

  switch (target_type)
    {
    case DB_TYPE_SMALLINT:
    case DB_TYPE_INTEGER:
    case DB_TYPE_BIGINT:
      if (col_type == target_type && col_etype == EB_I64)
	{
	  rk->mode = EB_RTF_KEY_INT64;
	  return true;
	}
      return false;

    case DB_TYPE_NUMERIC:
      if (col_type == DB_TYPE_NUMERIC && EB_IS_NUM (col_etype))
	{
	  rk->mode = EB_RTF_KEY_NUM;
	  return true;
	}
      return false;

    case DB_TYPE_FLOAT:
    case DB_TYPE_DOUBLE:
      /* an integer converts to a FLOAT rounded to float, which (double) of it does not give */
      if (((col_type == target_type || col_type == DB_TYPE_FLOAT) && col_etype == EB_F64)
	  || (target_type == DB_TYPE_DOUBLE && TP_IS_DISCRETE_NUMBER_TYPE (col_type) && col_etype == EB_I64))
	{
	  rk->mode = EB_RTF_KEY_DOUBLE;
	  return true;
	}
      return false;

    case DB_TYPE_CHAR:
    case DB_TYPE_VARCHAR:
      if (col >= 0 && (col_type == DB_TYPE_CHAR || col_type == DB_TYPE_VARCHAR) && col_etype == EB_STR
	  && plan->cols[col].codeset == TP_DOMAIN_CODESET (target_dom)
	  && (target_dom->precision == TP_FLOATING_PRECISION_VALUE || target_dom->precision == DB_DEFAULT_PRECISION
	      || plan->vsrc[vec].precision <= target_dom->precision))
	{
	  rk->mode = EB_RTF_KEY_STR;
	  rk->target_collation = target_dom->collation_id;
	  return true;
	}
      return false;

    case DB_TYPE_DATE:
      if (col_type == DB_TYPE_DATE && col_etype == EB_I64)
	{
	  rk->mode = EB_RTF_KEY_INT64;
	  return true;
	}
      return false;

    default:
      return false;
    }
}

/* the type of a leaf of an integer expression: a column's as stored, a constant's own; DB_TYPE_UNKNOWN when it has none */
static DB_TYPE
eb_int_leaf_type (const EB_BUILD * b, const REGU_VARIABLE * regu)
{
  if (regu->type == TYPE_CONSTANT)
    {
      ATTR_ID attrid;
      HEAP_CACHE_ATTRINFO *attr_cache;
      HEAP_RAW_LOCATOR loc;

      return (eb_slot_lookup (b, regu->value.dbvalptr, &attrid, &attr_cache) && attr_cache != NULL
	      && heap_attrinfo_raw_locator (attr_cache, attrid,
					    &loc) == NO_ERROR) ? (DB_TYPE) loc.type : DB_TYPE_UNKNOWN;
    }

  const DB_VALUE *value = expr_raw_const_value (regu, b->in->vd);

  return (value != NULL && !DB_IS_NULL (value)) ? DB_VALUE_DOMAIN_TYPE (value) : DB_TYPE_UNKNOWN;
}

/* the type of an integer expression the batch computes as vectors, DB_TYPE_UNKNOWN for any other: each operator's
 * result is of its wider operand's type, as the row path computes and overflows it */
static DB_TYPE
eb_int_expr_type (const EB_BUILD * b, const REGU_VARIABLE * regu)
{
  DB_TYPE type;

  if (regu->conv != NULL || regu->xasl != NULL)
    {
      return DB_TYPE_UNKNOWN;
    }
  if (regu->type != TYPE_INARITH)
    {
      type = eb_int_leaf_type (b, regu);
      return (type == DB_TYPE_SHORT || type == DB_TYPE_INTEGER || type == DB_TYPE_BIGINT) ? type : DB_TYPE_UNKNOWN;
    }

  const ARITH_TYPE *arith = regu->value.arithptr;
  if (arith->opcode != T_ADD && arith->opcode != T_SUB && arith->opcode != T_MUL && arith->opcode != T_MOD)
    {
      return DB_TYPE_UNKNOWN;
    }

  DB_TYPE left = eb_int_expr_type (b, arith->leftptr);
  DB_TYPE right = eb_int_expr_type (b, arith->rightptr);
  if (left == DB_TYPE_UNKNOWN || right == DB_TYPE_UNKNOWN || (arith->opcode == T_MOD && left != right))
    {
      return DB_TYPE_UNKNOWN;
    }
  if (left == DB_TYPE_BIGINT || right == DB_TYPE_BIGINT)
    {
      type = DB_TYPE_BIGINT;
    }
  else
    {
      type = (left == DB_TYPE_INTEGER || right == DB_TYPE_INTEGER) ? DB_TYPE_INTEGER : DB_TYPE_SHORT;
    }
  return (regu->domain != NULL && TP_DOMAIN_TYPE (regu->domain) == type) ? type : DB_TYPE_UNKNOWN;
}

/* the columns an expression key reads into slot->args; false when the batch cannot decode one */
static bool
eb_add_rtf_args (EB_BUILD * b, EB_RTF_SLOT * slot, const REGU_VARIABLE * regu, bool per_row)
{
  if (regu->type == TYPE_INARITH)
    {
      const ARITH_TYPE *arith = regu->value.arithptr;

      return ((arith->leftptr == NULL || eb_add_rtf_args (b, slot, arith->leftptr, per_row))
	      && (arith->rightptr == NULL || eb_add_rtf_args (b, slot, arith->rightptr, per_row))
	      && (arith->thirdptr == NULL || eb_add_rtf_args (b, slot, arith->thirdptr, per_row)));
    }
  if (regu->type != TYPE_CONSTANT)
    {
      return true;
    }
  for (int i = 0; i < slot->n_args; i++)
    {
      if (slot->args[i].slot == regu->value.dbvalptr)
	{
	  slot->args[i].per_row |= per_row;
	  return true;
	}
    }

  ATTR_ID attrid;
  HEAP_CACHE_ATTRINFO *attr_cache;
  if (slot->n_args >= EB_RTF_MAX_ARGS || !eb_slot_lookup (b, regu->value.dbvalptr, &attrid, &attr_cache))
    {
      return false;
    }
  EB_RTF_ARG *arg = &slot->args[slot->n_args];
  bool saved_allow_str = b->allow_str;
  b->allow_str = true;
  arg->vec = eb_new_col_vec (b, attr_cache, attrid);
  b->allow_str = saved_allow_str;
  if (arg->vec < 0)
    {
      b->why_not = NULL;
      return false;
    }
  arg->col = eb_col_of_vec (b->plan, arg->vec);
  arg->slot = regu->value.dbvalptr;
  arg->per_row = per_row;
  slot->n_args++;
  return arg->col >= 0;
}

/* an expression key: integer steps when every operator has a kernel, else its regu evaluated per row; false when the
 * batch cannot read a column of it */
static bool
eb_build_rtf_expr_key (EB_BUILD * b, EB_RTF_SLOT * slot, REGU_VARIABLE * regu, const HJOIN_KEY_DOMAIN * kd,
		       const TP_DOMAIN * target_dom, EB_RTF_KEY * rk)
{
  DB_TYPE type = eb_int_expr_type (b, regu);

  if (type != DB_TYPE_UNKNOWN && (type == TP_DOMAIN_TYPE (target_dom) || TP_DOMAIN_TYPE (target_dom) == DB_TYPE_DOUBLE))
    {
      int vec;

      return (eb_add_rtf_args (b, slot, regu, false) && eb_fused_tree (b, regu, EB_GROUP_INT, &vec) == NO_ERROR
	      && eb_bind_key_hash_mode (b->plan, vec, -1, target_dom, rk));
    }

  rk->vec = -1;
  rk->col = -1;
  rk->mode = EB_RTF_KEY_EXPR;
  rk->outer_kd = kd;
  rk->regu = regu;
  return eb_add_rtf_args (b, slot, regu, true);
}

static int
eb_build_rtf_leaf (EB_BUILD * b)
{
  EXPR_BATCH_PLAN *plan = b->plan;
  HJOIN_RTF_LIST *list = b->in->rtf_list;
  bool row_path = false;

  if (list == NULL || list->count <= 0)
    {
      return NO_ERROR;
    }

  for (int i = 0; i < list->count; i++)
    {
      HJOIN_RTF_ENTRY *e = &list->entries[i];
      e->in_batch = false;

      if (!e->active || e->rtf == NULL || e->key_cnt <= 0 || e->key_cnt > HJOIN_RTF_MAX_KEYS
	  || e->key_domains == NULL || plan->n_rtfs >= HJOIN_RTF_MAX_PER_SCAN)
	{
	  continue;
	}

      EB_RTF_SLOT slot;
      memset (&slot, 0, sizeof (slot));
      slot.rtf = e->rtf;
      slot.entry_idx = i;
      slot.key_cnt = e->key_cnt;
      slot.entry = e;
      slot.step_from = plan->n_steps;

      bool ok = true;
      bool evals_rows = false;
      int local_keys = 0;
      for (int k = 0; k < e->key_cnt; k++)
	{
	  HEAP_CACHE_ATTRINFO *attr_cache = NULL;
	  ATTR_ID attrid = NULL_ATTRID;
	  const HJOIN_KEY_DOMAIN *kd = &e->key_domains[k];
	  const TP_DOMAIN *target_dom = (kd->common_dom != NULL) ? kd->common_dom : kd->probe_dom;

	  if ((e->key_vals[k] == NULL && e->key_regus[k] == NULL) || target_dom == NULL)
	    {
	      ok = false;
	      break;
	    }

	  if (e->key_regus[k] != NULL)
	    {
	      ok = eb_build_rtf_expr_key (b, &slot, e->key_regus[k], kd, target_dom, &slot.keys[k]);
	      if (!ok)
		{
		  break;
		}
	      evals_rows |= (slot.keys[k].mode == EB_RTF_KEY_EXPR);
	      local_keys++;
	      continue;
	    }

	  if (!eb_slot_lookup (b, e->key_vals[k], &attrid, &attr_cache))
	    {
	      if (!e->key_is_outer[k])
		{
		  /* A local key missing from b->slots (e.g., TYPE_OID, TYPE_SHARED_ATTR_ID, TYPE_CLASS_ATTR_ID,
		   * TYPE_CLASSOID) is not populated in target->val_list before batch filtering; keep this entry on
		   * the row RTF path. */
		  ok = false;
		  break;
		}
	      EB_RTF_KEY *rk = &slot.keys[k];
	      rk->vec = -1;
	      rk->col = -1;
	      rk->mode = EB_RTF_KEY_OUTER_VAL;
	      rk->outer_val = e->key_vals[k];
	      rk->outer_kd = kd;
	      continue;
	    }

	  local_keys++;

	  DB_TYPE target_type = TP_DOMAIN_TYPE (target_dom);
	  bool saved_allow_str = b->allow_str;
	  if (target_type == DB_TYPE_CHAR || target_type == DB_TYPE_VARCHAR)
	    {
	      b->allow_str = true;
	    }
	  int vec = eb_new_col_vec (b, attr_cache, attrid);
	  b->allow_str = saved_allow_str;
	  if (vec < 0)
	    {
	      b->why_not = NULL;
	      ok = false;
	      break;
	    }

	  int col = eb_col_of_vec (plan, vec);
	  if (col < 0)
	    {
	      ok = false;
	      break;
	    }

	  if (!eb_bind_key_hash_mode (plan, vec, col, target_dom, &slot.keys[k]))
	    {
	      ok = false;
	      break;
	    }
	}

      /* the batch runs before the row path: an expression evaluated per row stays behind an earlier key left there */
      if (!ok || local_keys == 0 || (evals_rows && row_path))
	{
	  row_path = true;
	  plan->n_steps = slot.step_from;
	  continue;
	}
      slot.step_to = plan->n_steps;

      int *kids = (plan->kid_leaf == NULL)
	? (int *) db_private_alloc (b->thread_p, sizeof (int) * (plan->n_kids + 1))
	: (int *) db_private_realloc (b->thread_p, plan->kid_leaf, sizeof (int) * (plan->n_kids + 1));
      if (kids == NULL)
	{
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
      int slot_idx = plan->n_rtfs++;
      plan->rtfs[slot_idx] = slot;
      plan->kid_leaf = kids;
      plan->kid_leaf[plan->n_kids++] = EB_KID_RTF_BASE - slot_idx;
      e->in_batch = true;
      e->batch_ints = !evals_rows;
    }

  plan->n_rtf_steps = plan->n_steps;
  plan->n_rtf_vecs = plan->n_vecs;
  return NO_ERROR;
}

/* The filter's shared values (EB_SHARE).  A node a term computes per row needs that term to be one the compiled
 * filter runs per row here (a row kid): its slot is read into the vector after each row the term accepts.  A node
 * of a type the batch has no vector for would leave a program wired to its slot reading a stale row, so such a
 * filter declines. */
static int
eb_build_shared (EB_BUILD * b)
{
  EXPR_BATCH_PLAN *plan = b->plan;
  int n, i;

  n = expr_scan_pred_share_count (b->in->scan_pred_compiled);
  if (n <= 0 || plan->filter == NULL)
    {
      return NO_ERROR;
    }
  plan->shared = (EB_SHARE *) db_private_alloc (b->thread_p, sizeof (EB_SHARE) * n);
  if (plan->shared == NULL)
    {
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  memset (plan->shared, 0, sizeof (EB_SHARE) * n);
  for (i = 0; i < n; i++)
    {
      EXPR_SHARE_INFO info;
      EB_SHARE *sh = &plan->shared[plan->n_shared];
      int etype, vec;
      DB_TYPE type;

      if (!expr_scan_pred_share_info (b->in->scan_pred_compiled, i, &info))
	{
	  return eb_decline (b, "shared value not placeable");
	}
      sh->slot = info.slot;
      sh->vec = -1;
      sh->kid = info.kid;
      sh->in_prologue = info.in_prologue;
      plan->n_shared++;
      if (info.in_prologue)
	{
	  continue;		/* one value for the execution: a program that reads it takes it as a scalar */
	}
      if (info.once && info.kid >= 0 && info.kid < plan->n_kids && plan->kid_leaf[info.kid] >= 0
	  && plan->lsrc[plan->kid_leaf[info.kid]].step_end > 0)
	{
	  /* CBRD-29195: the constant of a leaf, or a part of it, that the filter computes once per execution: it is
	   * computed before the rows (eb_load_leaf_constants ()), so a program reads it as it reads a prologue's */
	  sh->in_prologue = 1;
	  continue;
	}
      if (info.kid < 0 || info.kid >= plan->n_kids || plan->kid_leaf[info.kid] != -1)
	{
	  return eb_decline (b, "shared value without per-row term");
	}
      type = (info.regu != NULL && info.regu->domain != NULL) ? TP_DOMAIN_TYPE (info.regu->domain) : DB_TYPE_UNKNOWN;
      if (!eb_etype_of (type, &etype))
	{
	  return eb_decline (b, "unsupported shared value type");
	}
      vec = eb_new_vec (b, EB_VK_SHARED, etype, type);
      if (vec < 0)
	{
	  return ER_FAILED;
	}
      sh->vec = vec;
      plan->n_shared_rows++;
    }
  return NO_ERROR;
}

static EB_SHARE *
eb_share_find (EB_BUILD * b, const DB_VALUE * slot)
{
  EXPR_BATCH_PLAN *plan = b->plan;
  int i;

  for (i = 0; i < plan->n_shared; i++)
    {
      if (plan->shared[i].slot == slot)
	{
	  return &plan->shared[i];
	}
    }
  return NULL;
}

/* The output list of a projecting block as vectors.  Its program, when every root the batch can type is a
 * vector or a scalar, runs here as the aggregate operand program does; else the program stays on the row path
 * whole (it is evaluated as one, so a root the batch does not compute would run it for the row anyway) and what
 * it emitted is taken back.  A column outside the program is a vector when it is a plain column of the scan the
 * batch decodes; any other column (a string, a function, a subquery) is the row path's, which reads the row's
 * record into the value list for it. */
static int
eb_build_proj (EB_BUILD * b)
{
  EXPR_BATCH_PLAN *plan = b->plan;
  const valptr_list_node *list = b->in->proj;
  const EXPR_PROG *prog;
  REGU_VARIABLE_LIST rl;
  const char *why0 = b->why_not;
  int n_vecs0 = plan->n_vecs, n_cols0 = plan->n_cols, n_steps0 = plan->n_steps;
  int k, rc;

  if (list == NULL || list->valptr_cnt <= 0)
    {
      return NO_ERROR;
    }
  plan->proj = (EB_PROJ *) db_private_alloc (b->thread_p, sizeof (EB_PROJ) * list->valptr_cnt);
  if (plan->proj == NULL)
    {
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  memset (plan->proj, 0, sizeof (EB_PROJ) * list->valptr_cnt);
  prog = (list->eval_prog_state == 1) ? (const EXPR_PROG *) list->eval_prog : NULL;
  if (prog != NULL)
    {
      plan->prog = (EXPR_PROG *) prog;
      rc = eb_build_program (b);
      for (rl = list->valptrp, k = 0; rc == NO_ERROR && rl != NULL && k < list->valptr_cnt; rl = rl->next, k++)
	{
	  int vec;

	  if (REGU_VARIABLE_IS_FLAGED (&rl->value, REGU_VARIABLE_HIDDEN_COLUMN) || list->eval_prog_idx[k] < 0)
	    {
	      continue;
	    }
	  vec = eb_program_cell_vec (b, prog->root_cells[list->eval_prog_idx[k]]);
	  if (vec < 0 || plan->vecs[vec].dbtype == DB_TYPE_UNKNOWN)
	    {
	      rc = eb_decline (b, "unsupported output column");
	    }
	}
      if (rc == EXPR_BATCH_FALLBACK)
	{
	  /* the program stays on the row path: what its translation emitted is taken back */
	  int i;

	  plan->proj_why_not = b->why_not;
	  b->why_not = why0;
	  plan->prog = NULL;
	  plan->n_vecs = n_vecs0;
	  plan->n_cols = n_cols0;
	  plan->n_steps = n_steps0;
	  plan->n_shared_used = 0;
	  for (i = 0; i < plan->n_shared; i++)
	    {
	      if (plan->shared[i].in_prologue && plan->shared[i].vec >= n_vecs0)
		{
		  plan->shared[i].vec = -1;	/* a scalar the program asked for, gone with it */
		}
	    }
	  b->n_pending = 0;
	  db_private_free_and_init (b->thread_p, b->cell_vec);
	  b->n_cell_vec = 0;
	  prog = NULL;
	}
      else if (rc != NO_ERROR)
	{
	  return rc;
	}
    }
  for (rl = list->valptrp, k = 0; rl != NULL && k < list->valptr_cnt; rl = rl->next, k++)
    {
      const REGU_VARIABLE *regu = &rl->value;
      EB_PROJ *pr = &plan->proj[plan->n_proj];
      int vec = -1;

      if (REGU_VARIABLE_IS_FLAGED (regu, REGU_VARIABLE_HIDDEN_COLUMN))
	{
	  continue;
	}
      pr->vec = -1;
      pr->target = NULL;
      pr->is_root = 0;
      plan->n_proj++;
      if (prog != NULL && list->eval_prog_idx[k] >= 0)
	{
	  int cell = prog->root_cells[list->eval_prog_idx[k]];

	  vec = b->cell_vec[cell];
	  pr->is_root = 1;
	  if (plan->vecs[vec].kind == EB_VK_SCALAR)
	    {
	      /* a constant of the execution: its cell holds it once the prologues ran */
	      pr->vec = vec;
	      plan->n_proj_vec++;
	      continue;
	    }
	  pr->target = prog->cells[cell];
	}
      else if (regu->type == TYPE_CONSTANT && regu->xasl == NULL)
	{
	  ATTR_ID attrid;
	  HEAP_CACHE_ATTRINFO *attr_cache;

	  if (eb_slot_lookup (b, regu->value.dbvalptr, &attrid, &attr_cache))
	    {
	      vec = eb_new_col_vec (b, attr_cache, attrid);
	      b->why_not = why0;	/* a column the batch does not decode is the row path's, not a decline */
	    }
	  pr->target = regu->value.dbvalptr;
	}
      if (vec < 0 || pr->target == NULL)
	{
	  pr->vec = -1;
	  pr->target = NULL;
	  plan->n_proj_rows++;
	  continue;
	}
      pr->vec = vec;
      plan->n_proj_vec++;
    }
  plan->proj_prog = prog;
  return NO_ERROR;
}

/* Direct vectorized hashing and MinimalTuple packing descriptor for HASHBUILD_PROC.
 * Reuses vectors already built by eb_build_proj (), additionally admitting plain CHAR/VARCHAR columns
 * via EB_STR. Any unsupported key conversion or output column type cleanly disables direct mode and
 * rolls back newly added EB_STR columns so the chunk falls back to the row path (or declines when filterless). */
static int
eb_build_hbuild (EB_BUILD * b)
{
  EXPR_BATCH_PLAN *plan = b->plan;
  const EXPR_BATCH_HBUILD_MAP *hb = b->in->hbuild;
  const valptr_list_node *list = b->in->proj;
  const QFILE_TUPLE_VALUE_TYPE_LIST *tl;
  int n_vecs0 = plan->n_vecs;
  int n_cols0 = plan->n_cols;
  const char *why0 = b->why_not;
  EB_RTF_KEY *keys = NULL;
  EB_HBUILD_COL *hcols = NULL;
  REGU_VARIABLE_LIST rl;
  int col_cnt, col_idx = 0;
  bool ok = true;
  bool all_fixed = true;

  if (hb == NULL || list == NULL || hb->key_cnt <= 0 || hb->key_domains == NULL || hb->type_list == NULL
      || !hb->type_list->layout_ready || hb->type_list->type_cnt < hb->key_cnt)
    {
      return NO_ERROR;
    }

  tl = hb->type_list;
  col_cnt = tl->type_cnt;
  keys = (EB_RTF_KEY *) db_private_alloc (b->thread_p, sizeof (EB_RTF_KEY) * hb->key_cnt);
  hcols = (EB_HBUILD_COL *) db_private_alloc (b->thread_p, sizeof (EB_HBUILD_COL) * col_cnt);
  if (keys == NULL || hcols == NULL)
    {
      db_private_free_and_init (b->thread_p, keys);
      db_private_free_and_init (b->thread_p, hcols);
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  memset (keys, 0, sizeof (EB_RTF_KEY) * hb->key_cnt);
  memset (hcols, 0, sizeof (EB_HBUILD_COL) * col_cnt);

  for (rl = list->valptrp; rl != NULL && col_idx < col_cnt; rl = rl->next)
    {
      const REGU_VARIABLE *regu = &rl->value;
      const QFILE_COL_LAYOUT *cl;
      const TP_DOMAIN *col_dom;
      const EB_VEC *v;
      const EB_VEC_SRC *vs;
      int vec = -1;
      int col = -1;

      if (REGU_VARIABLE_IS_FLAGED (regu, REGU_VARIABLE_HIDDEN_COLUMN))
	{
	  continue;
	}

      if (col_idx < plan->n_proj && plan->proj[col_idx].vec >= 0)
	{
	  vec = plan->proj[col_idx].vec;
	}
      else if (regu->type == TYPE_CONSTANT && regu->xasl == NULL)
	{
	  ATTR_ID attrid;
	  HEAP_CACHE_ATTRINFO *attr_cache;

	  if (eb_slot_lookup (b, regu->value.dbvalptr, &attrid, &attr_cache))
	    {
	      bool saved_allow_str = b->allow_str;
	      b->allow_str = true;
	      vec = eb_new_col_vec (b, attr_cache, attrid);
	      b->allow_str = saved_allow_str;
	      b->why_not = why0;
	    }
	}

      if (vec < 0)
	{
	  ok = false;
	  break;
	}

      v = &plan->vecs[vec];
      vs = &plan->vsrc[vec];
      col = (v->kind == EB_VK_COL || v->kind == EB_VK_PTR) ? eb_col_of_vec (plan, vec) : -1;
      cl = &tl->column_layout_array[col_idx];
      col_dom = tl->domp[col_idx];
      if (col_dom == NULL || cl->type_id == DB_TYPE_VARIABLE || cl->type_id == DB_TYPE_NULL
	  || v->dbtype != (DB_TYPE) cl->type_id)
	{
	  ok = false;
	  break;
	}

      hcols[col_idx].vec = vec;
      hcols[col_idx].col = (v->etype == EB_STR) ? col : -1;
      hcols[col_idx].dbtype = (DB_TYPE) v->dbtype;

      if (cl->kind == QFILE_COL_FIXED)
	{
	  if (v->etype == EB_I64
	      && ((v->dbtype == DB_TYPE_SHORT && cl->size == OR_SHORT_SIZE)
		  || (v->dbtype == DB_TYPE_INTEGER && cl->size == OR_INT_SIZE)
		  || (v->dbtype == DB_TYPE_DATE && cl->size == OR_DATE_SIZE)
		  || (v->dbtype == DB_TYPE_BIGINT && cl->size == OR_BIGINT_SIZE)))
	    {
	      hcols[col_idx].kind = EB_HBC_FIXED_I64;
	    }
	  else if (v->etype == EB_F64
		   && ((v->dbtype == DB_TYPE_FLOAT && cl->size == OR_FLOAT_SIZE)
		       || (v->dbtype == DB_TYPE_DOUBLE && cl->size == OR_DOUBLE_SIZE)))
	    {
	      hcols[col_idx].kind = EB_HBC_FIXED_F64;
	    }
	  else
	    {
	      ok = false;
	      break;
	    }
	}
      else
	{
	  all_fixed = false;
	  if (v->etype == EB_STR)
	    {
	      if (col < 0 || plan->cols[col].codeset != TP_DOMAIN_CODESET (col_dom)
		  || plan->cols[col].collation != col_dom->collation_id
		  || (col_dom->precision != TP_FLOATING_PRECISION_VALUE && col_dom->precision != DB_DEFAULT_PRECISION
		      && vs->precision > col_dom->precision))
		{
		  ok = false;
		  break;
		}
	      hcols[col_idx].kind = EB_HBC_VAR_PACK;
	    }
	  else if (EB_IS_NUM (v->etype))
	    {
	      if (col_dom->precision != DB_DEFAULT_NUMERIC_PRECISION
		  && !((v->kind == EB_VK_COL || vs->packed_domain) && vs->precision == col_dom->precision
		       && vs->scale == col_dom->scale))
		{
		  ok = false;
		  break;
		}
	      hcols[col_idx].kind = EB_HBC_VAR_PACK;
	    }
	  else
	    {
	      ok = false;
	      break;
	    }
	}

      if (col_idx < hb->key_cnt)
	{
	  const HJOIN_KEY_DOMAIN *kd = &hb->key_domains[col_idx];
	  const TP_DOMAIN *target_dom = (kd->common_dom != NULL) ? kd->common_dom : kd->build_dom;
	  if (target_dom == NULL || !eb_bind_key_hash_mode (plan, vec, col, target_dom, &keys[col_idx]))
	    {
	      ok = false;
	      break;
	    }
	}

      col_idx++;
    }

  if (!ok || col_idx != col_cnt)
    {
      plan->n_vecs = n_vecs0;
      plan->n_cols = n_cols0;
      b->why_not = why0;
      db_private_free_and_init (b->thread_p, keys);
      db_private_free_and_init (b->thread_p, hcols);
      return NO_ERROR;
    }

  plan->hbuild_keys = keys;
  plan->n_hbuild_keys = hb->key_cnt;
  plan->hbuild_cols = hcols;
  plan->n_hbuild_cols = col_cnt;
  plan->hbuild_direct = true;
  plan->hbuild_all_fixed = all_fixed;
  return NO_ERROR;
}

/* Which columns are pointed (EB_VK_PTR) rather than decoded: a fixed-area column only raw
 * leaves read -- a comparison reads its cell with a byte swap, cheaper than writing and
 * reading it back -- and a NUMERIC with a single consumer, a raw leaf or an arithmetic step
 * (eb_num_load ()), whose one parse is the decode anyway.  A column more than one consumer
 * reads, or one an aggregate or another step reads, keeps its vector. */
static void
eb_choose_pointed (EXPR_BATCH_PLAN * plan)
{
  int c, i;

  for (c = 0; c < plan->n_cols; c++)
    {
      const EB_COL *col = &plan->cols[c];
      EB_VEC *v = &plan->vecs[col->vec];
      int leaf_uses = 0, arith_uses = 0, other_uses = 0;

      if (v->etype == EB_STR)
	{
	  continue;		/* pointed from the start: only string leaves read it */
	}
      for (i = 0; i < plan->n_leaves; i++)
	{
	  leaf_uses += (plan->leaves[i].vec == col->vec) + (plan->leaves[i].vec2 == col->vec);
	}
      for (i = 0; i < plan->n_rtfs; i++)
	{
	  for (int k = 0; k < plan->rtfs[i].key_cnt; k++)
	    {
	      if (plan->rtfs[i].keys[k].vec == col->vec)
		{
		  if (EB_IS_NUM (v->etype))
		    {
		      /* NUMERIC RTF keys read decoded EB_N64 / EB_NUM vectors */
		      other_uses++;
		    }
		  else
		    {
		      leaf_uses++;
		    }
		}
	    }
	  for (int k = 0; k < plan->rtfs[i].n_args; k++)
	    {
	      other_uses += (plan->rtfs[i].args[k].vec == col->vec);
	    }
	}
      for (i = 0; i < plan->n_steps; i++)
	{
	  const EB_STEP *st = &plan->steps[i];
	  int uses = (st->in1 == col->vec) + (st->in2 == col->vec);

	  if (uses == 0)
	    {
	      continue;
	    }
	  if (EB_IS_NUM (st->etype)
	      && (st->op == EB_OP_ADD || st->op == EB_OP_SUB || st->op == EB_OP_MUL || st->op == EB_OP_NUM_CAST))
	    {
	      arith_uses += uses;
	    }
	  else
	    {
	      other_uses += uses;
	    }
	}
      for (i = 0; i < plan->n_aggs; i++)
	{
	  other_uses += (plan->aggs[i].vec == col->vec);
	}
      for (i = 0; i < plan->n_proj; i++)
	{
	  other_uses += (plan->proj[i].vec == col->vec);
	}
      for (i = 0; i < plan->n_hbuild_cols; i++)
	{
	  other_uses += (plan->hbuild_cols[i].vec == col->vec);
	}
      for (i = 0; i < plan->n_shared; i++)
	{
	  other_uses += (plan->shared[i].vec == col->vec);
	}
      if (leaf_uses + arith_uses + other_uses == 0)
	{
	  /* a column a term registered and then did not become a leaf for: nothing reads its vector, so it is not
	   * decoded (a NUMERIC one would also send its chunk to the row path on a scale it cannot hold) */
	  v->kind = EB_VK_PTR;
	  continue;
	}
      if (other_uses > 0)
	{
	  continue;
	}
      if (col->is_fixed ? (arith_uses == 0 && leaf_uses > 0) : (leaf_uses + arith_uses == 1))
	{
	  v->kind = EB_VK_PTR;
	}
    }
}

/* ---------------------------------------------------------------------------------------- */
/* the operand program: one vector per cell, one step per typed kernel, in program order */

static int
eb_program_cell_vec (EB_BUILD * b, int cell)
{
  const EXPR_PROG *prog = b->plan->prog;
  int publisher;

  if (cell < 0 || cell >= b->n_cell_vec)
    {
      return -1;
    }
  if (b->cell_vec[cell] >= 0)
    {
      return b->cell_vec[cell];
    }
  publisher = expr_prog_cell_publisher (prog, cell);
  if (publisher >= 0)
    {
      EXPR_STEP_INFO info;

      expr_prog_step_info (prog, publisher, &info);
      if (!info.in_prologue)
	{
	  /* a row step the translation has not reached: the program is not in order */
	  return -1;
	}
      /* computed once per program or per execution: the cell holds its address after the prologues.  Its type is
       * the compiled one where the step tells it (CBRD-27583) -- a host variable's domain, a cast's, an arithmetic
       * kernel's -- so an aggregate can take the cell; another step's is what the consuming kernel requires
       * (eb_bind_operand ()) */
      {
	DB_TYPE type = info.type;
	int etype = EB_I64;

	if (info.cls == EXPR_STEP_HOSTVAR)
	  {
	    type = (info.regu != NULL && info.regu->domain != NULL) ? TP_DOMAIN_TYPE (info.regu->domain)
	      : DB_TYPE_UNKNOWN;
	  }
	else if (info.cls == EXPR_STEP_CAST)
	  {
	    type = (info.domain != NULL) ? TP_DOMAIN_TYPE (info.domain) : DB_TYPE_UNKNOWN;
	  }
	if (type == DB_TYPE_UNKNOWN || !eb_etype_of (type, &etype))
	  {
	    type = DB_TYPE_UNKNOWN;
	    etype = EB_I64;
	  }
	b->cell_vec[cell] = eb_new_scalar_vec (b, etype, type, NULL, &prog->cells[cell], EB_SC_EXACT);
      }
      return b->cell_vec[cell];
    }
  /* wired at compile time: a result slot of the scan's filter, a literal (TYPE_DBVAL) or a value-list slot
   * (TYPE_CONSTANT) */
  {
    const DB_VALUE *addr = prog->cells[cell];
    EB_SHARE *sh;
    ATTR_ID attrid;
    HEAP_CACHE_ATTRINFO *attr_cache;

    if (addr == NULL)
      {
	return -1;
      }
    sh = eb_share_find (b, addr);
    if (sh != NULL)
      {
	/* the filter computes it: its vector, or for a prologue node the slot read once the filter's prologues
	 * ran, typed by the consuming kernel (eb_bind_operand ()) */
	if (sh->vec < 0)
	  {
	    sh->vec = eb_new_scalar_vec (b, EB_I64, DB_TYPE_UNKNOWN, addr, NULL, EB_SC_EXACT);
	  }
	b->cell_vec[cell] = sh->vec;
	b->plan->n_shared_used += (sh->vec >= 0);
	return b->cell_vec[cell];
      }
    if (eb_slot_lookup (b, addr, &attrid, &attr_cache))
      {
	b->cell_vec[cell] = eb_new_col_vec (b, attr_cache, attrid);
	return b->cell_vec[cell];
      }
    /* not a column of this scan: a literal, or a value-list slot of another block -- an outer row's value a
     * correlated subquery reads, which changes from one open of the kept plan to the next and is loaded every chunk
     * (eb_load_scalars ()).  Its type is the value's the build saw, so another one at the load is the row path's
     * (EB_SC_SLOT) */
    if (DB_IS_NULL (addr))
      {
	b->cell_vec[cell] = eb_new_scalar_vec (b, EB_I64, DB_TYPE_UNKNOWN, addr, NULL, EB_SC_SLOT);
      }
    else
      {
	int etype;

	if (!eb_etype_of (DB_VALUE_DOMAIN_TYPE (addr), &etype))
	  {
	    return -1;
	  }
	b->cell_vec[cell] = eb_new_scalar_vec (b, etype, DB_VALUE_DOMAIN_TYPE (addr), addr, NULL, EB_SC_SLOT);
      }
    return b->cell_vec[cell];
  }
}

/* an operand vector a typed kernel consumes must carry the kernel's type: a scalar whose
 * type is only known at run time is bound to the kernel's here and checked when loaded */
static bool
eb_bind_operand (EB_BUILD * b, int vec, DB_TYPE type, int etype)
{
  EB_VEC *v;

  if (vec < 0)
    {
      return false;
    }
  v = &b->plan->vecs[vec];
  if (v->kind == EB_VK_SCALAR && v->dbtype == DB_TYPE_UNKNOWN)
    {
      v->dbtype = (unsigned char) type;
      v->etype = (unsigned char) etype;
      return true;
    }
  /* a NUMERIC kernel reads either width of coefficient (eb_num_load ()) */
  return v->dbtype == type && (v->etype == etype || (EB_IS_NUM (v->etype) && EB_IS_NUM (etype)));
}

static int
eb_build_program (EB_BUILD * b)
{
  EXPR_BATCH_PLAN *plan = b->plan;
  const EXPR_PROG *prog = plan->prog;
  int i, rc;

  if (prog == NULL)
    {
      return NO_ERROR;
    }
  b->n_cell_vec = prog->n_cells;
  b->cell_vec = (int *) db_private_alloc (b->thread_p, sizeof (int) * MAX (1, prog->n_cells));
  if (b->cell_vec == NULL)
    {
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  for (i = 0; i < prog->n_cells; i++)
    {
      b->cell_vec[i] = -1;
    }
  b->n_pending = 0;

  for (i = 0; i < prog->n_steps; i++)
    {
      EXPR_STEP_INFO info;
      int in1, in2, out, etype;

      while (b->n_pending > 0 && b->pending_pop[b->n_pending - 1] == i)
	{
	  rc = eb_emit (b, EB_OP_MASK_POP, -1, -1, 0, DB_TYPE_NULL, NULL);
	  if (rc != NO_ERROR)
	    {
	      return rc;
	    }
	  b->n_pending--;
	}
      expr_prog_step_info (prog, i, &info);
      if (info.in_prologue)
	{
	  continue;		/* its cell reads as a scalar (eb_program_cell_vec) */
	}
      if (b->step_needed != NULL && !b->step_needed[i])
	{
	  continue;		/* computes a column no aggregate reads (a projection's other columns) */
	}
      switch (info.cls)
	{
	case EXPR_STEP_LEAF_FETCH:
	  {
	    const REGU_VARIABLE *regu = info.regu;
	    ATTR_ID attrid;
	    HEAP_CACHE_ATTRINFO *attr_cache;
	    int vec;

	    if (regu == NULL || info.out_cell < 0)
	      {
		return eb_decline (b, "leaf not placeable");
	      }
	    if (regu->type == TYPE_ATTR_ID)
	      {
		attrid = regu->value.attr_descr.id;
		attr_cache = regu->value.attr_descr.cache_attrinfo;
	      }
	    else if (regu->type == TYPE_CONSTANT && regu->xasl == NULL
		     && eb_slot_lookup (b, regu->value.dbvalptr, &attrid, &attr_cache))
	      {
		;
	      }
	    else
	      {
		return eb_decline (b, "leaf not a scan column");
	      }
	    vec = eb_new_col_vec (b, attr_cache, attrid);
	    if (vec < 0)
	      {
		return EXPR_BATCH_FALLBACK;
	      }
	    b->cell_vec[info.out_cell] = vec;
	    break;
	  }
	case EXPR_STEP_ADD:
	case EXPR_STEP_SUB:
	case EXPR_STEP_MUL:
	  if (info.coerces)
	    {
	      if (info.type != DB_TYPE_NUMERIC || info.domain == NULL)
		{
		  return eb_decline (b, "arithmetic coerces non-NUMERIC result");
		}
	      if (TP_DOMAIN_TYPE (info.domain) != DB_TYPE_NUMERIC)
		{
		  return eb_decline (b, "arithmetic coerces NUMERIC to other type");
		}
	      if (info.domain->precision <= 0 || info.domain->precision > DB_MAX_NUMERIC_PRECISION)
		{
		  return eb_decline (b, "arithmetic coerces NUMERIC to unbounded domain");
		}
	    }
	  if (!eb_etype_of (info.type, &etype) || (etype == EB_NUM && !info.numeric_pure))
	    {
	      return eb_decline (b, "unsupported arithmetic kernel");
	    }
	  in1 = eb_program_cell_vec (b, info.arg1_cell);
	  in2 = eb_program_cell_vec (b, info.arg2_cell);
	  if (!eb_bind_operand (b, in1, info.type, etype) || !eb_bind_operand (b, in2, info.type, etype))
	    {
	      return eb_decline (b, "untyped operand");
	    }
	  rc =
	    eb_emit (b, (info.cls == EXPR_STEP_ADD) ? EB_OP_ADD : (info.cls == EXPR_STEP_SUB) ? EB_OP_SUB : EB_OP_MUL,
		     in1, in2, etype, info.type, &out);
	  if (rc != NO_ERROR)
	    {
	      return rc;
	    }
	  if (info.coerces && info.domain->precision < DB_DEFAULT_NUMERIC_PRECISION)
	    {
	      /* the kernel's epilogue coerces its NUMERIC into the node's (precision, scale) (EB_OP_NUM_CAST); into
	       * the default precision it copies the value as it is (numeric_coerce_num_to_num ()) */
	      int cast;

	      rc = eb_emit (b, EB_OP_NUM_CAST, out, -1, EB_NUM, DB_TYPE_NUMERIC, &cast);
	      if (rc != NO_ERROR)
		{
		  return rc;
		}
	      plan->vsrc[cast].precision = (short) info.domain->precision;
	      plan->vsrc[cast].scale = (short) info.domain->scale;
	      plan->vsrc[cast].packed_domain = 1;
	      out = cast;
	    }
	  if (info.out_cell >= 0)
	    {
	      b->cell_vec[info.out_cell] = out;
	    }
	  break;
	case EXPR_STEP_JUMP_NULL_ARITH:
	  in1 = eb_program_cell_vec (b, info.arg1_cell);
	  if (in1 < 0 || info.jump_to <= i || b->n_pending >= EB_MASK_DEPTH)
	    {
	      return eb_decline (b, "unmaskable lazy right side");
	    }
	  rc = eb_emit (b, EB_OP_MASK_PUSH, in1, -1, 0, DB_TYPE_NULL, NULL);
	  if (rc != NO_ERROR)
	    {
	      return rc;
	    }
	  b->pending_pop[b->n_pending++] = info.jump_to;
	  break;
	case EXPR_STEP_CAST:
	  {
	    /* an integer cast into a NUMERIC of scale 0 with room for every value of its type (an integer operand
	     * widened for a NUMERIC operator): the integer itself, as the wrapped leaf's EB_OP_INT2NUM -- a cast that
	     * could overflow or scale stays the row path's */
	    const TP_DOMAIN *to = info.domain;
	    int digits;

	    in1 = eb_program_cell_vec (b, info.arg1_cell);
	    if (in1 < 0 || to == NULL || TP_DOMAIN_TYPE (to) != DB_TYPE_NUMERIC || to->scale != 0
		|| plan->vecs[in1].etype != EB_I64)
	      {
		return eb_decline (b, "unsupported program step");
	      }
	    switch (plan->vecs[in1].dbtype)
	      {
	      case DB_TYPE_SHORT:
		digits = 5;
		break;
	      case DB_TYPE_INTEGER:
		digits = 10;
		break;
	      case DB_TYPE_BIGINT:
		digits = 19;
		break;
	      default:
		return eb_decline (b, "unsupported program step");
	      }
	    if (to->precision < digits || to->precision > DB_MAX_NUMERIC_PRECISION || info.out_cell < 0)
	      {
		return eb_decline (b, "integer cast may overflow NUMERIC");
	      }
	    rc = eb_emit (b, EB_OP_INT2NUM, in1, -1, EB_NUM, DB_TYPE_NUMERIC, &out);
	    if (rc != NO_ERROR)
	      {
		return rc;
	      }
	    if (to->precision < DB_DEFAULT_NUMERIC_PRECISION)
	      {
		/* the value packs with the cast's domain, as the other NUMERIC producers do (EB_OP_NUM_CAST): an
		 * output column of NUMERIC (p, 0) holds a value of that precision, not of its own digits */
		plan->vsrc[out].precision = (short) to->precision;
		plan->vsrc[out].scale = (short) to->scale;
		plan->vsrc[out].packed_domain = 1;
	      }
	    b->cell_vec[info.out_cell] = out;
	    break;
	  }
	default:
	  return eb_decline (b, "unsupported program step");
	}
    }
  while (b->n_pending > 0)
    {
      rc = eb_emit (b, EB_OP_MASK_POP, -1, -1, 0, DB_TYPE_NULL, NULL);
      if (rc != NO_ERROR)
	{
	  return rc;
	}
      b->n_pending--;
    }
  return NO_ERROR;
}

/* ---------------------------------------------------------------------------------------- */
/* a fused aggregate operand tree (REGU_VARIABLE_AGG_OPERAND, fetch_agg_expr_eval_* in fetch.c):
 * the same walk, each leaf a vector and each operator a step of the tree's type group */

static int
eb_group_of (const REGU_VARIABLE * regu)
{
  if (regu->domain == NULL)
    {
      return 0;
    }
  switch (TP_DOMAIN_TYPE (regu->domain))
    {
    case DB_TYPE_NUMERIC:
      return EB_GROUP_NUMERIC;
    case DB_TYPE_SHORT:
    case DB_TYPE_INTEGER:
    case DB_TYPE_BIGINT:
      return EB_GROUP_INT;
    case DB_TYPE_DOUBLE:
      return EB_GROUP_DOUBLE;
    default:
      return 0;
    }
}

static int
eb_fused_leaf (EB_BUILD * b, const REGU_VARIABLE * regu, int group, bool wrapped, int *out_vec)
{
  EXPR_BATCH_PLAN *plan = b->plan;
  int vec = -1;

  if (regu->type == TYPE_CONSTANT && regu->xasl == NULL)
    {
      ATTR_ID attrid;
      HEAP_CACHE_ATTRINFO *attr_cache;

      if (!eb_slot_lookup (b, regu->value.dbvalptr, &attrid, &attr_cache))
	{
	  return eb_decline (b, "operand leaf not a scan column");
	}
      vec = eb_new_col_vec (b, attr_cache, attrid);
      if (vec < 0)
	{
	  return EXPR_BATCH_FALLBACK;
	}
    }
  else if (regu->type == TYPE_DBVAL || regu->type == TYPE_POS_VALUE)
    {
      int etype;
      const DB_VALUE *v = expr_raw_const_value (regu, b->in->vd);

      if (v == NULL || DB_IS_NULL (v) || !eb_etype_of (DB_VALUE_DOMAIN_TYPE (v), &etype))
	{
	  return eb_decline (b, "unsupported operand literal");
	}
      vec = eb_new_scalar_vec (b, etype, DB_VALUE_DOMAIN_TYPE (v), v, NULL,
			       (etype == EB_NUM) ? EB_SC_NUMERIC_FROM_DBV : EB_SC_EXACT);
      if (vec < 0)
	{
	  return ER_FAILED;
	}
    }
  else
    {
      return eb_decline (b, "unreadable operand leaf");
    }

  /* the leaf's own type must be what the group's loader accepts */
  switch (group)
    {
    case EB_GROUP_NUMERIC:
      if (wrapped)
	{
	  /* an integer wrapped for a NUMERIC operator: numeric_agg_expr_from_int_dbv () */
	  if (plan->vecs[vec].etype != EB_I64 || plan->vecs[vec].dbtype == DB_TYPE_DATE)
	    {
	      return eb_decline (b, "NUMERIC wrap over non-integer");
	    }
	  return eb_emit (b, EB_OP_INT2NUM, vec, -1, EB_NUM, DB_TYPE_NUMERIC, out_vec);
	}
      if (!EB_IS_NUM (plan->vecs[vec].etype))
	{
	  return eb_decline (b, "non-NUMERIC leaf in NUMERIC tree");
	}
      *out_vec = vec;
      return NO_ERROR;
    case EB_GROUP_INT:
      if (plan->vecs[vec].etype != EB_I64 || plan->vecs[vec].dbtype == DB_TYPE_DATE)
	{
	  return eb_decline (b, "non-integer leaf in integer tree");
	}
      *out_vec = vec;
      return NO_ERROR;
    default:
      if (plan->vecs[vec].etype == EB_F64)
	{
	  *out_vec = vec;
	  return NO_ERROR;
	}
      if (plan->vecs[vec].etype == EB_I64 && plan->vecs[vec].dbtype != DB_TYPE_DATE)
	{
	  return eb_emit (b, EB_OP_I2F, vec, -1, EB_F64, DB_TYPE_DOUBLE, out_vec);
	}
      return eb_decline (b, "leaf not widenable to DOUBLE");
    }
}

static int
eb_fused_tree (EB_BUILD * b, const REGU_VARIABLE * regu, int group, int *out_vec)
{
  const ARITH_TYPE *arith;
  int left, right, rc, op, etype;
  DB_TYPE result_type;

  if (regu->type != TYPE_INARITH)
    {
      return eb_fused_leaf (b, regu, group, false, out_vec);
    }
  arith = regu->value.arithptr;
  if (arith == NULL)
    {
      return eb_decline (b, "operand node without operator");
    }
  if (arith->opcode == T_CAST_WRAP)
    {
      if (arith->rightptr == NULL)
	{
	  return eb_decline (b, "wrap without source");
	}
      return eb_fused_leaf (b, arith->rightptr, group, true, out_vec);
    }
  switch (arith->opcode)
    {
    case T_ADD:
      op = EB_OP_ADD;
      break;
    case T_SUB:
      op = EB_OP_SUB;
      break;
    case T_MUL:
      op = EB_OP_MUL;
      break;
    case T_MOD:
      if (group != EB_GROUP_INT)
	{
	  return eb_decline (b, "unsupported operator");
	}
      op = EB_OP_MOD;
      break;
    default:
      /* division: the zero test and the rounding are the row path's */
      return eb_decline (b, "unsupported operator");
    }
  rc = eb_fused_tree (b, arith->leftptr, group, &left);
  if (rc != NO_ERROR)
    {
      return rc;
    }
  rc = eb_fused_tree (b, arith->rightptr, group, &right);
  if (rc != NO_ERROR)
    {
      return rc;
    }
  switch (group)
    {
    case EB_GROUP_INT:
      etype = EB_I64;
      result_type = TP_DOMAIN_TYPE (regu->domain);	/* each operation fits its own domain (fetch_agg_expr_eval_int) */
      break;
    case EB_GROUP_DOUBLE:
      etype = EB_F64;
      result_type = DB_TYPE_DOUBLE;
      break;
    default:
      etype = EB_NUM;
      result_type = DB_TYPE_NUMERIC;
      break;
    }
  return eb_emit (b, op, left, right, etype, result_type, out_vec);
}

/* ---------------------------------------------------------------------------------------- */
/* the aggregates */

/*
 * eb_minmax_operand_ok () - whether the batch picks a MIN/MAX's extreme from this operand vector
 *   return: NO_ERROR, or EXPR_BATCH_FALLBACK (eb_decline ())
 *   b(in): the build
 *   agg(in): the MIN or MAX
 *   vec(in): its operand vector
 *   list_dom(in): a hash GROUP BY's list column domain of the operand, or NULL
 */
static int
eb_minmax_operand_ok (EB_BUILD * b, const AGGREGATE_TYPE * agg, int vec, const TP_DOMAIN * list_dom)
{
  EXPR_BATCH_PLAN *plan = b->plan;
  const EB_VEC *v = &plan->vecs[vec];
  const TP_DOMAIN *acc_dom = agg->accumulator_domain.value_dom;
  EB_COL *col;

  switch (v->dbtype)
    {
    case DB_TYPE_SHORT:
    case DB_TYPE_INTEGER:
    case DB_TYPE_BIGINT:
    case DB_TYPE_DATE:
      return NO_ERROR;
    case DB_TYPE_NUMERIC:
      /* a literal packs as a floating NUMERIC, not in the domain the row path's value carries */
      if (EB_IS_NUM (v->etype) && v->kind != EB_VK_SCALAR && acc_dom != NULL
	  && TP_DOMAIN_TYPE (acc_dom) == DB_TYPE_NUMERIC)
	{
	  return NO_ERROR;
	}
      break;
    case DB_TYPE_CHAR:
    case DB_TYPE_VARCHAR:
      if (v->etype != EB_STR || v->kind != EB_VK_PTR || acc_dom == NULL || agg->accumulator_domain.first_conv != NULL)
	{
	  break;
	}
      col = &plan->cols[v->col];
      if (TP_DOMAIN_TYPE (acc_dom) == (DB_TYPE) col->type && acc_dom->collation_id == col->collation
	  && TP_DOMAIN_CODESET (acc_dom) == col->codeset
	  && (list_dom == NULL || (list_dom->collation_id == col->collation
				   && TP_DOMAIN_CODESET (list_dom) == col->codeset))
	  && eb_str_eq_kind (col) != EB_STR_EQ_COLL)
	{
	  col->agg_read = 1;
	  return NO_ERROR;
	}
      break;
    default:
      break;
    }
  return eb_decline (b, "unsupported MIN/MAX operand type");
}

static int
eb_build_aggs (THREAD_ENTRY * thread_p, EB_BUILD * b)
{
  EXPR_BATCH_PLAN *plan = b->plan;
  AGGREGATE_TYPE *agg_list = b->in->agg_list, *agg;
  int n = 0, ord, rc;
  int depth_budget = prm_get_integer_value (PRM_ID_MAX_RECURSION_SQL_DEPTH);

  for (agg = agg_list; agg != NULL; agg = agg->next)
    {
      n++;
    }
  if (n == 0)
    {
      return eb_decline (b, "no aggregate");
    }
  plan->aggs = (EB_AGG *) db_private_alloc (b->thread_p, sizeof (EB_AGG) * n);
  if (plan->aggs == NULL)
    {
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  plan->n_aggs = n;
  if (b->in->gby != NULL)
    {
      return eb_build_gby (b);
    }
  if (agg_list->operand_prog_state == 1)
    {
      plan->prog = (EXPR_PROG *) agg_list->operand_prog;
      rc = eb_build_program (b);
      if (rc != NO_ERROR)
	{
	  return rc;
	}
    }

  for (agg = agg_list, ord = 0; agg != NULL; agg = agg->next, ord++)
    {
      EB_AGG *a = &plan->aggs[ord];
      const REGU_VARIABLE *operand;
      int vec = -1, root;

      a->func = (unsigned char) agg->function;
      a->vec = -1;
      a->covered = 0;
      if (agg->accumulator.shared_from > 0)
	{
	  /* reads another node's accumulator at finalize: nothing to accumulate */
	  continue;
	}
      /* an aggregate the statistics or an index answered before the scan (is_answered) is
       * still planned: the serial consumer skips it, the parallel worker counts it as its
       * row path does (the coordinator takes the workers' sums), so the consumer decides */
      if (agg->flag.min_max_optimized || agg->option == Q_DISTINCT || agg->sort_list != NULL)
	{
	  return eb_decline (b, "DISTINCT, ordered or index MIN/MAX aggregate");
	}
      switch (agg->function)
	{
	case PT_COUNT_STAR:
	  a->covered = 1;
	  continue;
	case PT_COUNT:
	case PT_SUM:
	case PT_AVG:
	case PT_MIN:
	case PT_MAX:
	  break;
	default:
	  return eb_decline (b, "unsupported aggregate function");
	}
      if (agg->operands == NULL || agg->operands->next != NULL)
	{
	  return eb_decline (b, "aggregate with operand list");
	}
      operand = &agg->operands->value;
      root = (plan->prog != NULL
	      && agg->operand_prog_base >= 0) ? agg_list->operand_prog_idx[agg->operand_prog_base] : -1;
      if (root >= 0)
	{
	  vec = eb_program_cell_vec (b, plan->prog->root_cells[root]);
	  if (vec < 0)
	    {
	      return eb_decline (b, "untranslated program root");
	    }
	  if (plan->vecs[vec].dbtype == DB_TYPE_UNKNOWN)
	    {
	      return eb_decline (b, "untyped program root");
	    }
	}
      else if (operand->type == TYPE_CONSTANT && operand->xasl == NULL)
	{
	  ATTR_ID attrid;
	  HEAP_CACHE_ATTRINFO *attr_cache;

	  if (!eb_slot_lookup (b, operand->value.dbvalptr, &attrid, &attr_cache))
	    {
	      return eb_decline (b, "operand not a scan column");
	    }
	  b->allow_str = (agg->function == PT_MIN || agg->function == PT_MAX);
	  vec = eb_new_col_vec (b, attr_cache, attrid);
	  b->allow_str = false;
	  if (vec < 0)
	    {
	      return EXPR_BATCH_FALLBACK;
	    }
	}
      else if (operand->type == TYPE_DBVAL)
	{
	  int etype;

	  if (DB_IS_NULL (&operand->value.dbval) || !eb_etype_of (DB_VALUE_DOMAIN_TYPE (&operand->value.dbval), &etype))
	    {
	      return eb_decline (b, "unsupported operand literal");
	    }
	  vec = eb_new_scalar_vec (b, etype, DB_VALUE_DOMAIN_TYPE (&operand->value.dbval), &operand->value.dbval, NULL,
				   (etype == EB_NUM) ? EB_SC_NUMERIC_FROM_DBV : EB_SC_EXACT);
	  if (vec < 0)
	    {
	      return ER_FAILED;
	    }
	}
      else if (operand->type == TYPE_POS_VALUE)
	{
	  /* a host variable: one value of its compiled domain for the execution (CBRD-27583), read when the page
	   * starts as a literal is; a NULL one leaves every row's operand NULL */
	  const DB_VALUE *hv = expr_raw_const_value (operand, b->in->vd);
	  const DB_TYPE type = (operand->domain != NULL) ? TP_DOMAIN_TYPE (operand->domain) : DB_TYPE_UNKNOWN;
	  int etype;

	  if (hv == NULL || !eb_etype_of (type, &etype))
	    {
	      return eb_decline (b, "unsupported host variable operand");
	    }
	  vec = eb_new_scalar_vec (b, etype, type, hv, NULL, (etype == EB_NUM) ? EB_SC_NUMERIC_FROM_DBV : EB_SC_EXACT);
	  if (vec < 0)
	    {
	      return ER_FAILED;
	    }
	}
      else if (operand->type == TYPE_INARITH && REGU_VARIABLE_IS_FLAGED (operand, REGU_VARIABLE_AGG_OPERAND)
	       && fetch_is_agg_expr_shape (operand, depth_budget) && eb_group_of (operand) != 0)
	{
	  rc = eb_fused_tree (b, operand, eb_group_of (operand), &vec);
	  if (rc != NO_ERROR)
	    {
	      return rc;
	    }
	}
      else
	{
	  return eb_decline (b, "unsupported operand");
	}

      /* what the accumulator takes from this vector */
      switch (agg->function)
	{
	case PT_SUM:
	case PT_AVG:
	  /* the node planned the word accumulator for its argument's type (accumulator_takes), which the vector's
	   * values are of: the row path then adds every value, the first one included, in that accumulator */
	  if (!SUM_ACC_IS_AGG_SUPPORTED_TYPE (plan->vecs[vec].dbtype) || !agg->accumulator_domain.accumulator_takes
	      || sum_acc_agg_sum_type_for ((DB_TYPE) plan->vecs[vec].dbtype) !=
	      sum_acc_agg_sum_type_for (agg->opr_dbtype))
	    {
	      return eb_decline (b, "unsupported SUM/AVG operand type");
	    }
	  break;
	case PT_MIN:
	case PT_MAX:
	  if (eb_minmax_operand_ok (b, agg, vec, NULL) != NO_ERROR)
	    {
	      return EXPR_BATCH_FALLBACK;
	    }
	  break;
	default:
	  break;
	}
      a->vec = vec;
      a->covered = 1;
    }
  return NO_ERROR;
}

/* The program steps a set of root cells depends on, walking back from the roots: a step whose cell is
 * needed is needed, and so are the cells it reads; a lazy-right-side jump is needed when a needed step lies
 * in the range it skips.  A projection's program also computes columns the aggregates never read. */
static bool *
eb_program_needed (THREAD_ENTRY * thread_p, const EXPR_PROG * prog, const int *roots, int n_roots)
{
  bool *cell = (bool *) db_private_alloc (thread_p, MAX (1, prog->n_cells) * sizeof (bool));
  bool *step = (bool *) db_private_alloc (thread_p, MAX (1, prog->n_steps) * sizeof (bool));
  int i, k;

  if (cell == NULL || step == NULL)
    {
      db_private_free_and_init (thread_p, cell);
      db_private_free_and_init (thread_p, step);
      return NULL;
    }
  memset (cell, 0, MAX (1, prog->n_cells) * sizeof (bool));
  memset (step, 0, MAX (1, prog->n_steps) * sizeof (bool));
  for (i = 0; i < n_roots; i++)
    {
      if (roots[i] >= 0 && roots[i] < prog->n_cells)
	{
	  cell[roots[i]] = true;
	}
    }
  for (i = prog->n_steps - 1; i >= 0; i--)
    {
      EXPR_STEP_INFO info;

      expr_prog_step_info (prog, i, &info);
      if (info.cls == EXPR_STEP_JUMP_NULL_ARITH)
	{
	  for (k = i + 1; k < info.jump_to && k < prog->n_steps; k++)
	    {
	      if (step[k])
		{
		  step[i] = true;
		  break;
		}
	    }
	}
      else if (info.out_cell >= 0 && info.out_cell < prog->n_cells && cell[info.out_cell])
	{
	  step[i] = true;
	}
      if (step[i])
	{
	  if (info.arg1_cell >= 0 && info.arg1_cell < prog->n_cells)
	    {
	      cell[info.arg1_cell] = true;
	    }
	  if (info.arg2_cell >= 0 && info.arg2_cell < prog->n_cells)
	    {
	      cell[info.arg2_cell] = true;
	    }
	}
    }
  db_private_free_and_init (thread_p, cell);
  return step;
}

/* A hash GROUP BY's plan: its key columns, and its aggregates' operands as the projection computes them
 * (the program's roots, or plain columns), each cast into its list column's domain (EB_OP_NUM_CAST for a
 * NUMERIC whose scale differs; any other type must already be the domain's). */
static int
eb_build_gby (EB_BUILD * b)
{
  EXPR_BATCH_PLAN *plan = b->plan;
  const EXPR_BATCH_GBY_MAP *g = b->in->gby;
  AGGREGATE_TYPE *agg;
  int ord, rc, k;

  if (g->n_aggs != plan->n_aggs || g->n_keys <= 0)
    {
      return eb_decline (b, "unmappable GROUP BY");
    }

  /* the key columns: their bytes only */
  plan->keys = (EB_KEY *) db_private_alloc (b->thread_p, sizeof (EB_KEY) * g->n_keys);
  if (plan->keys == NULL)
    {
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  memset (plan->keys, 0, sizeof (EB_KEY) * g->n_keys);
  plan->n_keys = g->n_keys;
  plan->reprs[0].keys = (EB_LOC *) db_private_alloc (b->thread_p, sizeof (EB_LOC) * g->n_keys);
  if (plan->reprs[0].keys == NULL)
    {
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  memset (plan->reprs[0].keys, 0, sizeof (EB_LOC) * g->n_keys);
  for (k = 0; k < g->n_keys; k++)
    {
      HEAP_RAW_LOCATOR loc;
      ATTR_ID attrid;
      HEAP_CACHE_ATTRINFO *attr_cache;
      int size = 0;

      if (g->key_slot[k] == NULL || !eb_slot_lookup (b, g->key_slot[k], &attrid, &attr_cache)
	  || heap_attrinfo_raw_key_locator (attr_cache, attrid, &loc, &size) != NO_ERROR)
	{
	  return eb_decline (b, "GROUP BY key not a scan column");
	}
      if (plan->repid_set && (plan->repid != loc.repid || !OID_EQ (&plan->class_oid, &attr_cache->class_oid)))
	{
	  return eb_decline (b, "attribute caches disagree");
	}
      plan->repid = loc.repid;
      plan->n_variable = loc.n_variable;
      plan->fixed_length = loc.fixed_length;
      plan->repid_set = true;
      COPY_OID (&plan->class_oid, &attr_cache->class_oid);
      plan->keys[k].attrid = attrid;
      plan->keys[k].is_fixed = loc.is_fixed;
      plan->keys[k].size = size;
      plan->keys[k].type = (unsigned char) loc.type;
      plan->keys[k].precision = loc.precision;
      plan->keys[k].scale = loc.scale;
      plan->keys[k].collation = loc.collation;
      plan->keys[k].codeset = loc.codeset;
      plan->reprs[0].keys[k].location = loc.location;
      plan->reprs[0].keys[k].position = loc.position;
      plan->reprs[0].keys[k].size = size;
    }

  /* the projection program, as far as the aggregates read it */
  if (g->proj_prog != NULL)
    {
      const EXPR_PROG *prog = (const EXPR_PROG *) g->proj_prog;
      int *roots = (int *) db_private_alloc (b->thread_p, sizeof (int) * MAX (1, g->n_aggs));

      if (roots == NULL)
	{
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
      for (k = 0; k < g->n_aggs; k++)
	{
	  roots[k] = (g->agg_root[k] >= 0) ? prog->root_cells[g->agg_root[k]] : -1;
	}
      b->step_needed = eb_program_needed (b->thread_p, prog, roots, g->n_aggs);
      db_private_free_and_init (b->thread_p, roots);
      if (b->step_needed == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (bool) * prog->n_steps);
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
      plan->prog = (EXPR_PROG *) prog;
      rc = eb_build_program (b);
      if (rc != NO_ERROR)
	{
	  return rc;
	}
    }

  for (agg = b->in->agg_list, ord = 0; agg != NULL; agg = agg->next, ord++)
    {
      EB_AGG *a = &plan->aggs[ord];
      const TP_DOMAIN *dom = g->agg_domain[ord];
      int vec = -1;

      a->func = (unsigned char) agg->function;
      a->vec = -1;
      a->covered = 0;
      if (agg->accumulator.shared_from > 0)
	{
	  continue;
	}
      if (agg->option == Q_DISTINCT || agg->sort_list != NULL)
	{
	  return eb_decline (b, "DISTINCT or ordered aggregate");
	}
      switch (agg->function)
	{
	case PT_COUNT_STAR:
	  a->covered = 1;
	  continue;
	case PT_COUNT:
	case PT_SUM:
	case PT_AVG:
	case PT_MIN:
	case PT_MAX:
	  break;
	default:
	  return eb_decline (b, "unsupported aggregate function");
	}
      if (g->agg_root[ord] >= 0 && plan->prog != NULL)
	{
	  vec = eb_program_cell_vec (b, plan->prog->root_cells[g->agg_root[ord]]);
	}
      else if (g->agg_slot[ord] != NULL)
	{
	  ATTR_ID attrid;
	  HEAP_CACHE_ATTRINFO *attr_cache;

	  if (!eb_slot_lookup (b, g->agg_slot[ord], &attrid, &attr_cache))
	    {
	      return eb_decline (b, "aggregate column not a scan column");
	    }
	  b->allow_str = (agg->function == PT_MIN || agg->function == PT_MAX);
	  vec = eb_new_col_vec (b, attr_cache, attrid);
	  b->allow_str = false;
	}
      if (vec < 0 || plan->vecs[vec].dbtype == DB_TYPE_UNKNOWN || dom == NULL)
	{
	  return eb_decline (b, "unsupported aggregate column");
	}
      if (TP_DOMAIN_TYPE (dom) != (DB_TYPE) plan->vecs[vec].dbtype)
	{
	  return eb_decline (b, "aggregate column cast by tuple");
	}
      if (EB_IS_NUM (plan->vecs[vec].etype))
	{
	  int out;

	  if (dom->precision <= 0 || dom->precision > DB_MAX_NUMERIC_PRECISION)
	    {
	      return eb_decline (b, "unbounded NUMERIC aggregate column");
	    }
	  if (dom->precision < DB_DEFAULT_NUMERIC_PRECISION
	      && !(plan->vecs[vec].kind == EB_VK_COL && plan->vsrc[vec].precision == dom->precision
		   && plan->vsrc[vec].scale == dom->scale))
	    {
	      /* the tuple takes the value cast into the column's (precision, scale) */
	      rc = eb_emit (b, EB_OP_NUM_CAST, vec, -1, EB_NUM, DB_TYPE_NUMERIC, &out);
	      if (rc != NO_ERROR)
		{
		  return rc;
		}
	      plan->vsrc[out].precision = (short) dom->precision;
	      plan->vsrc[out].scale = (short) dom->scale;
	      plan->vsrc[out].packed_domain = 1;
	      vec = out;
	    }
	}
      switch (agg->function)
	{
	case PT_SUM:
	case PT_AVG:
	  /* the node planned the word accumulator for its argument's type (accumulator_takes), which the vector's
	   * values are of: the row path then adds every value, the first one included, in that accumulator */
	  if (!SUM_ACC_IS_AGG_SUPPORTED_TYPE (plan->vecs[vec].dbtype) || !agg->accumulator_domain.accumulator_takes
	      || sum_acc_agg_sum_type_for ((DB_TYPE) plan->vecs[vec].dbtype) !=
	      sum_acc_agg_sum_type_for (agg->opr_dbtype))
	    {
	      return eb_decline (b, "unsupported SUM/AVG operand type");
	    }
	  break;
	case PT_MIN:
	case PT_MAX:
	  if (eb_minmax_operand_ok (b, agg, vec, dom) != NO_ERROR)
	    {
	      return EXPR_BATCH_FALLBACK;
	    }
	  break;
	default:
	  break;
	}
      a->vec = vec;
      a->covered = 1;
    }
  return NO_ERROR;
}

int
expr_batch_key_bytes (const EXPR_BATCH_PLAN * plan, const EXPR_BATCH * batch, int r, unsigned char *buf, int cap)
{
  const HEAP_REC_LAYOUT *lay = &batch->layout[r];
  const EB_LOC *locs = plan->reprs[batch->repr_ix[r]].keys;
  int k, n = 0;

  for (k = 0; k < plan->n_keys; k++)
    {
      const EB_KEY *key = &plan->keys[k];
      const EB_LOC *loc = &locs[k];
      const char *p;
      int len;

      if (key->is_fixed)
	{
	  if (lay->bound_bits != NULL && !OR_GET_BOUND_BIT (lay->bound_bits, loc->position))
	    {
	      p = NULL;
	      len = 0;
	    }
	  else
	    {
	      p = lay->fixed_base + loc->location;
	      len = loc->size;
	    }
	}
      else
	{
	  int this_off = OR_VAR_TABLE_ELEMENT_OFFSET_INTERNAL (lay->var_table, loc->location, lay->offset_size);
	  int next_off = OR_VAR_TABLE_ELEMENT_OFFSET_INTERNAL (lay->var_table, loc->location + 1, lay->offset_size);

	  len = next_off - this_off;
	  p = (len > 0) ? lay->var_table + this_off : NULL;
	}
      if (n + 1 + (int) sizeof (int) + len > cap)
	{
	  return -1;
	}
      buf[n++] = (p != NULL) ? 1 : 0;
      memcpy (buf + n, &len, sizeof (int));
      n += (int) sizeof (int);
      if (p != NULL)
	{
	  memcpy (buf + n, p, len);
	  n += len;
	}
    }
  return n;
}

/* ---------------------------------------------------------------------------------------- */

EXPR_BATCH_PLAN *
expr_batch_plan_build (THREAD_ENTRY * thread_p, const EXPR_BATCH_INPUTS * in, const char **why_not)
{
  EB_BUILD b;
  EXPR_BATCH_PLAN *plan;
  int rc, i, d;

  *why_not = NULL;
  memset (&b, 0, sizeof (b));
  b.thread_p = thread_p;
  b.in = in;
  if (!in->is_peeking)
    {
      *why_not = "records copied, not peeked";
      return NULL;
    }
  if (in->agg_list == NULL && !in->has_filter && (in->rtf_list == NULL || in->rtf_list->count <= 0) && in->proj == NULL)
    {
      *why_not = "no filter or aggregate";
      return NULL;
    }
  if (in->agg_list == NULL && !in->has_filter && (in->rtf_list == NULL || in->rtf_list->count <= 0)
      && in->hbuild == NULL && in->proj->eval_prog_state != 1)
    {
      /* a plain "SELECT columns" scan: the check of what a projection gains from, below, turns it down in any case */
      *why_not = "no vectorizable filter term";
      return NULL;
    }
  plan = (EXPR_BATCH_PLAN *) db_private_alloc (thread_p, sizeof (EXPR_BATCH_PLAN));
  if (plan == NULL)
    {
      *why_not = "out of memory";
      return NULL;
    }
  memset (plan, 0, sizeof (*plan));
  b.plan = plan;

  rc = eb_build_slot_map (&b);
  if (rc == NO_ERROR)
    {
      rc = eb_build_filter (&b);
    }
  if (rc == NO_ERROR)
    {
      rc = eb_build_rtf_leaf (&b);
    }
  if (rc == NO_ERROR)
    {
      rc = eb_build_shared (&b);
    }
  if (rc == NO_ERROR && in->agg_list != NULL)
    {
      rc = eb_build_aggs (thread_p, &b);
    }
  else if (rc == NO_ERROR && in->proj != NULL)
    {
      rc = eb_build_proj (&b);
      if (rc == NO_ERROR && in->hbuild != NULL)
	{
	  rc = eb_build_hbuild (&b);
	}
    }
  if (rc == NO_ERROR)
    {
      /* the row path's programs fail with ER_MAX_RECURSION_SQL_DEPTH when the thread's frames and their deepest
       * node pass max_recursion_sql_depth (expr_ctx_arm_depth ()); the batch does not count frames, so it leaves
       * such a scan to them */
      int depth = MAX (expr_scan_pred_max_level (in->scan_pred_compiled), plan->prog ? plan->prog->max_level : 0);

      if (depth > 0
	  && thread_get_recursion_depth (thread_p) + depth - 1 > prm_get_integer_value (PRM_ID_MAX_RECURSION_SQL_DEPTH))
	{
	  rc = eb_decline (&b, "recursion depth limit");
	}
    }
  if (rc == NO_ERROR && in->agg_list == NULL && !plan->hbuild_direct && plan->n_raw_kids == 0 && plan->n_rtfs == 0
      && plan->proj_prog == NULL)
    {
      /* a projection gains from a filter term the batch runs as arrays -- a raw leaf, or the runtime filter's
       * lookup (eb_build_rtf_leaf ()), whose dropped rows leave before any column but the key is read -- or from
       * its program run as vectors; a direct HASHBUILD_PROC also gains without a filter by hashing and packing
       * build tuples straight from vectors */
      rc = eb_decline (&b, "no vectorizable filter term");
    }
  if (rc == NO_ERROR && !plan->hbuild_direct && plan->n_cols == 0 && plan->n_kids > 0 && plan->n_shared_used == 0
      && plan->n_proj_vec == 0)
    {
      /* a filter of ROW terms only, no value of it read as a vector: nothing for the batch to do per page */
      rc = eb_decline (&b, "no column to decode");
    }
  if (rc == NO_ERROR)
    {
      eb_choose_pointed (plan);
    }
  if (rc == NO_ERROR)
    {
      /* the scalars' one element each; the per-chunk arrays come with the batch
       * (expr_batch_init ()), the masks as deep as the steps reach */
      for (i = 0; i < plan->n_vecs && rc == NO_ERROR; i++)
	{
	  EB_VEC *v = &plan->vecs[i];

	  if (v->kind != EB_VK_SCALAR)
	    {
	      continue;
	    }
	  v->data = eb_arena_alloc (plan, (size_t) eb_elem_size (v->etype));
	  v->isnull = (unsigned char *) eb_arena_alloc (plan, 1);
	  if (v->data == NULL || v->isnull == NULL)
	    {
	      rc = ER_OUT_OF_VIRTUAL_MEMORY;
	    }
	}
      for (i = 0, d = 0; i < plan->n_steps; i++)
	{
	  if (plan->steps[i].op == EB_OP_MASK_PUSH)
	    {
	      d++;
	      plan->n_masks = MAX (plan->n_masks, d);
	    }
	  else if (plan->steps[i].op == EB_OP_MASK_POP)
	    {
	      d--;
	    }
	}
    }
  if (rc == NO_ERROR && plan->repid_set)
    {
      /* the representation the plan was built from: entry 0, its column locators the build's array */
      plan->reprs[0].repid = plan->repid;
      plan->reprs[0].n_variable = plan->n_variable;
      plan->reprs[0].fixed_length = plan->fixed_length;
      plan->reprs[0].cols = b.col_loc;
      b.col_loc = NULL;
      plan->repids[0] = plan->repid;
      plan->n_reprs = 1;
    }
  else if (rc == NO_ERROR)
    {
      /* no column or key to decode, yet the scan's attribute caches may read the rows (a projection): collected only
       * from the representation they hold and those learned, so that reading a row fetches none (the fetch may let
       * the page the rows point into go, CBRD-29127) */
      const HEAP_CACHE_ATTRINFO *ac = (in->pred_attr_cache != NULL && in->pred_attr_cache->num_values != -1)
	? in->pred_attr_cache : in->rest_attr_cache;

      if (ac != NULL && ac->num_values != -1 && ac->last_classrepr != NULL)
	{
	  plan->reprs[0].repid = ac->last_classrepr->id;
	  plan->reprs[0].n_variable = ac->last_classrepr->n_variable;
	  plan->reprs[0].fixed_length = ac->last_classrepr->fixed_length;
	  plan->repids[0] = ac->last_classrepr->id;
	  plan->n_reprs = 1;
	  COPY_OID (&plan->class_oid, &ac->class_oid);
	}
    }
  db_private_free_and_init (thread_p, b.slots);
  db_private_free_and_init (thread_p, b.cell_vec);
  db_private_free_and_init (thread_p, b.col_loc);
  db_private_free_and_init (thread_p, b.step_needed);
  if (rc != NO_ERROR)
    {
      *why_not = (b.why_not != NULL) ? b.why_not : ((rc == EXPR_BATCH_FALLBACK) ? "declined" : "error");
      expr_batch_plan_free (thread_p, plan);
      return NULL;
    }
  return plan;
}

/* the plan and its arrays are the scan's thread's (its private heap): freed by the thread that built them */
void
expr_batch_plan_free (THREAD_ENTRY * thread_p, EXPR_BATCH_PLAN * plan)
{
  int i;

  if (plan == NULL)
    {
      return;
    }
  if (plan->arena != 0)
    {
      db_destroy_ostk_heap (plan->arena);
      plan->arena = 0;
    }
  for (i = 0; i < EB_MAX_REPRS; i++)
    {
      db_private_free_and_init (thread_p, plan->reprs[i].cols);
      db_private_free_and_init (thread_p, plan->reprs[i].keys);
      if (plan->reprs[i].rep != NULL)
	{
	  heap_classrepr_free_and_init (plan->reprs[i].rep, &plan->reprs[i].idx_incache);
	}
    }
  db_private_free_and_init (thread_p, plan->vecs);
  db_private_free_and_init (thread_p, plan->vsrc);
  db_private_free_and_init (thread_p, plan->lsrc);
  db_private_free_and_init (thread_p, plan->cols);
  db_private_free_and_init (thread_p, plan->steps);
  db_private_free_and_init (thread_p, plan->leaves);
  db_private_free_and_init (thread_p, plan->kid_leaf);
  db_private_free_and_init (thread_p, plan->aggs);
  db_private_free_and_init (thread_p, plan->keys);
  db_private_free_and_init (thread_p, plan->shared);
  db_private_free_and_init (thread_p, plan->proj);
  db_private_free_and_init (thread_p, plan->hbuild_keys);
  db_private_free_and_init (thread_p, plan->hbuild_cols);
  db_private_free_and_init (thread_p, plan);
}

/* The chunk's arrays: the rows, the selection, every column and step vector (and a NUMERIC
 * step's scale bytes), the UNKNOWN marks and the masks.  As many rows as EXPR_BATCH_CHUNK_BYTES
 * holds at this plan's bytes per row, in whole 8-row steps (an int64 vector's cache line), and no
 * more than a string column's scratch takes (EB_STR_SCRATCH_MAX). */
int
expr_batch_init (EXPR_BATCH_PLAN * plan, EXPR_BATCH * batch)
{
  EXPR_BATCH_ROW *rows;
  HEAP_REC_LAYOUT *layout;
  unsigned char *repr_ix;
  int *sel;
  size_t per_row;
  int cap, i, d;

  memset (batch, 0, sizeof (*batch));
  per_row = EB_ROW_BASE_BYTES + (size_t) plan->n_masks;
  for (i = 0; i < plan->n_vecs; i++)
    {
      const EB_VEC *v = &plan->vecs[i];

      if (v->kind != EB_VK_SCALAR && v->kind != EB_VK_PTR)
	{
	  per_row += (size_t) eb_elem_size (v->etype) + 1 + ((v->kind == EB_VK_SLOT && EB_IS_NUM (v->etype)) ? 2 : 0)
	    + ((v->kind == EB_VK_SHARED && EB_IS_NUM (v->etype)) ? 3 : 0);
	}
    }
  for (i = 0; i < plan->n_cols; i++)
    {
      per_row += plan->cols[i].agg_read ? sizeof (const char *) + sizeof (int) : 0;
    }
  cap = eb_cap_of (per_row);
  for (i = 0; i < plan->n_cols; i++)
    {
      if (plan->cols[i].max_bytes > 0)
	{
	  /* a string column's scratch takes a slot of its widest value per row: no more rows than EB_STR_SCRATCH_MAX
	   * holds of them (EB_STR_SCRATCH_ROWS at least, as the build kept only the columns that fit those) */
	  int fit = (int) MIN (EB_STR_SCRATCH_MAX / (size_t) plan->cols[i].max_bytes, (size_t) EB_CAP_MAX);

	  cap = MIN (cap, MAX (8, fit & ~7));
	}
    }
  rows = (EXPR_BATCH_ROW *) eb_arena_alloc (plan, sizeof (EXPR_BATCH_ROW) * cap);
  sel = (int *) eb_arena_alloc (plan, sizeof (int) * cap);
  layout = (HEAP_REC_LAYOUT *) eb_arena_alloc (plan, sizeof (HEAP_REC_LAYOUT) * cap);
  repr_ix = (unsigned char *) eb_arena_alloc (plan, (size_t) cap);
  if (rows == NULL || sel == NULL || layout == NULL || repr_ix == NULL)
    {
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  for (i = 0; i < plan->n_vecs; i++)
    {
      EB_VEC *v = &plan->vecs[i];
      void *data;
      unsigned char *isnull, *precs = NULL;
      short *scales = NULL;

      if (v->kind == EB_VK_SCALAR || v->kind == EB_VK_PTR)
	{
	  continue;
	}
      data = eb_arena_alloc (plan, (size_t) eb_elem_size (v->etype) * cap);
      isnull = (unsigned char *) eb_arena_alloc (plan, (size_t) cap);
      if ((v->kind == EB_VK_SLOT || v->kind == EB_VK_SHARED) && EB_IS_NUM (v->etype))
	{
	  scales = (short *) eb_arena_alloc (plan, sizeof (short) * (size_t) cap);
	  if (scales == NULL)
	    {
	      return ER_OUT_OF_VIRTUAL_MEMORY;
	    }
	}
      if (v->kind == EB_VK_SHARED && EB_IS_NUM (v->etype))
	{
	  precs = (unsigned char *) eb_arena_alloc (plan, (size_t) cap);
	  if (precs == NULL)
	    {
	      return ER_OUT_OF_VIRTUAL_MEMORY;
	    }
	}
      if (data == NULL || isnull == NULL)
	{
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
      v->data = data;
      v->isnull = isnull;
      v->scales = scales;
      v->precs = precs;
    }
  {
    unsigned char *unk = (unsigned char *) eb_arena_alloc (plan, (size_t) cap);

    if (unk == NULL)
      {
	return ER_OUT_OF_VIRTUAL_MEMORY;
      }
    plan->unk = unk;
    plan->or_sel = (int *) eb_arena_alloc (plan, sizeof (int) * (size_t) cap);
    plan->or_res = (unsigned char *) eb_arena_alloc (plan, (size_t) cap);
    plan->or_unk = (unsigned char *) eb_arena_alloc (plan, (size_t) cap);
    if (plan->or_sel == NULL || plan->or_res == NULL || plan->or_unk == NULL)
      {
	return ER_OUT_OF_VIRTUAL_MEMORY;
      }
  }
  for (d = 0; d < plan->n_masks; d++)
    {
      unsigned char *m = (unsigned char *) eb_arena_alloc (plan, (size_t) cap);

      if (m == NULL)
	{
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
      plan->mask[d] = m;
    }
  for (i = 0; i < plan->n_cols; i++)
    {
      EB_COL *col = &plan->cols[i];

      if (col->max_bytes > 0)
	{
	  /* its slots come with the first compressed value: at the widest value they may take EB_STR_SCRATCH_MAX bytes,
	   * which a scan of a few rows, or one that meets no compressed value, would allocate for nothing */
	  col->scratch = (EB_STR_SCRATCH *) eb_arena_alloc (plan, sizeof (EB_STR_SCRATCH));
	  if (col->scratch == NULL)
	    {
	      return ER_OUT_OF_VIRTUAL_MEMORY;
	    }
	  memset (col->scratch, 0, sizeof (EB_STR_SCRATCH));
	  col->scratch->plan = plan;
	  col->scratch->set = (unsigned char *) eb_arena_alloc (plan, (size_t) cap);
	  if (col->scratch->set == NULL)
	    {
	      return ER_OUT_OF_VIRTUAL_MEMORY;
	    }
	}
      if (col->agg_read)
	{
	  col->agg_str = (const char **) eb_arena_alloc (plan, sizeof (const char *) * (size_t) cap);
	  col->agg_len = (int *) eb_arena_alloc (plan, sizeof (int) * (size_t) cap);
	  if (col->agg_str == NULL || col->agg_len == NULL)
	    {
	      return ER_OUT_OF_VIRTUAL_MEMORY;
	    }
	}
    }
  batch->rows = rows;
  batch->sel = sel;
  batch->layout = layout;
  batch->repr_ix = repr_ix;
  batch->cap = cap;

  plan->cap = cap;
  return NO_ERROR;
}

/* the arrays belong to the plan's arena: nothing to free here */
void
expr_batch_final (EXPR_BATCH * batch)
{
  batch->rows = NULL;
  batch->sel = NULL;
  batch->layout = NULL;
  batch->cap = 0;
  batch->n_rows = 0;
  batch->n_sel = 0;
}

/* ---------------------------------------------------------------------------------------- */
/* per page */

/* a chunk for the row path, and why (the trace's last cause) */
static int
eb_fallback (EXPR_BATCH_PLAN * plan, const char *why)
{
  plan->fallback_why = why;
  return EXPR_BATCH_FALLBACK;
}

/* the scalars: a literal is the same every page, a program cell may change per execution */
static int
eb_load_scalars (EXPR_BATCH_PLAN * plan, int from, int to)
{
  int i;

  for (i = from; i < to; i++)
    {
      EB_VEC *v = &plan->vecs[i];
      const EB_VEC_SRC *vs = &plan->vsrc[i];
      const DB_VALUE *src;

      if (v->kind != EB_VK_SCALAR)
	{
	  continue;
	}
      src = (vs->cell != NULL) ? *vs->cell : vs->value;
      if (src == NULL || DB_IS_NULL (src))
	{
	  v->isnull[0] = 1;
	  continue;
	}
      v->isnull[0] = 0;
      if (vs->conv == EB_SC_NUMERIC_FROM_DBV)
	{
	  NUMERIC_AGG_EXPR_VAL nv;

	  if (!numeric_agg_expr_from_dbv (src, &nv) || !eb_num_put (v, 0, &nv))
	    {
	      return eb_fallback (plan, "scalar NUMERIC too wide");
	    }
	  continue;
	}
      if (vs->conv == EB_SC_SLOT && DB_VALUE_DOMAIN_TYPE (src) != v->dbtype)
	{
	  /* a value-list slot is typed by the value the build saw (eb_program_cell_vec ()) */
	  return eb_fallback (plan, "value-list slot type changed");
	}
      /* any other value is of the type its step or literal was compiled for: a host variable's is its domain's
       * (CBRD-27583), as the row path's expr_k_hostvar () asserts */
      assert (DB_VALUE_DOMAIN_TYPE (src) == v->dbtype);
      switch (v->dbtype)
	{
	case DB_TYPE_SHORT:
	  EB_I64_AT (v, 0) = db_get_short (src);
	  break;
	case DB_TYPE_INTEGER:
	  EB_I64_AT (v, 0) = db_get_int (src);
	  break;
	case DB_TYPE_BIGINT:
	  EB_I64_AT (v, 0) = db_get_bigint (src);
	  break;
	case DB_TYPE_DATE:
	  EB_I64_AT (v, 0) = (int64_t) * db_get_date (src);
	  break;
	case DB_TYPE_FLOAT:
	  EB_F64_AT (v, 0) = (double) db_get_float (src);
	  break;
	case DB_TYPE_DOUBLE:
	  EB_F64_AT (v, 0) = db_get_double (src);
	  break;
	case DB_TYPE_NUMERIC:
	  {
	    NUMERIC_AGG_EXPR_VAL nv;

	    if (!numeric_agg_expr_from_dbv (src, &nv) || !eb_num_put (v, 0, &nv))
	      {
		return eb_fallback (plan, "scalar NUMERIC too wide");
	      }
	    break;
	  }
	default:
	  return eb_fallback (plan, "unsupported scalar type");
	}
    }
  return NO_ERROR;
}

/* the leaf the batch runs filter term kid as, or -1 when the compiled filter runs it per row -- for every scan, or for
 * this one (eb_leaf_runs_per_row ()); a runtime filter's term keeps its code (EB_KID_RTF_BASE) */
STATIC_INLINE int
eb_kid_leaf (const EXPR_BATCH_PLAN * plan, int kid)
{
  int leaf = plan->kid_leaf[kid];

  return (leaf >= 0 && plan->lsrc[leaf].runs_per_row) ? -1 : leaf;
}

/* CBRD-29195: the constant of a leaf fails for this scan: its filter term (the leaf itself, or the OR it is in) runs per
 * row, which computes the constant again on the row that needs it and raises the error there, and the other terms stay in
 * the batch.  A program that shares the constant (eb_build_shared ()) does not read it: a term that needs a value that
 * fails is TRUE for no row, and an OR shares none.  false when the scan has no attribute cache to run a term per row
 * with. */
static bool
eb_leaf_runs_per_row (EXPR_BATCH_PLAN * plan, int leaf)
{
  int i, k, d, total;

  if (plan->pred_attr_cache == NULL)
    {
      return false;
    }
  for (i = 0; i < plan->n_kids; i++)
    {
      int top = plan->kid_leaf[i];

      if (top < 0)
	{
	  continue;
	}
      if (top != leaf)
	{
	  const EB_LEAF *or_leaf = &plan->leaves[top];

	  for (d = 0, total = 0; d < or_leaf->or_n; d++)
	    {
	      total += or_leaf->or_len[d];
	    }
	  for (k = 0; k < total && or_leaf->or_leaf[k] != leaf; k++)
	    {
	      ;
	    }
	  if (k == total)
	    {
	      continue;
	    }
	}
      plan->lsrc[top].runs_per_row = true;
      return true;
    }
  assert (false);
  return false;
}

static int
eb_load_leaf_constants (EXPR_BATCH_PLAN * plan, THREAD_ENTRY * thread_p, struct val_descr *vd)
{
  int i;

  for (i = 0; i < plan->n_leaves; i++)
    {
      plan->lsrc[i].runs_per_row = false;
    }
  for (i = 0; i < plan->n_leaves; i++)
    {
      EB_LEAF *leaf = &plan->leaves[i];
      const DB_VALUE *k;

      if (plan->lsrc[i].step_end > 0
	  && expr_scan_pred_compute_steps (plan->filter, plan->lsrc[i].step_start, plan->lsrc[i].step_end, thread_p,
					   vd) != NO_ERROR)
	{
	  /* CBRD-28249: the value the row loop computes once per execution failed here, its error discarded: the row
	   * loop computes it again on the row the interpreter would, or on none, and raises the error there */
	  if (eb_leaf_runs_per_row (plan, i))
	    {
	      continue;
	    }
	  return eb_fallback (plan, "filter constant evaluation fails");
	}
      k = (plan->lsrc[i].cell != NULL) ? *plan->lsrc[i].cell : plan->lsrc[i].value;
      leaf->k_null = 0;
      leaf->k_all = 0;
      if (leaf->vec2 >= 0 || leaf->or_n > 0)
	{
	  /* two columns, or an OR (its leaves load themselves): nothing to load */
	  continue;
	}
      if (leaf->k_n > 0)
	{
	  if (eb_load_in_list (plan, leaf) != NO_ERROR)
	    {
	      return EXPR_BATCH_FALLBACK;
	    }
	  continue;
	}
      if (leaf->etype == EB_STR)
	{
	  const EB_COL *col = &plan->cols[leaf->col];

	  if (k == NULL)
	    {
	      return eb_fallback (plan, "filter constant not set");
	    }
	  if (DB_IS_NULL (k))
	    {
	      /* a NULL bound value: the comparison is UNKNOWN for every row (eb_raw_kid_str ()) */
	      leaf->k_null = 1;
	      continue;
	    }
	  if (DB_VALUE_DOMAIN_TYPE (k) != DB_TYPE_VARCHAR && DB_VALUE_DOMAIN_TYPE (k) != DB_TYPE_CHAR)
	    {
	      return eb_fallback (plan, "string filter constant of another type");
	    }
	  if (k->data.ch.info.is_max_string)
	    {
	      /* CBRD-28249: the upper bound of a pattern without a fixed prefix (db_value_domain_max ()): greater than
	       * every string, as mr_cmpval_string () takes it -- "<" and "<=" hold for every non-NULL row, ">" and ">="
	       * for none */
	      if (leaf->like || (leaf->rel_op != R_LT && leaf->rel_op != R_LE && leaf->rel_op != R_GT
				 && leaf->rel_op != R_GE))
		{
		  return eb_fallback (plan, "maximum string not compared by order");
		}
	      leaf->k_all = (leaf->rel_op == R_LT || leaf->rel_op == R_LE) ? EB_ALL_TRUE : EB_ALL_FALSE;
	      continue;
	    }
	  /* the execution's one value, as the column reads it: a literal or a host variable the build checked
	   * (eb_add_str_leaf ()), a value a program cell holds checked here */
	  if (db_get_string_codeset (k) != col->codeset || db_get_string_collation (k) != col->collation)
	    {
	      return eb_fallback (plan, "string filter constant of another collation");
	    }
	  leaf->k_str = db_get_string (k);
	  leaf->k_len = db_get_string_size (k);
	  leaf->ti = eb_str_ti (leaf, k);
	  if (leaf->like)
	    {
	      leaf->like_fn = qstr_like_match_resolve ((INTL_CODESET) col->codeset, col->collation);
	    }
	  else
	    {
	      leaf->eq_kind = eb_str_eq_kind (col);
	    }
	  continue;
	}
      if (k == NULL)
	{
	  return eb_fallback (plan, "filter constant not set");
	}
      if (DB_IS_NULL (k))
	{
	  /* a NULL bound value: the comparison is UNKNOWN for every row (the leaf's prologue) */
	  leaf->k_null = 1;
	  continue;
	}
      if (leaf->etype == EB_NUM)
	{
	  if (eb_num_leaf_constant (leaf, k, plan->vsrc[leaf->vec].scale) != NO_ERROR)
	    {
	      return eb_fallback (plan, "unsupported NUMERIC filter constant");
	    }
	  continue;
	}
      /* the constant is of the leaf's type: a host variable's is its domain's (CBRD-27583), and a precomputed
       * subquery's value was of it when the plan was built (expr_scan_pred_node_raw_info ()); a value of another
       * type -- a precomputed subquery's on a later open, an outer column slot's at run time -- goes to the row
       * path, which compares it as it is */
      if (DB_VALUE_DOMAIN_TYPE (k) != leaf->k_type)
	{
	  return eb_fallback (plan, "filter constant of another type");
	}
      /* the types eb_add_raw_leaf () admits a scalar leaf for; eb_etype_of () is wider (the aggregates) */
      switch (leaf->k_type)
	{
	case DB_TYPE_INTEGER:
	  leaf->k.i = db_get_int (k);
	  break;
	case DB_TYPE_BIGINT:
	  leaf->k.i = db_get_bigint (k);
	  break;
	case DB_TYPE_DATE:
	  leaf->k.i = (int64_t) * db_get_date (k);
	  break;
	case DB_TYPE_DOUBLE:
	  leaf->k.d = db_get_double (k);
	  break;
	default:
	  assert (false);
	  return eb_fallback (plan, "unsupported filter constant type");
	}
    }
  return NO_ERROR;
}

/* A NUMERIC leaf's constant at the column's scale sc.  The comparison the row path makes is
 * exact (numeric_db_value_compare () aligns the scales; an integer constant is coerced to
 * NUMERIC first), and a column value is an integer c at scale sc, below 10^38, so:
 *   - a constant that is 10^38 or more at scale sc has one result for every row;
 *   - a constant of scale sk <= sc is K * 10^(sc - sk), exactly;
 *   - a constant of scale sk > sc is q + f with q = floor (K / 10^(sk - sc)), 0 <= f < 1: when
 *     f = 0 it is q; otherwise no c equals it, c < K is c <= q and c > K is c > q.
 * Every value has one of these answers, the 39 and 40 digits of a quotient included: a constant
 * refused here sends every chunk of the scan to the row path, the other terms with it. */
static int
eb_num_leaf_constant (EB_LEAF * leaf, const DB_VALUE * k, int col_scale)
{
  NUMERIC_AGG_EXPR_VAL nv;
  uint128_t q, r;
  __int128 kv;
  int d;
  bool fits, inexact = false;	/* inexact: f > 0 */

  if (!expr_numeric_cmp_const_ok (k))
    {
      /* a guard: the constant is of the type the plan was compiled for (expr_numeric_cmp_const_ok ()) */
      return EXPR_BATCH_FALLBACK;
    }
  leaf->k_op = leaf->rel_op;
  leaf->k_all = 0;
  fits = (DB_VALUE_DOMAIN_TYPE (k) == DB_TYPE_NUMERIC)
    ? numeric_agg_expr_from_dbv_to_scale (k, col_scale, &nv, &inexact) : numeric_agg_expr_from_int_dbv (k, &nv);
  d = col_scale - nv.scale;
  /* |K| * 10^d >= 10^38; a coefficient that does not fit is above 10^38 by itself, and has d >= 0 */
  if (!fits
      || (d >= 0 && nv.coefficient != 0
	  && (d > NUMERIC_POW10_U128_MAX || nv.coefficient >= numeric_pow10_u128.value[NUMERIC_POW10_U128_MAX - d])))
    {
      switch (leaf->rel_op)
	{
	case R_EQ:
	  leaf->k_all = EB_ALL_FALSE;
	  break;
	case R_NE:
	  leaf->k_all = EB_ALL_TRUE;
	  break;
	case R_LT:
	case R_LE:
	  leaf->k_all = nv.is_negative ? EB_ALL_FALSE : EB_ALL_TRUE;
	  break;
	default:
	  leaf->k_all = nv.is_negative ? EB_ALL_TRUE : EB_ALL_FALSE;
	  break;
	}
      return NO_ERROR;
    }
  if (d >= 0)
    {
      /* no digit below the column's scale but the ones given up on the way to it (d = 0) */
      assert (!inexact || d == 0);
      q = (nv.coefficient == 0) ? 0 : nv.coefficient * numeric_pow10_u128.value[d];
    }
  else
    {
      if (-d > NUMERIC_POW10_U128_MAX)
	{
	  /* the coefficient has at most 39 digits, all of them below the column's scale */
	  q = 0;
	  r = nv.coefficient;
	}
      else
	{
	  q = nv.coefficient / numeric_pow10_u128.value[-d];
	  r = nv.coefficient % numeric_pow10_u128.value[-d];
	}
      inexact = inexact || r != 0;
    }
  /* the magnitude is below 10^38 here, so it fits a signed int128 */
  kv = nv.is_negative ? -(__int128) q : (__int128) q;
  if (!inexact)
    {
      leaf->k.n = kv;
      return NO_ERROR;
    }
  /* the constant has digits below the column's scale: they decide the operator */
  leaf->k.n = nv.is_negative ? kv - 1 : kv;	/* the magnitude was truncated: floor it */
  switch (leaf->rel_op)
    {
    case R_EQ:
      leaf->k_all = EB_ALL_FALSE;
      break;
    case R_NE:
      leaf->k_all = EB_ALL_TRUE;
      break;
    case R_LT:
    case R_LE:
      leaf->k_op = R_LE;
      break;
    default:
      leaf->k_op = R_GT;
      break;
    }
  return NO_ERROR;
}

/* Each row's layout and representation, once a chunk: the row's record carries its representation
 * id, looked up among the ones the plan decodes (reprs[]); a record of one the plan has not learned
 * sends the chunk to the row path, which decodes it (the page collector ends a chunk before such a
 * record instead, so this is a guard).  A plan that reads no column and no key has no
 * layout to compute: the layouts stay unread. */
static int
eb_layout_rows (EXPR_BATCH_PLAN * plan, EXPR_BATCH * batch)
{
  int r;

  if (!plan->repid_set)
    {
      memset (batch->repr_ix, 0, (size_t) batch->n_rows);
      return NO_ERROR;
    }
  for (r = 0; r < batch->n_rows; r++)
    {
      const RECDES *recdes = &batch->rows[r].recdes;
      const EB_REPR *rep;
      REPR_ID repid;
      int ix = 0;

      /* the header's size as the collector read it with the MVCC header (HEAP_PAGE_ROW.hdr_size) */
      if (recdes->data == NULL || recdes->length < batch->rows[r].hdr_size)
	{
	  return eb_fallback (plan, "record of another representation");
	}
      /* an out-of-row value's variable-area bytes are its OOS reference, not the value */
      if (OR_RECORD_HAS_OOS (recdes->data))
	{
	  return eb_fallback (plan, "record with out-of-row values");
	}
      repid = OR_GET_MVCC_REPID (recdes->data);
      while (ix < plan->n_reprs && plan->repids[ix] != repid)
	{
	  ix++;
	}
      if (ix == plan->n_reprs)
	{
	  return eb_fallback (plan, "record of another representation");
	}
      rep = &plan->reprs[ix];
      batch->repr_ix[r] = (unsigned char) ix;
      heap_rec_layout_init_repr_hdr (&batch->layout[r], recdes->data, batch->rows[r].hdr_size, rep->n_variable,
				     rep->fixed_length);
    }
  return NO_ERROR;
}

/* Decode columns for the given rows: one column (only_col), or every decoded column not
 * decoded yet this chunk (-1); a pointed column is never decoded.  Column-outer: what a column
 * decides once (decoded, pointed, fixed or NUMERIC, its vector's type) is decided before its
 * rows, and a chunk's records are one page's, in cache for every column. */
static int
eb_extract (EXPR_BATCH_PLAN * plan, const EXPR_BATCH * batch, const int *rows, int n, int only_col)
{
  const int c_from = (only_col >= 0) ? only_col : 0;
  const int c_to = (only_col >= 0) ? only_col + 1 : plan->n_cols;
  int j, c, rc;

  for (c = c_from; c < c_to; c++)
    {
      const EB_COL *col = &plan->cols[c];
      EB_VEC *v = &plan->vecs[col->vec];
      unsigned char *isnull = v->isnull;

      if (col->decoded || v->kind == EB_VK_PTR)
	{
	  continue;
	}
      if (col->is_fixed)
	{
	  const bool to_f64 = (v->etype == EB_F64);

	  for (j = 0; j < n; j++)
	    {
	      int r = (rows != NULL) ? rows[j] : j;
	      int64_t i = 0;
	      double d = 0;

	      rc = eb_cell_fixed (col, &plan->reprs[batch->repr_ix[r]].cols[c], &batch->layout[r], &i, &d);
	      if (rc < 0)
		{
		  return eb_fallback (plan, "undecodable column cell");
		}
	      isnull[r] = (rc == 0);
	      if (rc > 0)
		{
		  if (to_f64)
		    {
		      ((double *) v->data)[r] = d;
		    }
		  else
		    {
		      ((int64_t *) v->data)[r] = i;
		    }
		}
	    }
	  continue;
	}
      if (v->etype == EB_N64)
	{
	  /* the signed coefficient straight into the int64 element (eb_cell_num_signed ()) */
	  int64_t *d = (int64_t *) v->data;

	  for (j = 0; j < n; j++)
	    {
	      const int r = (rows != NULL) ? rows[j] : j;
	      __int128 x = 0;

	      rc = eb_cell_num_signed (col, &plan->reprs[batch->repr_ix[r]].cols[c], &batch->layout[r], &x);
	      if (rc < 0)
		{
		  return eb_fallback (plan, "NUMERIC cell too wide or rescaled");
		}
	      isnull[r] = (rc == 0);
	      if (rc == 0)
		{
		  continue;
		}
	      if (x > INT64_MAX || x < -INT64_MAX)
		{
		  return eb_fallback (plan, "NUMERIC wider than its vector");
		}
	      d[r] = (int64_t) x;
	    }
	  continue;
	}
      for (j = 0; j < n; j++)
	{
	  int r = (rows != NULL) ? rows[j] : j;
	  NUMERIC_AGG_EXPR_VAL num;

	  rc = eb_cell_num (col, &plan->reprs[batch->repr_ix[r]].cols[c], &batch->layout[r], &num);
	  if (rc < 0)
	    {
	      return eb_fallback (plan, "NUMERIC cell too wide or rescaled");
	    }
	  isnull[r] = (rc == 0);
	  if (rc == 0)
	    {
	      continue;
	    }
	  if (v->etype == EB_N64)
	    {
	      if (num.coefficient > (uint128_t) INT64_MAX)
		{
		  return eb_fallback (plan, "NUMERIC wider than its vector");
		}
	      ((int64_t *) v->data)[r] = num.is_negative ? -(int64_t) num.coefficient : (int64_t) num.coefficient;
	    }
	  else if (!eb_num_put (v, r, &num))
	    {
	      return eb_fallback (plan, "NUMERIC cell over 127 bits");
	    }
	}
    }
  for (c = c_from; c < c_to; c++)
    {
      plan->cols[c].decoded = 1;
    }
  return NO_ERROR;
}

/* one raw term over the selection: FALSE rows leave, NULL rows stay marked UNKNOWN; NO_ERROR,
 * or EXPR_BATCH_FALLBACK for a pointed cell the batch does not read */
/* one side of a two-column leaf for row r: 1 with its value, 0 NULL, -1 a cell the batch does not decode */
static inline int
eb_leaf_side (const EXPR_BATCH_PLAN * plan, const EXPR_BATCH * batch, int vec, int col, int r, int64_t * i, double *d)
{
  const EB_VEC *v = &plan->vecs[vec];

  if (v->kind == EB_VK_PTR)
    {
      return eb_cell_fixed (&plan->cols[col], eb_col_loc (plan, batch, col, r), &batch->layout[r], i, d);
    }
  if (v->isnull[r])
    {
      return 0;
    }
  if (v->etype == EB_I64)
    {
      *i = ((const int64_t *) v->data)[r];
    }
  else
    {
      *d = ((const double *) v->data)[r];
    }
  return 1;
}

static int eb_raw_kid (EXPR_BATCH_PLAN * plan, EXPR_BATCH * batch, const EB_LEAF * leaf);

/* the outcomes of comparing a value with a constant that rel_op keeps, the column on the left (any other operator is
 * ">=", as the leaves' switch decided it) */
static inline void
eb_rel_outcomes (int rel_op, int *lt, int *eq, int *gt)
{
  *lt = (rel_op == R_LT || rel_op == R_LE || rel_op == R_NE);
  *eq = (rel_op != R_LT && rel_op != R_GT && rel_op != R_NE);
  *gt = (rel_op == R_GT || rel_op == R_NE || (rel_op != R_EQ && rel_op != R_LT && rel_op != R_LE));
}


/* An OR leaf over the selection, eval_pred ()'s Kleene OR: TRUE when a disjunct is, else UNKNOWN when one is, else
 * FALSE.  Each disjunct runs as an AND chain on the rows no disjunct before it made TRUE; its leaves raise no errors
 * (what they cannot decide falls the chunk back), so the order they run in shows in nothing but the result. */
static int
eb_raw_kid_or (EXPR_BATCH_PLAN * plan, EXPR_BATCH * batch, const EB_LEAF * leaf)
{
  const int n0 = batch->n_sel;
  int *sel0 = plan->or_sel;
  unsigned char *res = plan->or_res, *unk0 = plan->or_unk;
  int d, j, k, first = 0, total = 0, n, rc;

  for (d = 0; d < leaf->or_n; d++)
    {
      total += leaf->or_len[d];
    }
  /* the disjuncts' columns over the whole selection: a later disjunct reads rows an earlier one dropped */
  for (k = 0; k < total; k++)
    {
      const EB_LEAF *sub = &plan->leaves[leaf->or_leaf[k]];

      if (plan->vecs[sub->vec].kind != EB_VK_PTR && !plan->cols[sub->col].decoded)
	{
	  rc = eb_extract (plan, batch, batch->sel, n0, sub->col);
	  if (rc != NO_ERROR)
	    {
	      return rc;
	    }
	}
      if (sub->vec2 >= 0 && plan->vecs[sub->vec2].kind != EB_VK_PTR && !plan->cols[sub->col2].decoded)
	{
	  rc = eb_extract (plan, batch, batch->sel, n0, sub->col2);
	  if (rc != NO_ERROR)
	    {
	      return rc;
	    }
	}
    }
  memcpy (sel0, batch->sel, sizeof (int) * n0);
  for (j = 0; j < n0; j++)
    {
      unk0[sel0[j]] = plan->unk[sel0[j]];
      res[sel0[j]] = 0;
    }
  for (d = 0; d < leaf->or_n; first += leaf->or_len[d], d++)
    {
      n = 0;
      for (j = 0; j < n0; j++)
	{
	  int r = sel0[j];

	  if (res[r] != 2)
	    {
	      plan->unk[r] = 0;
	      batch->sel[n++] = r;
	    }
	}
      batch->n_sel = n;
      for (k = first; k < first + leaf->or_len[d] && batch->n_sel > 0; k++)
	{
	  rc = eb_raw_kid (plan, batch, &plan->leaves[leaf->or_leaf[k]]);
	  if (rc != NO_ERROR)
	    {
	      return rc;
	    }
	}
      for (j = 0; j < batch->n_sel; j++)
	{
	  int r = batch->sel[j];

	  res[r] = plan->unk[r] ? MAX (res[r], 1) : 2;
	}
    }
  n = 0;
  for (j = 0; j < n0; j++)
    {
      int r = sel0[j];

      plan->unk[r] = unk0[r] | (res[r] == 1);
      if (res[r] != 0)
	{
	  batch->sel[n++] = r;
	}
    }
  batch->n_sel = n;
  return NO_ERROR;
}

/* a leaf comparing two columns of the row, as the fast kernel compares two values of their one type
 * (expr_compile.c: the operator itself on two integers, EXPR_PRED_DOUBLE_LEAF on two doubles); a NULL on either side
 * is UNKNOWN */
static int
eb_raw_kid_cols (EXPR_BATCH_PLAN * plan, EXPR_BATCH * batch, const EB_LEAF * leaf)
{
  int j, n = 0;

  for (j = 0; j < batch->n_sel; j++)
    {
      int r = batch->sel[j];
      int64_t ai = 0, bi = 0;
      double ad = 0, bd = 0;
      int ga = eb_leaf_side (plan, batch, leaf->vec, leaf->col, r, &ai, &ad);
      int gb = eb_leaf_side (plan, batch, leaf->vec2, leaf->col2, r, &bi, &bd);
      int c;
      bool keep;

      if (ga < 0 || gb < 0)
	{
	  return eb_fallback (plan, "undecodable pointed cell");
	}
      if (ga == 0 || gb == 0)
	{
	  plan->unk[r] = 1;
	  batch->sel[n++] = r;
	  continue;
	}
      if (leaf->etype == EB_I64)
	{
	  c = (ai < bi) ? -1 : (ai > bi);
	  switch (leaf->rel_op)
	    {
	    case R_EQ:
	      keep = (c == 0);
	      break;
	    case R_NE:
	      keep = (c != 0);
	      break;
	    case R_LT:
	      keep = (c < 0);
	      break;
	    case R_LE:
	      keep = (c <= 0);
	      break;
	    case R_GT:
	      keep = (c > 0);
	      break;
	    default:
	      keep = (c >= 0);
	      break;
	    }
	}
      else
	{
	  /* the two doubles in the order of their type, as the compiled leaf and the fast kernel compare them: a NaN
	   * equals a NaN and is above every other value (expr_double_eq (), expr_double_lt ()) */
	  switch (leaf->rel_op)
	    {
	    case R_EQ:
	      keep = expr_double_eq (ad, bd);
	      break;
	    case R_NE:
	      keep = !expr_double_eq (ad, bd);
	      break;
	    case R_LT:
	      keep = expr_double_lt (ad, bd);
	      break;
	    case R_LE:
	      keep = !expr_double_lt (bd, ad);
	      break;
	    case R_GT:
	      keep = expr_double_lt (bd, ad);
	      break;
	    default:
	      keep = !expr_double_lt (ad, bd);
	      break;
	    }
	}
      if (keep)
	{
	  batch->sel[n++] = r;
	}
    }
  batch->n_sel = n;
  return NO_ERROR;
}

static int
eb_raw_kid (EXPR_BATCH_PLAN * plan, EXPR_BATCH * batch, const EB_LEAF * leaf)
{
  const EB_VEC *v = &plan->vecs[leaf->vec];
  const EB_COL *col = &plan->cols[leaf->col];
  const bool pointed = (v->kind == EB_VK_PTR);
  /* in locals: a store into sel[] or unk[] would reload the fields on every row */
  int *const sel = batch->sel;
  unsigned char *const unk = plan->unk;
  const int n_in = batch->n_sel;
  int j, n = 0;

  if (leaf->vec2 >= 0)
    {
      return eb_raw_kid_cols (plan, batch, leaf);
    }
  if (leaf->k_n > 0)
    {
      return eb_raw_kid_in (plan, batch, leaf);
    }
  if (leaf->etype == EB_STR)
    {
      return eb_raw_kid_str (plan, batch, leaf);
    }
  if (leaf->k_null)
    {
      /* a NULL constant: every row UNKNOWN, kept until the chain's end */
      for (j = 0; j < n_in; j++)
	{
	  unk[sel[j]] = 1;
	}
      return NO_ERROR;
    }

  /* A row's place in the selection is written whatever the test says and kept by its result (n += keep): a filter
   * that keeps about half the rows mispredicts a branch on every other row.  NULL rows stay, marked UNKNOWN. */
  if (leaf->etype != EB_NUM && leaf->etype != EB_I64)
    {
      const double k = leaf->k.d;
      /* a NaN value is above a constant that is not a NaN, so it fails "<" and "<=" and passes their negations: the
       * order of the type is then one operator, with no branch on a row's compare */
      const bool k_is_nan = isnan (k);

      for (j = 0; j < n_in; j++)
	{
	  const int r = sel[j];
	  int64_t ai = 0;
	  double ad = 0;
	  bool keep;

	  if (pointed)
	    {
	      const int got = eb_cell_fixed (col, eb_col_loc (plan, batch, leaf->col, r), &batch->layout[r], &ai, &ad);

	      if (got < 0)
		{
		  return eb_fallback (plan, "undecodable pointed cell");
		}
	      if (got == 0)
		{
		  unk[r] = 1;
		  sel[n++] = r;
		  continue;
		}
	    }
	  else if (v->isnull[r])
	    {
	      unk[r] = 1;
	      sel[n++] = r;
	      continue;
	    }
	  else
	    {
	      ad = ((const double *) v->data)[r];
	    }
	  if (!k_is_nan)
	    {
	      switch (leaf->rel_op)
		{
		case R_EQ:
		  keep = (ad == k);
		  break;
		case R_NE:
		  keep = (ad != k);
		  break;
		case R_LT:
		  keep = (ad < k);
		  break;
		case R_LE:
		  keep = (ad <= k);
		  break;
		case R_GT:
		  keep = !(ad <= k);
		  break;
		default:
		  keep = !(ad < k);
		  break;
		}
	    }
	  else
	    {
	      /* in the order of the type: a NaN equals a NaN and is above every other value (expr_double_eq (),
	       * expr_double_lt ()) */
	      switch (leaf->rel_op)
		{
		case R_EQ:
		  keep = expr_double_eq (ad, k);
		  break;
		case R_NE:
		  keep = !expr_double_eq (ad, k);
		  break;
		case R_LT:
		  keep = expr_double_lt (ad, k);
		  break;
		case R_LE:
		  keep = !expr_double_lt (k, ad);
		  break;
		case R_GT:
		  keep = expr_double_lt (k, ad);
		  break;
		default:
		  keep = !expr_double_lt (ad, k);
		  break;
		}
	    }
	  sel[n] = r;
	  n += keep;
	}
      batch->n_sel = n;
      return NO_ERROR;
    }

  {
    /* an integer or NUMERIC column against its constant (NUMERIC: both at the column's scale): the operator as
     * the outcomes it keeps, decided once -- or, for k_all, every non-NULL row's result */
    int lt, eq, gt;

    eb_rel_outcomes ((leaf->etype == EB_NUM) ? leaf->k_op : leaf->rel_op, &lt, &eq, &gt);
    if (leaf->etype == EB_NUM && leaf->k_all != 0)
      {
	lt = eq = gt = (leaf->k_all == EB_ALL_TRUE);
      }
#define EB_LEAF_KEEP(x, k) ((((x) < (k)) & lt) | (((x) == (k)) & eq) | (((x) > (k)) & gt))
    if (leaf->etype == EB_NUM)
      {
	const __int128 k = leaf->k.n;

	if (pointed)
	  {
	    for (j = 0; j < n_in; j++)
	      {
		const int r = sel[j];
		__int128 x = 0;
		const int got = eb_cell_num_signed (col, eb_col_loc (plan, batch, leaf->col, r), &batch->layout[r], &x);

		if (got <= 0)
		  {
		    if (got < 0)
		      {
			return eb_fallback (plan, "undecodable pointed cell");
		      }
		    unk[r] = 1;
		    sel[n++] = r;
		    continue;
		  }
		sel[n] = r;
		n += EB_LEAF_KEEP (x, k);
	      }
	  }
	else if (v->etype == EB_N64)
	  {
	    const int64_t *d = (const int64_t *) v->data;

	    for (j = 0; j < n_in; j++)
	      {
		const int r = sel[j];

		if (v->isnull[r])
		  {
		    unk[r] = 1;
		    sel[n++] = r;
		    continue;
		  }
		sel[n] = r;
		n += EB_LEAF_KEEP ((__int128) d[r], k);
	      }
	  }
	else
	  {
	    const __int128 *d = (const __int128 *) v->data;

	    for (j = 0; j < n_in; j++)
	      {
		const int r = sel[j];

		if (v->isnull[r])
		  {
		    unk[r] = 1;
		    sel[n++] = r;
		    continue;
		  }
		sel[n] = r;
		n += EB_LEAF_KEEP (d[r], k);
	      }
	  }
      }
    else
      {
	const int64_t k = leaf->k.i;

	if (pointed)
	  {
	    for (j = 0; j < n_in; j++)
	      {
		const int r = sel[j];
		int64_t x = 0;
		double unused = 0;
		const int got = eb_cell_fixed (col, eb_col_loc (plan, batch, leaf->col, r), &batch->layout[r], &x,
					       &unused);

		if (got <= 0)
		  {
		    if (got < 0)
		      {
			return eb_fallback (plan, "undecodable pointed cell");
		      }
		    unk[r] = 1;
		    sel[n++] = r;
		    continue;
		  }
		sel[n] = r;
		n += EB_LEAF_KEEP (x, k);
	      }
	  }
	else
	  {
	    const int64_t *d = (const int64_t *) v->data;

	    for (j = 0; j < n_in; j++)
	      {
		const int r = sel[j];

		if (v->isnull[r])
		  {
		    unk[r] = 1;
		    sel[n++] = r;
		    continue;
		  }
		sel[n] = r;
		n += EB_LEAF_KEEP (d[r], k);
	      }
	  }
      }
#undef EB_LEAF_KEEP
  }
  batch->n_sel = n;
  return NO_ERROR;
}

/* A key value's hash as mht_valhash64 () gives it. The batch's hash of a key has to equal the row path's
 * (hjoin_hash_key_values ()): a runtime filter tests and a hash build inserts the row path's hash. SMALLINT, INTEGER
 * and BIGINT hash by mht_hash_int64 () (so does a DATE, its own hash, which a value below 2^61 keeps); NUMERIC hashes
 * by mht_hash_numeric (); FLOAT and DOUBLE hash by mht_hash_double ().
 * Returns 1 with *tmp_out set, 0 if NULL (drop row), -1 to fallback chunk to row path. */
static inline int
eb_rtf_hash_one_key (const EXPR_BATCH_PLAN * plan, const EXPR_BATCH * batch, const EB_RTF_KEY * rk, int r,
		     UINT64 * tmp_out)
{
  switch (rk->mode)
    {
    case EB_RTF_KEY_INT64:
      {
	int64_t iv = 0;
	double unused = 0.0;
	int got = eb_leaf_side (plan, batch, rk->vec, rk->col, r, &iv, &unused);
	if (got <= 0)
	  {
	    return got;
	  }
	*tmp_out = mht_hash_int64 (iv);
	return 1;
      }

    case EB_RTF_KEY_NUM:
      {
	const EB_VEC *v = &plan->vecs[rk->vec];
	if (v->isnull[r])
	  {
	    return 0;
	  }
	*tmp_out = eb_num_hash (v, r);
	return 1;
      }

    case EB_RTF_KEY_DOUBLE:
      {
	int64_t iv = 0;
	double dv = 0.0;
	int got = eb_leaf_side (plan, batch, rk->vec, rk->col, r, &iv, &dv);
	if (got <= 0)
	  {
	    return got;
	  }
	if (plan->vecs[rk->vec].etype == EB_I64)
	  {
	    dv = (double) iv;
	  }
	*tmp_out = mht_hash_double (dv);
	return 1;
      }

    case EB_RTF_KEY_STR:
      {
	const char *str = NULL;
	int len = 0;
	int got = eb_cell_str (&plan->cols[rk->col], r, eb_col_loc (plan, batch, rk->col, r), &batch->layout[r],
			       &str, &len);
	if (got <= 0)
	  {
	    return got;
	  }
	/* the collation's hash leaves out what its comparison ignores, trailing spaces among them */
	*tmp_out = mht_mixhash64 (MHT2STR_COLL (rk->target_collation, (const unsigned char *) str, len));
	return 1;
      }

    case EB_RTF_KEY_OUTER_VAL:
    case EB_RTF_KEY_EXPR:
      return -1;
    }
  return -1;
}

/* the row's columns into the value-list slots the slot's expressions read them from; false: one does not decode */
static bool
eb_rtf_load_args (const EXPR_BATCH_PLAN * plan, const EXPR_BATCH * batch, const EB_RTF_SLOT * slot, int r)
{
  for (int i = 0; i < slot->n_args; i++)
    {
      const EB_RTF_ARG *arg = &slot->args[i];
      const EB_VEC *v = &plan->vecs[arg->vec];

      if (!arg->per_row)
	{
	  continue;
	}
      pr_clear_value (arg->slot);
      if (v->etype == EB_STR)
	{
	  const EB_COL *col = &plan->cols[arg->col];
	  const int precision = plan->vsrc[arg->vec].precision;
	  const char *str = NULL;
	  int len = 0;
	  int got = eb_cell_str (col, r, eb_col_loc (plan, batch, arg->col, r), &batch->layout[r], &str, &len);

	  if (got < 0)
	    {
	      return false;
	    }
	  if (got == 0)
	    {
	      db_make_null (arg->slot);
	    }
	  else if (v->dbtype == DB_TYPE_CHAR)
	    {
	      db_make_char (arg->slot, precision, str, len, col->codeset, col->collation);
	    }
	  else
	    {
	      db_make_varchar (arg->slot, precision, str, len, col->codeset, col->collation);
	    }
	}
      else if (v->isnull[r])
	{
	  db_make_null (arg->slot);
	}
      else
	{
	  eb_pack_dbv (plan, v, r, arg->slot);
	}
    }
  return true;
}

/* the hash of an expression key, its columns in their value-list slots (eb_rtf_load_args ()): as eb_rtf_hash_one_key () */
static int
eb_rtf_hash_expr_key (THREAD_ENTRY * thread_p, struct val_descr *vd, const EB_RTF_KEY * rk, UINT64 * tmp_out)
{
  DB_VALUE *val = NULL;

  if (fetch_peek_dbval (thread_p, rk->regu, vd, NULL, NULL, NULL, &val) != NO_ERROR)
    {
      er_clear ();		/* the row path passes the row on to the probe, which raises it */
      return -1;
    }
  return hjoin_rtf_hash_probe_key (rk->outer_kd, val, tmp_out);
}

/* the filter's test of the keys' combined hash, folded and mixed as hjoin_rtf_list_pass_row () tests it */
static inline bool
eb_rtf_test_hoisted (const UINT64 * words, UINT64 wmask, UINT64 keys_h64)
{
  return hjoin_rtf_test_words (words, wmask, hjoin_mix64 (mht_foldhash64_to_32 (keys_h64)));
}

/* an integer or DATE cell of a pointed column, read from its record: 1 a value, 0 NULL (eb_cell_fixed ()) */
static inline int
eb_rtf_read_i64_ptr (const EXPR_BATCH_PLAN * plan, const EXPR_BATCH * batch, int col, int r, int64_t * out)
{
  double unused = 0.0;

  return eb_cell_fixed (&plan->cols[col], eb_col_loc (plan, batch, col, r), &batch->layout[r], out, &unused);
}

/* The runtime filter's lookup over the selection: a NULL key, or one no build row has, drops the row, as the row
 * path's hjoin_rtf_list_pass_row () does.  A row an earlier term left UNKNOWN is not looked up -- the row path never reaches
 * the filter with such a row -- and leaves with the chain's end.  The chunk's counts are committed only once the
 * whole selection went through: a chunk the row path re-runs is counted there. */
static int
eb_rtf_kid (EXPR_BATCH_PLAN * plan, EXPR_BATCH * batch, THREAD_ENTRY * thread_p, struct val_descr *vd, int slot_idx)
{
  const EB_RTF_SLOT *slot = &plan->rtfs[slot_idx];
  const HJOIN_RUNTIME_FILTER *rtf = slot->rtf;
  const UINT64 *words = rtf->words;
  const UINT64 wmask = rtf->word_mask;
  const unsigned char *unk = plan->unk;
  int *sel = batch->sel;
  const int n_in = batch->n_sel;
  int j, n = 0, seen = 0, kept = 0;

  assert (n_in <= EB_CAP_MAX);

  /* Pre-hash any outer-stage invariant keys once per batch (outside the per-row loop). */
  UINT64 outer_h64[HJOIN_RTF_MAX_KEYS];
  for (int k = 0; k < slot->key_cnt; k++)
    {
      outer_h64[k] = 0;
      if (slot->keys[k].mode == EB_RTF_KEY_OUTER_VAL)
	{
	  int orc = hjoin_rtf_hash_probe_key (slot->keys[k].outer_kd, slot->keys[k].outer_val, &outer_h64[k]);
	  if (orc < 0)
	    {
	      return eb_fallback (plan, "outer runtime filter key conversion");
	    }
	  if (orc == 0)
	    {
	      /* Outer key is NULL: no non-UNK row can match INNER/SEMI join. */
	      for (j = 0; j < n_in; j++)
		{
		  int r = sel[j];
		  if (unk[r])
		    {
		      sel[n++] = r;
		    }
		  else
		    {
		      seen++;
		    }
		}
	      batch->n_sel = n;
	      batch->rtf_rows[slot->entry_idx] += seen;
	      batch->rtf_dropped[slot->entry_idx] += seen;
	      return NO_ERROR;
	    }
	}
    }

  if (slot->key_cnt == 1 && slot->keys[0].mode == EB_RTF_KEY_INT64)
    {
      /* Hot-path specialization for single-column integer / DATE keys. */
      const int vec = slot->keys[0].vec;
      const int col = slot->keys[0].col;
      const EB_VEC *v = &plan->vecs[vec];
      if (v->kind != EB_VK_PTR)
	{
	  const int64_t *vals = (const int64_t *) v->data;
	  const unsigned char *isnull = v->isnull;
	  for (j = 0; j < n_in; j++)
	    {
	      int r = sel[j];
	      if (unk[r])
		{
		  sel[n++] = r;
		  continue;
		}
	      seen++;
	      if (!isnull[r] && eb_rtf_test_hoisted (words, wmask, mht_hash_int64 (vals[r])))
		{
		  sel[n++] = r;
		  kept++;
		}
	    }
	}
      else
	{
	  for (j = 0; j < n_in; j++)
	    {
	      int r = sel[j];
	      if (unk[r])
		{
		  sel[n++] = r;
		  continue;
		}
	      int64_t iv = 0;
	      int got = eb_rtf_read_i64_ptr (plan, batch, col, r, &iv);
	      /* an INT64 key is a SHORT, INTEGER, BIGINT or DATE column (eb_bind_key_hash_mode ()), which it reads */
	      assert (got >= 0);
	      seen++;
	      if (got > 0 && eb_rtf_test_hoisted (words, wmask, mht_hash_int64 (iv)))
		{
		  sel[n++] = r;
		  kept++;
		}
	    }
	}
    }
  else if (slot->key_cnt == 2 && slot->keys[0].mode == EB_RTF_KEY_INT64 && slot->keys[1].mode == EB_RTF_KEY_INT64)
    {
      /* Hot-path specialization for 2-column local integer / DATE composite keys. */
      const int v0 = slot->keys[0].vec, c0 = slot->keys[0].col;
      const int v1 = slot->keys[1].vec, c1 = slot->keys[1].col;
      const bool ptr0 = (plan->vecs[v0].kind == EB_VK_PTR);
      const bool ptr1 = (plan->vecs[v1].kind == EB_VK_PTR);
      const int64_t *vals0 = ptr0 ? NULL : (const int64_t *) plan->vecs[v0].data;
      const unsigned char *null0 = ptr0 ? NULL : plan->vecs[v0].isnull;
      const int64_t *vals1 = ptr1 ? NULL : (const int64_t *) plan->vecs[v1].data;
      const unsigned char *null1 = ptr1 ? NULL : plan->vecs[v1].isnull;

      for (j = 0; j < n_in; j++)
	{
	  int r = sel[j];
	  if (unk[r])
	    {
	      sel[n++] = r;
	      continue;
	    }
	  int64_t iv0 = 0, iv1 = 0;
	  int g0 = ptr0 ? eb_rtf_read_i64_ptr (plan, batch, c0, r, &iv0) : (null0[r] ? 0 : (iv0 = vals0[r], 1));
	  assert (g0 >= 0);
	  if (g0 == 0)
	    {
	      seen++;
	      continue;
	    }
	  int g1 = ptr1 ? eb_rtf_read_i64_ptr (plan, batch, c1, r, &iv1) : (null1[r] ? 0 : (iv1 = vals1[r], 1));
	  assert (g1 >= 0);
	  seen++;
	  if (g1 > 0)
	    {
	      UINT64 h64 = mht_combinehash64 (mht_hash_int64 (iv0), mht_hash_int64 (iv1));
	      if (eb_rtf_test_hoisted (words, wmask, h64))
		{
		  sel[n++] = r;
		  kept++;
		}
	    }
	}
    }
  else if (slot->key_cnt == 2
	   && ((slot->keys[0].mode == EB_RTF_KEY_INT64 && slot->keys[1].mode == EB_RTF_KEY_OUTER_VAL)
	       || (slot->keys[0].mode == EB_RTF_KEY_OUTER_VAL && slot->keys[1].mode == EB_RTF_KEY_INT64)))
    {
      /* Hot-path specialization for 2-key RTF with 1 local integer / DATE column + 1 pre-hashed outer key. */
      const bool local_first = (slot->keys[0].mode == EB_RTF_KEY_INT64);
      const int lk = local_first ? 0 : 1;
      const UINT64 oh = outer_h64[local_first ? 1 : 0];
      const int lv = slot->keys[lk].vec;
      const int lc = slot->keys[lk].col;
      const bool is_ptr = (plan->vecs[lv].kind == EB_VK_PTR);
      const int64_t *vals = is_ptr ? NULL : (const int64_t *) plan->vecs[lv].data;
      const unsigned char *isnull = is_ptr ? NULL : plan->vecs[lv].isnull;

      for (j = 0; j < n_in; j++)
	{
	  int r = sel[j];
	  if (unk[r])
	    {
	      sel[n++] = r;
	      continue;
	    }
	  int64_t iv = 0;
	  int got = is_ptr ? eb_rtf_read_i64_ptr (plan, batch, lc, r, &iv) : (isnull[r] ? 0 : (iv = vals[r], 1));
	  assert (got >= 0);
	  seen++;
	  if (got > 0)
	    {
	      UINT64 lh = mht_hash_int64 (iv);
	      UINT64 h64 = local_first ? mht_combinehash64 (lh, oh) : mht_combinehash64 (oh, lh);
	      if (eb_rtf_test_hoisted (words, wmask, h64))
		{
		  sel[n++] = r;
		  kept++;
		}
	    }
	}
    }
  else
    {
      for (j = 0; j < n_in; j++)
	{
	  int r = sel[j];
	  if (unk[r])
	    {
	      sel[n++] = r;
	      continue;
	    }
	  UINT64 h64 = 0;
	  bool is_null = false;
	  if (slot->n_args > 0 && !eb_rtf_load_args (plan, batch, slot, r))
	    {
	      /* only this filter goes to the row path from here on, the other terms stay in the batch */
	      slot->entry->in_batch = false;
	      return eb_fallback (plan, "undecodable runtime filter key");
	    }
	  for (int k = 0; k < slot->key_cnt; k++)
	    {
	      UINT64 tmp = 0;
	      if (slot->keys[k].mode == EB_RTF_KEY_OUTER_VAL)
		{
		  tmp = outer_h64[k];
		}
	      else
		{
		  int got = (slot->keys[k].mode == EB_RTF_KEY_EXPR)
		    ? eb_rtf_hash_expr_key (thread_p, vd, &slot->keys[k], &tmp)
		    : eb_rtf_hash_one_key (plan, batch, &slot->keys[k], r, &tmp);
		  if (got < 0)
		    {
		      return eb_fallback (plan, "undecodable runtime filter key");
		    }
		  if (got == 0)
		    {
		      is_null = true;
		      break;
		    }
		}
	      h64 = mht_combinehash64 (h64, tmp);
	    }
	  seen++;
	  if (!is_null && eb_rtf_test_hoisted (words, wmask, h64))
	    {
	      sel[n++] = r;
	      kept++;
	    }
	}
    }

  batch->n_sel = n;
  batch->rtf_rows[slot->entry_idx] += seen;
  batch->rtf_dropped[slot->entry_idx] += seen - kept;
  return NO_ERROR;
}

/* the columns the slot's expression keys read, and the vectors of the integer ones */
static int
eb_rtf_prepare_exprs (EXPR_BATCH_PLAN * plan, EXPR_BATCH * batch, const EB_RTF_SLOT * slot)
{
  int rc;

  for (int i = 0; i < slot->n_args; i++)
    {
      const EB_RTF_ARG *arg = &slot->args[i];

      if (plan->vecs[arg->vec].kind != EB_VK_PTR && !plan->cols[arg->col].decoded)
	{
	  rc = eb_extract (plan, batch, batch->sel, batch->n_sel, arg->col);
	  if (rc != NO_ERROR)
	    {
	      return rc;
	    }
	}
    }
  if (slot->step_from == slot->step_to)
    {
      return NO_ERROR;
    }

  rc = eb_load_scalars (plan, 0, plan->n_rtf_vecs);
  return (rc != NO_ERROR) ? rc : eb_run_steps (plan, batch, slot->step_from, slot->step_to);
}

static int
eb_filter (EXPR_BATCH_PLAN * plan, EXPR_BATCH * batch, THREAD_ENTRY * thread_p, struct val_descr *vd)
{
  int i, j, n;
  bool row_path = false;

  batch->n_sel = batch->n_rows;
  for (i = 0; i < batch->n_rows; i++)
    {
      batch->sel[i] = i;
    }
  if (plan->n_kids == 0)
    {
      return NO_ERROR;
    }
  memset (plan->unk, 0, (size_t) batch->n_rows);
  for (i = 0; i < plan->n_kids; i++)
    {
      const int kid_leaf = eb_kid_leaf (plan, i);

      if (kid_leaf <= EB_KID_RTF_BASE)
	{
	  int slot_idx = EB_KID_RTF_BASE - kid_leaf;
	  const EB_RTF_SLOT *slot = &plan->rtfs[slot_idx];
	  int rc;

	  if (!slot->entry->active)
	    {
	      continue;
	    }
	  /* as in eb_build_rtf_leaf (), behind a filter that left the batch */
	  slot->entry->in_batch &= !(row_path && !slot->entry->batch_ints);
	  if (!slot->entry->in_batch)
	    {
	      row_path = true;
	      continue;
	    }
	  if (batch->n_sel == 0)
	    {
	      break;
	    }
	  for (int k = 0; k < slot->key_cnt; k++)
	    {
	      int vec = slot->keys[k].vec;
	      int col = slot->keys[k].col;
	      if (col >= 0 && plan->vecs[vec].kind != EB_VK_PTR && !plan->cols[col].decoded)
		{
		  rc = eb_extract (plan, batch, batch->sel, batch->n_sel, col);
		  if (rc != NO_ERROR)
		    {
		      return rc;
		    }
		}
	    }
	  if (slot->n_args > 0)
	    {
	      rc = eb_rtf_prepare_exprs (plan, batch, slot);
	      if (rc != NO_ERROR)
		{
		  /* as in eb_rtf_kid (); a row of an UNKNOWN condition may be what overflows, and each chunk may have one */
		  slot->entry->in_batch = false;
		  return rc;
		}
	    }
	  rc = eb_rtf_kid (plan, batch, thread_p, vd, slot_idx);
	  if (rc != NO_ERROR)
	    {
	      return rc;
	    }
	  continue;
	}
      if (kid_leaf >= 0)
	{
	  const EB_LEAF *leaf = &plan->leaves[kid_leaf];
	  int rc;

	  if (batch->n_sel == 0)
	    {
	      break;
	    }
	  if (leaf->or_n > 0)
	    {
	      rc = eb_raw_kid_or (plan, batch, leaf);
	      if (rc != NO_ERROR)
		{
		  return rc;
		}
	      continue;
	    }
	  if (plan->vecs[leaf->vec].kind != EB_VK_PTR && !plan->cols[leaf->col].decoded)
	    {
	      rc = eb_extract (plan, batch, batch->sel, batch->n_sel, leaf->col);
	      if (rc != NO_ERROR)
		{
		  return rc;
		}
	    }
	  if (leaf->vec2 >= 0 && plan->vecs[leaf->vec2].kind != EB_VK_PTR && !plan->cols[leaf->col2].decoded)
	    {
	      rc = eb_extract (plan, batch, batch->sel, batch->n_sel, leaf->col2);
	      if (rc != NO_ERROR)
		{
		  return rc;
		}
	    }
	  rc = eb_raw_kid (plan, batch, leaf);
	  if (rc != NO_ERROR)
	    {
	      return rc;
	    }
	  continue;
	}
      /* terms the compiled filter evaluates itself (a run of them, kids i .. last), on each row still in the
       * selection, in row order: the row's attribute cache armed once, then the run's terms in order until one is
       * FALSE -- the same calls eval_data_filter () makes for that row's terms */
      {
	int last = i, k;

	while (last + 1 < plan->n_kids && eb_kid_leaf (plan, last + 1) == -1)
	  {
	    last++;
	  }
	n = 0;
	for (j = 0; j < batch->n_sel; j++)
	  {
	    int r = batch->sel[j];
	    EXPR_BATCH_ROW *row = &batch->rows[r];
	    DB_LOGICAL ev = V_TRUE;

	    if (plan->arm_pred_cache
		&& heap_attrinfo_read_dbvalues_lazy (thread_p, &row->oid, &row->recdes,
						     plan->pred_attr_cache) != NO_ERROR)
	      {
		return ER_FAILED;
	      }
	    for (k = i; k <= last; k++)
	      {
		ev = expr_scan_pred_eval_kid (plan->filter, k, thread_p, vd, &row->oid);
		if (ev == V_ERROR)
		  {
		    /* the row path raises it at this row, after the terms before it */
		    return eb_fallback (plan, "filter term error on row");
		  }
		if (ev == V_FALSE)
		  {
		    break;
		  }
		if (ev == V_UNKNOWN)
		  {
		    plan->unk[r] = 1;
		  }
		if (plan->n_shared_rows > 0)
		  {
		    int rc = eb_share_snapshot (plan, k, r, ev);

		    if (rc != NO_ERROR)
		      {
			return rc;
		      }
		  }
	      }
	    if (ev != V_FALSE)
	      {
		batch->sel[n++] = r;
	      }
	  }
	batch->n_sel = n;
	i = last;
      }
    }
  /* an AND chain is TRUE only when every term was: the UNKNOWN rows leave now */
  n = 0;
  for (j = 0; j < batch->n_sel; j++)
    {
      if (!plan->unk[batch->sel[j]])
	{
	  batch->sel[n++] = batch->sel[j];
	}
    }
  batch->n_sel = n;
  return NO_ERROR;
}

/* The shared values term kid computes, for row r it just evaluated to ev: each slot's DB_VALUE into the row's
 * element.  A row the term did not accept is dropped from the selection (now or at the chain's end), so its
 * element is only marked NULL.  A NUMERIC past the word domain sends the chunk to the row path. */
static int
eb_share_snapshot (EXPR_BATCH_PLAN * plan, int kid, int r, DB_LOGICAL ev)
{
  int i;

  for (i = 0; i < plan->n_shared; i++)
    {
      const EB_SHARE *sh = &plan->shared[i];
      const DB_VALUE *src = sh->slot;
      EB_VEC *v;

      if (sh->kid != kid || sh->vec < 0 || sh->in_prologue)
	{
	  continue;
	}
      v = &plan->vecs[sh->vec];
      if (ev != V_TRUE || DB_IS_NULL (src))
	{
	  v->isnull[r] = 1;
	  continue;
	}
      /* the node computes a value of its compiled type (CBRD-27583) */
      assert (DB_VALUE_DOMAIN_TYPE (src) == v->dbtype);
      switch (v->dbtype)
	{
	case DB_TYPE_SHORT:
	  ((int64_t *) v->data)[r] = db_get_short (src);
	  break;
	case DB_TYPE_INTEGER:
	  ((int64_t *) v->data)[r] = db_get_int (src);
	  break;
	case DB_TYPE_BIGINT:
	  ((int64_t *) v->data)[r] = db_get_bigint (src);
	  break;
	case DB_TYPE_DATE:
	  ((int64_t *) v->data)[r] = (int64_t) * db_get_date (src);
	  break;
	case DB_TYPE_FLOAT:
	  ((double *) v->data)[r] = (double) db_get_float (src);
	  break;
	case DB_TYPE_DOUBLE:
	  ((double *) v->data)[r] = db_get_double (src);
	  break;
	case DB_TYPE_NUMERIC:
	  {
	    NUMERIC_AGG_EXPR_VAL nv;

	    if (!numeric_agg_expr_from_dbv (src, &nv) || !eb_num_put (v, r, &nv))
	      {
		return eb_fallback (plan, "shared NUMERIC too wide");
	      }
	    {
	      int prec, scale;
	      bool is_float;

	      db_get_numeric_precision_and_scale (src, &prec, &scale, NULL, &is_float);
	      v->precs[r] = (unsigned char) (is_float ? (EB_PREC_FLOAT | prec) : prec);
	    }
	    break;
	  }
	default:
	  return eb_fallback (plan, "unsupported shared value type");
	}
      v->isnull[r] = 0;
    }
  return NO_ERROR;
}

/* the operand steps over the selection; every typed loop mirrors its row kernel's checks */
static int
eb_run_steps (EXPR_BATCH_PLAN * plan, const EXPR_BATCH * batch, int from, int to)
{
  int s, j;
  const int *sel = batch->sel;
  const int n = batch->n_sel;

  plan->mask_depth = 0;
  for (s = from; s < to; s++)
    {
      const EB_STEP *step = &plan->steps[s];
      const unsigned char *mask = (plan->mask_depth > 0) ? plan->mask[plan->mask_depth - 1] : NULL;
      EB_VEC *out = (step->out >= 0) ? &plan->vecs[step->out] : NULL;
      const EB_VEC *a = (step->in1 >= 0) ? &plan->vecs[step->in1] : NULL;
      const EB_VEC *c = (step->in2 >= 0) ? &plan->vecs[step->in2] : NULL;

      switch (step->op)
	{
	case EB_OP_MASK_PUSH:
	  {
	    unsigned char *m = plan->mask[plan->mask_depth];

	    for (j = 0; j < n; j++)
	      {
		int r = sel[j];

		m[r] = (mask == NULL || mask[r]) && !EB_NULL_AT (a, r);
	      }
	    plan->mask_depth++;
	    break;
	  }
	case EB_OP_MASK_POP:
	  assert (plan->mask_depth > 0);
	  plan->mask_depth--;
	  break;
	case EB_OP_INT2NUM:
	  for (j = 0; j < n; j++)
	    {
	      int r = sel[j];
	      if ((mask != NULL && !mask[r]) || EB_NULL_AT (a, r))
		{
		  out->isnull[r] = 1;
		  continue;
		}
	      /* numeric_agg_expr_from_int_dbv (): the integer itself, scale 0 */
	      ((__int128 *) out->data)[r] = (__int128) EB_I64_AT (a, r);
	      out->scales[r] = 0;
	      out->isnull[r] = 0;
	    }
	  break;
	case EB_OP_NUM_CAST:
	  {
	    const int to_scale = plan->vsrc[step->out].scale;
	    const int to_precision = plan->vsrc[step->out].precision;
	    /* 10^precision: the domain's digits (an element is below 2^127 < 10^39) */
	    const __int128 bound = eb_pow10_i128 (MIN (to_precision, NUMERIC_POW10_U128_MAX));
	    int i;

	    for (j = 0; j < n; j++)
	      {
		int r = sel[j];
		NUMERIC_AGG_EXPR_VAL x;
		int gx;

		if (mask != NULL && !mask[r])
		  {
		    out->isnull[r] = 1;
		    continue;
		  }
		gx = eb_num_load (plan, batch, a, r, &x);
		if (gx < 0)
		  {
		    return eb_fallback (plan, "undecodable pointed NUMERIC");
		  }
		if (gx == 0)
		  {
		    out->isnull[r] = 1;
		    continue;
		  }
		if (x.scale > to_scale)
		  {
		    /* a smaller scale: the dropped digits rounded half up, on the magnitude
		     * (numeric_coerce_num_to_num ()) */
		    int drop = x.scale - to_scale;

		    if (drop > NUMERIC_POW10_U128_MAX)
		      {
			x.coefficient = 0;
		      }
		    else
		      {
			const uint128_t p10 = numeric_pow10_u128.value[drop];
			const uint128_t rem = x.coefficient % p10;

			x.coefficient /= p10;
			if (rem / numeric_pow10_u128.value[drop - 1] >= 5)
			  {
			    x.coefficient += 1;
			  }
		      }
		    if (x.coefficient == 0)
		      {
			x.is_negative = false;
		      }
		    x.scale = to_scale;
		  }
		for (i = x.scale; i < to_scale; i++)
		  {
		    if (__builtin_mul_overflow (x.coefficient, (uint128_t) 10, &x.coefficient))
		      {
			return eb_fallback (plan, "NUMERIC cast over 128 bits");
		      }
		  }
		if (to_precision <= 38 && x.coefficient >= (uint128_t) bound)
		  {
		    /* more digits than the domain holds: the row path raises the overflow */
		    return eb_fallback (plan, "NUMERIC cast over domain digits");
		  }
		x.scale = to_scale;
		if (!eb_num_put (out, r, &x))
		  {
		    return eb_fallback (plan, "NUMERIC over 127 bits");
		  }
		out->isnull[r] = 0;
	      }
	    break;
	  }
	case EB_OP_I2F:
	  for (j = 0; j < n; j++)
	    {
	      int r = sel[j];

	      if ((mask != NULL && !mask[r]) || EB_NULL_AT (a, r))
		{
		  out->isnull[r] = 1;
		  continue;
		}
	      EB_F64_AT (out, r) = (double) EB_I64_AT (a, r);
	      out->isnull[r] = 0;
	    }
	  break;
	default:
	  /* ADD / SUB / MUL: the operands' fields read once (a char store may alias them), one loop per operator, the
	   * overflow gathered over the chunk -- the chunk goes to the row path either way */
	  if (step->etype == EB_I64 || step->etype == EB_F64)
	    {
	      const int am = (a->kind == EB_VK_SCALAR) ? 0 : ~0, cm = (c->kind == EB_VK_SCALAR) ? 0 : ~0;
	      const unsigned char *an = a->isnull, *cn = c->isnull;
	      unsigned char *on = out->isnull;
	      bool ovf = false;

	      if (step->etype == EB_I64)
		{
		  const int64_t *ad = (const int64_t *) a->data, *cd = (const int64_t *) c->data;
		  int64_t *od = (int64_t *) out->data;
		  const int64_t lo = (step->result_type == (unsigned char) DB_TYPE_INTEGER) ? DB_INT32_MIN
		    : (step->result_type == (unsigned char) DB_TYPE_SHORT) ? DB_INT16_MIN : INT64_MIN;
		  const int64_t hi = (step->result_type == (unsigned char) DB_TYPE_INTEGER) ? DB_INT32_MAX
		    : (step->result_type == (unsigned char) DB_TYPE_SHORT) ? DB_INT16_MAX : INT64_MAX;

#define EB_I64_STEP_LOOP(overflows) \
  do \
    { \
      for (j = 0; j < n; j++) \
	{ \
	  int r = sel[j]; \
	  int64_t z; \
	  if ((mask != NULL && !mask[r]) || an[r & am] || cn[r & cm]) \
	    { \
	      on[r] = 1; \
	      continue; \
	    } \
	  ovf |= (overflows) || z < lo || z > hi; \
	  od[r] = z; \
	  on[r] = 0; \
	} \
    } \
  while (0)
		  if (step->op == EB_OP_ADD)
		    {
		      EB_I64_STEP_LOOP (__builtin_add_overflow (ad[r & am], cd[r & cm], &z));
		    }
		  else if (step->op == EB_OP_SUB)
		    {
		      EB_I64_STEP_LOOP (__builtin_sub_overflow (ad[r & am], cd[r & cm], &z));
		    }
		  else if (step->op == EB_OP_MOD)
		    {
		      /* -1 apart: the lowest BIGINT divided by it traps */
		      EB_I64_STEP_LOOP ((z = (cd[r & cm] == 0) ? ad[r & am] : (cd[r & cm] == -1) ? 0
					 : ad[r & am] % cd[r & cm], false));
		    }
		  else
		    {
		      EB_I64_STEP_LOOP (__builtin_mul_overflow (ad[r & am], cd[r & cm], &z));
		    }
#undef EB_I64_STEP_LOOP
		  if (ovf)
		    {
		      return eb_fallback (plan, "integer overflow");
		    }
		}
	      else
		{
		  const double *ad = (const double *) a->data, *cd = (const double *) c->data;
		  double *od = (double *) out->data;

#define EB_F64_STEP_LOOP(OP) \
  do \
    { \
      for (j = 0; j < n; j++) \
	{ \
	  int r = sel[j]; \
	  double z; \
	  if ((mask != NULL && !mask[r]) || an[r & am] || cn[r & cm]) \
	    { \
	      on[r] = 1; \
	      continue; \
	    } \
	  z = ad[r & am] OP cd[r & cm]; \
	  ovf |= OR_CHECK_DOUBLE_OVERFLOW (z); \
	  od[r] = z; \
	  on[r] = 0; \
	} \
    } \
  while (0)
		  if (step->op == EB_OP_ADD)
		    {
		      EB_F64_STEP_LOOP (+);
		    }
		  else if (step->op == EB_OP_SUB)
		    {
		      EB_F64_STEP_LOOP (-);
		    }
		  else
		    {
		      EB_F64_STEP_LOOP (*);
		    }
#undef EB_F64_STEP_LOOP
		  if (ovf)
		    {
		      return eb_fallback (plan, "DOUBLE overflow");
		    }
		}
	    }
	  else if (a->kind != EB_VK_PTR && c->kind != EB_VK_PTR && out->etype == EB_NUM && out->scales != NULL)
	    {
	      /* both operands in vectors: the operation on the signed coefficients (eb_num_mul_signed (),
	       * eb_num_add_signed ()), without the sign-and-magnitude values numeric_agg_expr_mul () and
	       * numeric_agg_expr_add () take and the call for each row */
	      const int am = (a->kind == EB_VK_SCALAR) ? 0 : ~0, cm = (c->kind == EB_VK_SCALAR) ? 0 : ~0;
	      const unsigned char *an = a->isnull, *cn = c->isnull;
	      unsigned char *on = out->isnull;
	      __int128 *od = (__int128 *) out->data;
	      short *os = out->scales;

	      assert (EB_IS_NUM (a->etype) && EB_IS_NUM (c->etype));
#define EB_NUM_STEP_LOOP(operates) \
  do \
    { \
      for (j = 0; j < n; j++) \
	{ \
	  int r = sel[j], xs, ys, zs; \
	  __int128 x, y, z; \
	  if ((mask != NULL && !mask[r]) || an[r & am] || cn[r & cm]) \
	    { \
	      on[r] = 1; \
	      continue; \
	    } \
	  x = eb_num_signed (a, r & am, &xs); \
	  y = eb_num_signed (c, r & cm, &ys); \
	  if (!(operates)) \
	    { \
	      return eb_fallback (plan, "NUMERIC step too wide"); \
	    } \
	  od[r] = z; \
	  os[r] = (short) zs; \
	  on[r] = 0; \
	} \
    } \
  while (0)
	      if (step->op == EB_OP_MUL)
		{
		  EB_NUM_STEP_LOOP (eb_num_mul_signed (x, xs, y, ys, &z, &zs));
		}
	      else
		{
		  const bool negate = (step->op == EB_OP_SUB);
		  __int128 pow10 = 1;
		  int pow10_exp = 0;

		  EB_NUM_STEP_LOOP (eb_num_add_signed (x, xs, negate ? -y : y, ys, &z, &zs, &pow10, &pow10_exp));
		}
#undef EB_NUM_STEP_LOOP
	    }
	  else
	    {
	      for (j = 0; j < n; j++)
		{
		  int r = sel[j];
		  NUMERIC_AGG_EXPR_VAL x, y, z;
		  int gx, gy;
		  bool ok;

		  if (mask != NULL && !mask[r])
		    {
		      out->isnull[r] = 1;
		      continue;
		    }
		  /* the operands, pointed or decoded; then the word-domain operation itself */
		  gx = eb_num_load (plan, batch, a, r, &x);
		  gy = eb_num_load (plan, batch, c, r, &y);
		  if (gx < 0 || gy < 0)
		    {
		      return eb_fallback (plan, "undecodable pointed NUMERIC");
		    }
		  if (gx == 0 || gy == 0)
		    {
		      out->isnull[r] = 1;
		      continue;
		    }
		  if (step->op == EB_OP_MUL)
		    {
		      ok = numeric_agg_expr_mul (&x, &y, &z);
		    }
		  else
		    {
		      ok = numeric_agg_expr_add (&x, &y, step->op == EB_OP_SUB, &z);
		    }
		  if (!ok || !eb_num_put (out, r, &z))
		    {
		      return eb_fallback (plan, "NUMERIC step too wide");
		    }
		  out->isnull[r] = 0;
		}
	    }
	  break;
	}
    }
  assert (plan->mask_depth == 0);
  return NO_ERROR;
}

/*
 * eb_load_agg_strs () - read the cells of the MIN/MAX string operands for the rows the filter kept
 *   return: NO_ERROR, or EXPR_BATCH_FALLBACK for a cell the batch does not read
 *   plan(in), batch(in): the chunk
 *
 * The consumer accumulates into the accumulators and must not fail after the first: a cell that would send the chunk
 * to the row path does so here, before any accumulator changes.
 */
static int
eb_load_agg_strs (EXPR_BATCH_PLAN * plan, const EXPR_BATCH * batch)
{
  int c, j;

  for (c = 0; c < plan->n_cols; c++)
    {
      EB_COL *col = &plan->cols[c];

      if (!col->agg_read)
	{
	  continue;
	}
      for (j = 0; j < batch->n_sel; j++)
	{
	  int r = batch->sel[j];
	  const char *str = NULL;
	  int len = 0;
	  int got = eb_cell_str (col, r, eb_col_loc (plan, batch, c, r), &batch->layout[r], &str, &len);

	  if (got < 0)
	    {
	      return eb_fallback (plan, (got == -2) ? "a string the batch does not decompress"
				  : "a string the batch does not read from the record");
	    }
	  col->agg_str[r] = (got > 0) ? str : NULL;
	  col->agg_len[r] = len;
	}
    }
  return NO_ERROR;
}

/* expr_batch_run () over the chunk: the filter, then the operand steps over the rows it kept */
static int
eb_run_chunk (EXPR_BATCH_PLAN * plan, EXPR_BATCH * batch, THREAD_ENTRY * thread_p, struct val_descr *vd)
{
  int rc, i;

  memset (batch->rtf_rows, 0, sizeof (batch->rtf_rows));
  memset (batch->rtf_dropped, 0, sizeof (batch->rtf_dropped));
  if (batch->n_rows == 0)
    {
      batch->n_sel = 0;
      return NO_ERROR;
    }
  if (batch->n_rows > plan->cap)
    {
      return eb_fallback (plan, "chunk exceeds plan arrays");
    }
  for (i = 0; i < plan->n_cols; i++)
    {
      plan->cols[i].decoded = 0;
      if (plan->cols[i].scratch != NULL)
	{
	  plan->cols[i].scratch->n_rows = batch->n_rows;
	  if (plan->cols[i].scratch->slots != NULL)
	    {
	      /* the chunk's rows are new: every long string decompresses again on its first read */
	      memset (plan->cols[i].scratch->set, 0, (size_t) plan->cap);
	    }
	}
    }
  rc = eb_layout_rows (plan, batch);
  if (rc != NO_ERROR)
    {
      return rc;
    }
  /* The prologues (literal and host-variable steps) once per execution, where the row path
   * runs them: the filter's before its first row, the operand program's at the first row the
   * filter accepts -- a prologue that can fail (an overflowing "? + 1") must not fail a scan
   * whose filter rejects every row. */
  if (plan->filter != NULL)
    {
      rc = expr_scan_pred_prepare (plan->filter, thread_p, vd);
      if (rc != NO_ERROR)
	{
	  return rc;
	}
    }
  /* the leaves' constants are literals, host variables, the filter's prologue and the steps the row loop computes
   * once per execution (computed here first -- CBRD-28249): fixed for the scan, so the IN lists, their sort and the
   * string matchers are set up at its first chunk only */
  if (!plan->consts_loaded)
    {
      rc = eb_load_leaf_constants (plan, thread_p, vd);
      plan->consts_loaded = true;
      if (rc != NO_ERROR)
	{
	  plan->consts_why = (plan->fallback_why != NULL) ? plan->fallback_why : "unsupported filter constant";
	}
    }
  if (plan->consts_why != NULL)
    {
      return eb_fallback (plan, plan->consts_why);
    }
  rc = eb_filter (plan, batch, thread_p, vd);
  if (rc != NO_ERROR)
    {
      return rc;
    }
  if (batch->n_sel == 0)
    {
      return NO_ERROR;
    }
  if (plan->prog != NULL)
    {
      rc = expr_prog_prepare_execution (plan->prog, thread_p, vd);
      if (rc != NO_ERROR)
	{
	  return rc;
	}
    }
  rc = eb_load_scalars (plan, plan->n_rtf_vecs, plan->n_vecs);
  if (rc != NO_ERROR)
    {
      return rc;
    }
  rc = eb_extract (plan, batch, batch->sel, batch->n_sel, -1);
  if (rc != NO_ERROR)
    {
      return rc;
    }
  rc = eb_run_steps (plan, batch, plan->n_rtf_steps, plan->n_steps);
  if (rc != NO_ERROR)
    {
      return rc;
    }
  return eb_load_agg_strs (plan, batch);
}

int
expr_batch_run (EXPR_BATCH_PLAN * plan, EXPR_BATCH * batch, THREAD_ENTRY * thread_p, struct val_descr *vd)
{
  int err_before = er_errid_if_has_error ();
  int rc = eb_run_chunk (plan, batch, thread_p, vd);

  if (rc == EXPR_BATCH_FALLBACK && err_before == NO_ERROR && er_errid_if_has_error () != NO_ERROR)
    {
      /* The row path evaluates a chunk handed back to it again from its first row, and raises an error the chunk met
       * on a row (a filter term's, eb_filter (); a string that does not decompress) when it gets to that row.  It may
       * stop before -- a LIMIT, an EXISTS that has its row -- and the query would succeed with the error still set,
       * which a later step of the query asserts on (CBRD-28049): the chunk's error is cleared.  An error set before
       * the chunk is not the chunk's and stays (a warning is not one: NUMERIC arithmetic sets ER_IT_DATA_OVERFLOW as
       * a warning, and an error the chunk raised replaced it); an interrupt is not about the rows and goes up. */
      if (er_errid () == ER_INTERRUPTED)
	{
	  return ER_INTERRUPTED;
	}
      er_clear ();
    }
  if (batch->page_watcher != NULL && batch->page_watcher->page_was_unfixed)
    {
      /* The rows point into the page the watcher holds.  An ordered fix on this thread let the page go and fixed
       * it again since the watcher fixed it (pgbuf_ordered_fix (): page_was_unfixed), and an update in between may
       * have changed the bytes the chunk was evaluated on: the chunk goes to the row path as a declined one does,
       * which reads each row again from the page as it is now.  An error the chunk raised may come from those old
       * bytes too, so it is cleared and the row path raises it again if the rows still give it; an interrupt is
       * not about the rows and goes up as it is. */
      if (rc != NO_ERROR)
	{
	  if (er_errid () == ER_INTERRUPTED)
	    {
	      return rc;
	    }
	  er_clear ();
	}
      return eb_fallback (plan, "page unfixed during chunk");
    }
  return rc;
}

/* ---------------------------------------------------------------------------------------- */
/* the accumulators */

/* the DB_VALUE a row of this vector would have carried on the row path */
static void
eb_pack_dbv (const EXPR_BATCH_PLAN * plan, const EB_VEC * vec, int r, DB_VALUE * out)
{
  const EB_VEC_SRC *vs = &plan->vsrc[vec - plan->vecs];

  switch (vec->etype)
    {
    case EB_I64:
      {
	int64_t v = EB_I64_AT (vec, r);

	switch (vec->dbtype)
	  {
	  case DB_TYPE_SHORT:
	    db_make_short (out, (short) v);
	    break;
	  case DB_TYPE_INTEGER:
	    db_make_int (out, (int) v);
	    break;
	  case DB_TYPE_DATE:
	    {
	      DB_DATE d = (DB_DATE) v;

	      db_value_put_encoded_date (out, &d);
	      break;
	    }
	  default:
	    db_make_bigint (out, (DB_BIGINT) v);
	    break;
	  }
	break;
      }
    case EB_F64:
      if (vec->dbtype == DB_TYPE_FLOAT)
	{
	  db_make_float (out, (float) EB_F64_AT (vec, r));
	}
      else
	{
	  db_make_double (out, EB_F64_AT (vec, r));
	}
      break;
    default:
      {
	NUMERIC_AGG_EXPR_VAL nv;
	const NUMERIC_AGG_EXPR_VAL *num = &nv;

	eb_num_get (vec, r, &nv);
	if (vec->kind == EB_VK_COL || vs->packed_domain || vec->precs != NULL)
	  {
	    /* a stored column: the domain's precision and scale, as the record decode gives it; a shared value:
	     * the precision and scale its DB_VALUE had when it was read */
	    unsigned char buf[DB_NUMERIC_BUF_SIZE];
	    uint128_t c = num->coefficient;
	    int precision = (vec->precs != NULL) ? vec->precs[EB_IDX (vec, r)] : vs->precision;
	    int scale = (vec->precs != NULL) ? num->scale : vs->scale;
	    const bool is_float = (vec->precs != NULL && (precision & EB_PREC_FLOAT) != 0);
	    int i;

	    for (i = DB_NUMERIC_BUF_SIZE - 1; i >= 0; i--)
	      {
		buf[i] = (unsigned char) (c & 0xFF);
		c >>= 8;
	      }
	    precision &= ~EB_PREC_FLOAT;
	    db_make_numeric (out, buf, precision, scale, DB_NUMERIC_BUF_SIZE, num->is_negative,
			     is_float ? precision : numeric_get_precision_digits (buf), is_float);
	  }
	else
	  {
	    /* a computed value: the floating NUMERIC the fused path packs */
	    numeric_agg_expr_to_dbv (num, out);
	  }
	break;
      }
    }
}

bool
expr_batch_proj_active (const EXPR_BATCH_PLAN * plan)
{
  return plan != NULL && plan->n_proj_vec > 0;
}

bool
expr_batch_proj_needs_values (const EXPR_BATCH_PLAN * plan)
{
  return plan->n_proj_rows > 0;
}

bool
expr_batch_proj_row (const EXPR_BATCH_PLAN * plan, int r, valptr_list_node * list, bool columns_too)
{
  int i;

  if (plan->proj_prog != NULL && (list->eval_prog_state != 1 || list->eval_prog != plan->proj_prog))
    {
      return false;
    }
  for (i = 0; i < plan->n_proj; i++)
    {
      const EB_PROJ *pr = &plan->proj[i];

      if (pr->vec < 0 || pr->target == NULL || (!pr->is_root && !columns_too))
	{
	  continue;
	}
      if (plan->vecs[pr->vec].isnull[EB_IDX (&plan->vecs[pr->vec], r)])
	{
	  db_make_null (pr->target);
	}
      else
	{
	  eb_pack_dbv (plan, &plan->vecs[pr->vec], r, pr->target);
	}
    }
  if (plan->proj_prog != NULL)
    {
      list->eval_prog_row_external = true;
    }
  return true;
}

bool
expr_batch_hbuild_direct (const EXPR_BATCH_PLAN * plan)
{
  return plan != NULL && plan->hbuild_direct;
}

bool
expr_batch_hbuild_all_fixed (const EXPR_BATCH_PLAN * plan)
{
  return plan != NULL && plan->hbuild_direct && plan->hbuild_all_fixed;
}

int
expr_batch_hbuild_col_count (const EXPR_BATCH_PLAN * plan)
{
  return (plan != NULL && plan->hbuild_direct) ? plan->n_hbuild_cols : 0;
}

void
expr_batch_hbuild_col_views (const EXPR_BATCH_PLAN * plan, EXPR_BATCH_HBUILD_COL_VIEW * views, int max_cols)
{
  int n = MIN (plan->n_hbuild_cols, max_cols);

  for (int i = 0; i < n; i++)
    {
      const EB_HBUILD_COL *hc = &plan->hbuild_cols[i];
      const EB_VEC *v = &plan->vecs[hc->vec];

      views[i].kind = hc->kind;
      views[i].dbtype = hc->dbtype;
      views[i].is_scalar = (v->kind == EB_VK_SCALAR);
      views[i].data = (hc->kind != EB_HBC_VAR_PACK) ? v->data : NULL;
      views[i].isnull = (hc->kind != EB_HBC_VAR_PACK) ? v->isnull : NULL;
    }
}

/* Hash one decoded/expression/string key vector element as mht_valhash64 () hashes the key value.
 * Returns 1 with *tmp_out set, 0 if NULL, -1 to fallback chunk atomically to the row path. */
static inline int
eb_hbuild_hash_one_key (const EXPR_BATCH_PLAN * plan, const EXPR_BATCH * batch, const EB_RTF_KEY * rk, int r,
			UINT64 * tmp_out)
{
  const EB_VEC *v = &plan->vecs[rk->vec];

  if (rk->mode == EB_RTF_KEY_STR)
    {
      return eb_rtf_hash_one_key (plan, batch, rk, r, tmp_out);
    }

  const int idx = EB_IDX (v, r);
  if (v->isnull[idx])
    {
      return 0;
    }

  switch (rk->mode)
    {
    case EB_RTF_KEY_INT64:
      *tmp_out = mht_hash_int64 (((const int64_t *) v->data)[idx]);
      return 1;

    case EB_RTF_KEY_NUM:
      *tmp_out = eb_num_hash (v, idx);
      return 1;

    case EB_RTF_KEY_DOUBLE:
      {
	double dv = (v->etype == EB_I64) ? (double) ((const int64_t *) v->data)[idx] : ((const double *) v->data)[idx];
	*tmp_out = mht_hash_double (dv);
	return 1;
      }

    default:
      return -1;
    }
}

int
expr_batch_hbuild_hash_chunk (EXPR_BATCH_PLAN * plan, const EXPR_BATCH * batch, int *kept_rows, UINT32 * kept_h32,
			      int *n_kept_out, int *n_null_out)
{
  const int *sel = batch->sel;
  const int n_sel = batch->n_sel;
  const int key_cnt = plan->n_hbuild_keys;
  int n_kept = 0;
  int n_null = 0;

  if (key_cnt == 1 && plan->hbuild_keys[0].mode == EB_RTF_KEY_INT64
      && plan->vecs[plan->hbuild_keys[0].vec].kind != EB_VK_SCALAR)
    {
      const EB_VEC *v = &plan->vecs[plan->hbuild_keys[0].vec];
      const int64_t *vals = (const int64_t *) v->data;
      const unsigned char *isnull = v->isnull;
      for (int j = 0; j < n_sel; j++)
	{
	  int r = sel[j];
	  if (isnull[r])
	    {
	      n_null++;
	      continue;
	    }
	  kept_rows[n_kept] = r;
	  kept_h32[n_kept] = mht_foldhash64_to_32 (mht_hash_int64 (vals[r]));
	  n_kept++;
	}
    }
  else if (key_cnt == 2 && plan->hbuild_keys[0].mode == EB_RTF_KEY_INT64
	   && plan->hbuild_keys[1].mode == EB_RTF_KEY_INT64
	   && plan->vecs[plan->hbuild_keys[0].vec].kind != EB_VK_SCALAR
	   && plan->vecs[plan->hbuild_keys[1].vec].kind != EB_VK_SCALAR)
    {
      const int64_t *v0 = (const int64_t *) plan->vecs[plan->hbuild_keys[0].vec].data;
      const unsigned char *n0 = plan->vecs[plan->hbuild_keys[0].vec].isnull;
      const int64_t *v1 = (const int64_t *) plan->vecs[plan->hbuild_keys[1].vec].data;
      const unsigned char *n1 = plan->vecs[plan->hbuild_keys[1].vec].isnull;
      for (int j = 0; j < n_sel; j++)
	{
	  int r = sel[j];
	  if (n0[r] | n1[r])
	    {
	      n_null++;
	      continue;
	    }
	  kept_rows[n_kept] = r;
	  kept_h32[n_kept] = mht_foldhash64_to_32 (mht_combinehash64 (mht_hash_int64 (v0[r]), mht_hash_int64 (v1[r])));
	  n_kept++;
	}
    }
  else
    {
      for (int j = 0; j < n_sel; j++)
	{
	  int r = sel[j];
	  UINT64 h64 = 0;
	  bool is_null = false;
	  for (int k = 0; k < key_cnt; k++)
	    {
	      UINT64 tmp = 0;
	      int got = eb_hbuild_hash_one_key (plan, batch, &plan->hbuild_keys[k], r, &tmp);
	      if (got < 0)
		{
		  return eb_fallback (plan, "unhashable hash build key");
		}
	      if (got == 0)
		{
		  is_null = true;
		  break;
		}
	      h64 = mht_combinehash64 (h64, tmp);
	    }
	  if (is_null)
	    {
	      n_null++;
	      continue;
	    }
	  kept_rows[n_kept] = r;
	  kept_h32[n_kept] = mht_foldhash64_to_32 (h64);
	  n_kept++;
	}
    }

  /* Pre-validate (and decompress into scratch) any EB_STR payload columns before the consumer mutates state,
   * guaranteeing atomic EXPR_BATCH_FALLBACK with zero partial inserts. */
  if (!plan->hbuild_all_fixed && n_kept > 0)
    {
      for (int c = key_cnt; c < plan->n_hbuild_cols; c++)
	{
	  int col_idx = plan->hbuild_cols[c].col;
	  if (col_idx < 0)
	    {
	      continue;
	    }
	  const EB_COL *col = &plan->cols[col_idx];
	  for (int m = 0; m < n_kept; m++)
	    {
	      int r = kept_rows[m];
	      const char *str = NULL;
	      int len = 0;
	      if (eb_cell_str (col, r, eb_col_loc (plan, batch, col_idx, r), &batch->layout[r], &str, &len) < 0)
		{
		  return eb_fallback (plan, "undecodable string column");
		}
	    }
	}
    }

  *n_kept_out = n_kept;
  *n_null_out = n_null;
  return NO_ERROR;
}

bool
expr_batch_hbuild_pack_col (const EXPR_BATCH_PLAN * plan, const EXPR_BATCH * batch, int col_idx, int r, DB_VALUE * out)
{
  const EB_HBUILD_COL *hc = &plan->hbuild_cols[col_idx];
  const EB_VEC *v = &plan->vecs[hc->vec];

  if (v->etype == EB_STR)
    {
      const EB_COL *col = &plan->cols[hc->col];
      const EB_VEC_SRC *vs = &plan->vsrc[hc->vec];
      const char *str = NULL;
      int len = 0;
      int got = eb_cell_str (col, r, eb_col_loc (plan, batch, hc->col, r), &batch->layout[r], &str, &len);
      assert (got >= 0);
      if (got <= 0)
	{
	  db_make_null (out);
	  return false;
	}
      if (hc->dbtype == DB_TYPE_CHAR)
	{
	  db_make_char (out, vs->precision, str, len, col->codeset, col->collation);
	}
      else
	{
	  db_make_varchar (out, vs->precision, str, len, col->codeset, col->collation);
	}
      return true;
    }

  if (v->isnull[EB_IDX (v, r)])
    {
      db_make_null (out);
      return false;
    }
  eb_pack_dbv (plan, v, r, out);
  return true;
}

void
expr_batch_row_restore_shared (const EXPR_BATCH_PLAN * plan, int r)
{
  int i;

  if (plan == NULL || plan->n_shared_rows == 0)
    {
      return;
    }
  for (i = 0; i < plan->n_shared; i++)
    {
      const EB_SHARE *sh = &plan->shared[i];

      if (sh->vec < 0 || sh->in_prologue)
	{
	  continue;
	}
      if (plan->vecs[sh->vec].isnull[r])
	{
	  db_make_null (sh->slot);
	}
      else
	{
	  eb_pack_dbv (plan, &plan->vecs[sh->vec], r, sh->slot);
	}
    }
}

bool
expr_batch_agg_covered (const EXPR_BATCH_PLAN * plan, int node_ord)
{
  return node_ord >= 0 && node_ord < plan->n_aggs && plan->aggs[node_ord].covered != 0;
}

int
expr_batch_agg_count (const EXPR_BATCH_PLAN * plan, const EXPR_BATCH * batch, int node_ord)
{
  const EB_AGG *a = &plan->aggs[node_ord];
  const EB_VEC *v;
  int j, cnt = 0;

  if (a->vec < 0)
    {
      return batch->n_sel;	/* COUNT(*) */
    }
  v = &plan->vecs[a->vec];
  for (j = 0; j < batch->n_sel; j++)
    {
      cnt += !EB_NULL_AT (v, batch->sel[j]);
    }
  return cnt;
}

bool
expr_batch_agg_next_value (const EXPR_BATCH_PLAN * plan, const EXPR_BATCH * batch, int node_ord, int *pos,
			   DB_VALUE * out)
{
  const EB_AGG *a = &plan->aggs[node_ord];
  const EB_VEC *v = &plan->vecs[a->vec];
  int j;

  for (j = *pos; j < batch->n_sel; j++)
    {
      int r = batch->sel[j];

      if (!EB_NULL_AT (v, r))
	{
	  eb_pack_dbv (plan, v, r, out);
	  *pos = j + 1;
	  return true;
	}
    }
  *pos = batch->n_sel;
  return false;
}

/* one NUMERIC value into the accumulator, the row path's add (numeric_sum_acc_add_dbv () without the DB_VALUE) */
static inline int
eb_agg_sum_numeric_one (const EB_VEC * v, int r, SUM_ACC * sum)
{
  NUMERIC_AGG_EXPR_VAL nv;

  eb_num_get (v, r, &nv);
  return numeric_sum_acc_add_expr_val (sum, &nv);
}

/* NUMERIC SUM/AVG over the selection from position pos: the values go into a signed 128-bit partial, a run of
 * one scale at a time, and each run is added to the accumulator once (numeric_sum_acc_add_expr_val ()), which
 * leaves the accumulator as the per-value adds would.  The accumulator's add aligns the scales, adds the
 * magnitudes with their signs and keeps the exact sum while it stays below 10^41 digits, rounding through a
 * DB_VALUE add past that; exact adds commute, so a run's sum adds as its values do as long as every running sum
 * the per-value adds would have formed is exact.  A run is taken only when that is sure: the accumulator's
 * magnitude fits 127 bits (words[0] == 0, words[1] below 2^63), its scale is the run's (or it is zero at a lower
 * scale, which the run's first value raises as the per-value add does), and each value joins the partial under an
 * overflow check -- so |partial| < 2^127, every running sum is below 2^128 < 10^41, and no per-value add would
 * have rounded.  An overflow or another scale ends the run (flushed, exact by the same argument) and the next
 * starts at that value; a value no run can start at is added as the row path adds it.  NULLs are skipped;
 * n_added counts the values added. */
static int
eb_agg_sum_numeric (const EB_VEC * v, const EXPR_BATCH * batch, int pos, SUM_ACC * sum, INT64 * n_added)
{
  const __int128 i128_min = (-(((__int128) 1) << 126)) * 2;	/* -2^127: its magnitude is not a signed value */
  INT64 n = 0;
  int j = pos;

  while (j < batch->n_sel)
    {
      __int128 part = 0;
      int n_part = 0, scale = 0;
      bool run = (sum->v.words[0] == 0 && sum->v.words[1] < ((uint64_t) 1 << 63));

      for (; run && j < batch->n_sel; j++)
	{
	  int r = batch->sel[j];
	  NUMERIC_AGG_EXPR_VAL nv;
	  __int128 x, next;

	  if (EB_NULL_AT (v, r))
	    {
	      continue;
	    }
	  eb_num_get (v, r, &nv);
	  if (n_part == 0)
	    {
	      scale = nv.scale;
	      if (sum->scale != scale && !(sum->scale < scale && sum->v.words[1] == 0 && sum->v.words[2] == 0))
		{
		  /* the accumulator would widen (its magnitude times a power of ten): the row path's add decides */
		  break;
		}
	    }
	  else if (nv.scale != scale)
	    {
	      break;
	    }
	  x = nv.is_negative ? -(__int128) nv.coefficient : (__int128) nv.coefficient;
	  if (__builtin_add_overflow (part, x, &next) || next == i128_min)
	    {
	      break;
	    }
	  part = next;
	  n_part++;
	}
      if (n_part > 0)
	{
	  NUMERIC_AGG_EXPR_VAL pv;

	  pv.coefficient = (uint128_t) ((part < 0) ? -part : part);
	  pv.scale = scale;
	  pv.is_negative = (part < 0);
	  if (numeric_sum_acc_add_expr_val (sum, &pv) != NO_ERROR)
	    {
	      *n_added = n;
	      return ER_FAILED;
	    }
	  n += n_part;
	  continue;
	}
      if (j < batch->n_sel)
	{
	  int r = batch->sel[j++];

	  if (EB_NULL_AT (v, r))
	    {
	      continue;
	    }
	  if (eb_agg_sum_numeric_one (v, r, sum) != NO_ERROR)
	    {
	      *n_added = n;
	      return ER_FAILED;
	    }
	  n++;
	}
    }
  *n_added = n;
  return NO_ERROR;
}

int
expr_batch_agg_sum_rest (const EXPR_BATCH_PLAN * plan, const EXPR_BATCH * batch, int node_ord, int pos, SUM_ACC * sum,
			 INT64 * n_added)
{
  const EB_AGG *a = &plan->aggs[node_ord];
  const EB_VEC *v = &plan->vecs[a->vec];
  int j;
  INT64 n = 0;

  assert (sum->is_active && sum->sum_type == sum_acc_sum_type_for ((DB_TYPE) v->dbtype));
  if (v->dbtype == DB_TYPE_NUMERIC)
    {
      return eb_agg_sum_numeric (v, batch, pos, sum, n_added);
    }
  /* the typed adds of qdata_sum_acc_add_dbv (), without the DB_VALUE; the same overflow checks per value, in the
   * same order.  The type is chosen once and the sum kept in a local, written back once (or at the overflow) */
#define EB_SUM_INT_LOOP(overflows) \
  do \
    { \
      INT64 acc = sum->v.int_sum; \
      for (j = pos; j < batch->n_sel; j++) \
	{ \
	  int r = batch->sel[j]; \
	  if (EB_NULL_AT (v, r)) \
	    { \
	      continue; \
	    } \
	  if (overflows) \
	    { \
	      sum->v.int_sum = acc; \
	      goto overflow; \
	    } \
	  n++; \
	} \
      sum->v.int_sum = acc; \
    } \
  while (0)
  switch (v->dbtype)
    {
    case DB_TYPE_SHORT:
      EB_SUM_INT_LOOP ((acc += EB_I64_AT (v, r), OR_CHECK_SHORT_OVERFLOW (acc)));
      break;
    case DB_TYPE_INTEGER:
      EB_SUM_INT_LOOP ((acc += EB_I64_AT (v, r), OR_CHECK_INT_OVERFLOW (acc)));
      break;
    case DB_TYPE_BIGINT:
      EB_SUM_INT_LOOP (__builtin_add_overflow (acc, EB_I64_AT (v, r), &acc));
      break;
    case DB_TYPE_FLOAT:
    case DB_TYPE_DOUBLE:
      {
	double acc = sum->v.dbl_sum;

	for (j = pos; j < batch->n_sel; j++)
	  {
	    int r = batch->sel[j];

	    if (EB_NULL_AT (v, r))
	      {
		continue;
	      }
	    acc += EB_F64_AT (v, r);
	    if (OR_CHECK_DOUBLE_OVERFLOW (acc))
	      {
		sum->v.dbl_sum = acc;
		goto overflow;
	      }
	    n++;
	  }
	sum->v.dbl_sum = acc;
      }
      break;
    default:
      assert (false);
      *n_added = n;
      return ER_FAILED;
    }
#undef EB_SUM_INT_LOOP
  *n_added = n;
  return NO_ERROR;

overflow:
  *n_added = n;
  sum->is_active = false;
  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_OVERFLOW_ADDITION, 0);
  return ER_QPROC_OVERFLOW_ADDITION;
}

DB_TYPE
expr_batch_agg_type (const EXPR_BATCH_PLAN * plan, int node_ord)
{
  const EB_AGG *a = &plan->aggs[node_ord];

  return (a->vec >= 0) ? (DB_TYPE) plan->vecs[a->vec].dbtype : DB_TYPE_NULL;
}

/* a NUMERIC coefficient raised by 10^d: false, *c untouched, where it no longer fits, so its magnitude passes any
 * coefficient */
static inline bool
eb_num_raise (__int128 * c, int d)
{
  __int128 z;

  if (*c == 0)
    {
      return true;
    }
  if (d > NUMERIC_POW10_U128_MAX || __builtin_mul_overflow (*c, eb_pow10_i128 (d), &z))
    {
      return false;
    }
  *c = z;
  return true;
}

/* the order of two NUMERIC elements as numeric_db_value_compare () gives it: their values, whatever their scales */
static inline int
eb_num_order (__int128 x, int xs, __int128 y, int ys)
{
  if (xs < ys && !eb_num_raise (&x, ys - xs))
    {
      return (x > 0) ? 1 : -1;
    }
  if (ys < xs && !eb_num_raise (&y, xs - ys))
    {
      return (y > 0) ? -1 : 1;
    }
  return (x > y) - (x < y);
}

/* the chunk's extreme row of a NUMERIC vector, -1 when every value is NULL */
static int
eb_extremum_num (const EB_VEC * v, const EXPR_BATCH * batch, bool is_min, int *cnt)
{
  int j, best = -1, best_s = 0, s, n = 0;
  __int128 best_c = 0, c;

  for (j = 0; j < batch->n_sel; j++)
    {
      int r = batch->sel[j];
      int o;

      if (EB_NULL_AT (v, r))
	{
	  continue;
	}
      n++;
      c = eb_num_signed (v, EB_IDX (v, r), &s);
      if (best < 0)
	{
	  best = r;
	  best_c = c;
	  best_s = s;
	  continue;
	}
      o = (v->scales == NULL) ? (c > best_c) - (c < best_c) : eb_num_order (c, s, best_c, best_s);
      if (is_min ? (o < 0) : (o > 0))
	{
	  best = r;
	  best_c = c;
	  best_s = s;
	}
    }
  *cnt = n;
  return best;
}

/* row r's string cell of a MIN/MAX operand (eb_load_agg_strs () read it), pointing into the record */
static void
eb_pack_agg_str (const EXPR_BATCH_PLAN * plan, int vec, int r, DB_VALUE * out)
{
  const EB_COL *col = &plan->cols[plan->vecs[vec].col];
  const EB_VEC_SRC *vs = &plan->vsrc[vec];

  if (col->type == DB_TYPE_CHAR)
    {
      db_make_char (out, vs->precision, col->agg_str[r], col->agg_len[r], col->codeset, col->collation);
    }
  else
    {
      db_make_varchar (out, vs->precision, col->agg_str[r], col->agg_len[r], col->codeset, col->collation);
    }
}

/* the chunk's extreme row of a string column (eb_load_agg_strs () read its cells), compared as the row path's
 * cmpval () does (QSTR_COMPARE ()): trailing spaces ignored between two CHARs or by the parameter */
static int
eb_extremum_str (const EB_COL * col, const EXPR_BATCH * batch, bool is_min, int *cnt)
{
  static const bool ti_param = prm_get_bool_value (PRM_ID_IGNORE_TRAILING_SPACE);
  const bool ti = ti_param || col->type == DB_TYPE_CHAR;
  const LANG_COLLATION *lc = lang_get_collation (col->collation);
  const char *best_str = NULL;
  int j, o, best = -1, best_len = 0, n = 0;

  for (j = 0; j < batch->n_sel; j++)
    {
      int r = batch->sel[j];
      const char *str = col->agg_str[r];

      if (str == NULL)
	{
	  continue;
	}
      n++;
      if (best < 0)
	{
	  best = r;
	  best_str = str;
	  best_len = col->agg_len[r];
	  continue;
	}
      o =
	lc->fastcmp (lc, (const unsigned char *) str, col->agg_len[r], (const unsigned char *) best_str, best_len, ti);
      if (is_min ? (o < 0) : (o > 0))
	{
	  best = r;
	  best_str = str;
	  best_len = col->agg_len[r];
	}
    }
  *cnt = n;
  return best;
}

int
expr_batch_agg_extremum (const EXPR_BATCH_PLAN * plan, const EXPR_BATCH * batch, int node_ord, bool is_min,
			 DB_VALUE * out)
{
  const EB_AGG *a = &plan->aggs[node_ord];
  const EB_VEC *v = &plan->vecs[a->vec];
  int j, best = -1, cnt = 0;
  int64_t best_val = 0;

  /* a strict comparison keeps the first of equal values, as the row path's cmpval () > 0 / < 0 does */
  if (v->etype == EB_STR)
    {
      best = eb_extremum_str (&plan->cols[v->col], batch, is_min, &cnt);
      if (best >= 0)
	{
	  eb_pack_agg_str (plan, a->vec, best, out);
	}
      return cnt;
    }
  if (EB_IS_NUM (v->etype) && !(v->etype == EB_N64 && v->scales == NULL))
    {
      best = eb_extremum_num (v, batch, is_min, &cnt);
      if (best >= 0)
	{
	  eb_pack_dbv (plan, v, best, out);
	}
      return cnt;
    }
  for (j = 0; j < batch->n_sel; j++)
    {
      int r = batch->sel[j];
      int64_t x;

      if (EB_NULL_AT (v, r))
	{
	  continue;
	}
      /* an EB_N64 column's coefficients, one scale for all, order as its values */
      x = EB_I64_AT (v, r);
      if (best < 0 || (is_min ? (x < best_val) : (x > best_val)))
	{
	  best = r;
	  best_val = x;
	}
      cnt++;
    }
  if (best >= 0)
    {
      eb_pack_dbv (plan, v, best, out);
    }
  return cnt;
}

/*
 * expr_batch_agg_value_at () - row r's operand value of an aggregate node, as the row path would pass it
 *   return: false when the value is NULL (out untouched)
 *   plan(in), batch(in): the chunk, run
 *   node_ord(in): the aggregate's position in its list
 *   r(in): the row
 *   out(out): the value (a string points into the record)
 */
bool
expr_batch_agg_value_at (const EXPR_BATCH_PLAN * plan, const EXPR_BATCH * batch, int node_ord, int r, DB_VALUE * out)
{
  const EB_AGG *a = &plan->aggs[node_ord];
  const EB_VEC *v = &plan->vecs[a->vec];

  if (v->etype == EB_STR)
    {
      if (plan->cols[v->col].agg_str[r] == NULL)
	{
	  return false;
	}
      eb_pack_agg_str (plan, a->vec, r, out);
      return true;
    }
  if (EB_NULL_AT (v, r))
    {
      return false;
    }
  eb_pack_dbv (plan, v, r, out);
  return true;
}

/*
 * expr_batch_agg_scatter () - accumulate rows of many groups into their own groups' accumulators
 *   return: NO_ERROR, or the overflow the row path's add raises
 *   plan(in), batch(in): the chunk, run
 *   node_ord(in): the aggregate's position in its list
 *   function(in): its FUNC_CODE: COUNT(*), COUNT, SUM or AVG
 *   rows(in): the rows, in row order
 *   accs(in): accs[t] is the accumulator array of row t's group
 *   n(in): the rows
 *   pos(in/out): the first row to take; on return n, or the SUM/AVG row whose accumulator the caller must open
 *   grown(out): grown[t] set when row t changed its accumulator's DB_VALUE size
 */
int
expr_batch_agg_scatter (const EXPR_BATCH_PLAN * plan, const EXPR_BATCH * batch, int node_ord, int function,
			const int *rows, cubxasl::aggregate_accumulator * const *accs, int n, int *pos,
			unsigned char *grown)
{
  const EB_AGG *a = &plan->aggs[node_ord];
  const EB_VEC *v = (a->vec >= 0) ? &plan->vecs[a->vec] : NULL;
  DB_TYPE want;
  int t = *pos;

  if (function == PT_COUNT_STAR)
    {
      for (; t < n; t++)
	{
	  cubxasl::aggregate_accumulator * acc = &accs[t][node_ord];

	  acc->curr_cnt += (acc->shared_from == 0) ? 1 : 0;
	}
      *pos = n;
      return NO_ERROR;
    }
  if (function == PT_COUNT)
    {
      for (; t < n; t++)
	{
	  cubxasl::aggregate_accumulator * acc = &accs[t][node_ord];

	  if (acc->shared_from > 0 || EB_NULL_AT (v, rows[t]))
	    {
	      continue;
	    }
	  if (acc->curr_cnt < 1)
	    {
	      db_make_bigint (acc->value, 1);
	      grown[t] = 1;
	    }
	  else
	    {
	      db_make_bigint (acc->value, db_get_bigint (acc->value) + 1);
	    }
	  acc->curr_cnt++;
	}
      *pos = n;
      return NO_ERROR;
    }

  /* SUM/AVG: the adds of expr_batch_agg_sum_rest (), a value at a time into its row's group */
  assert (function == PT_SUM || function == PT_AVG);
  want = sum_acc_agg_sum_type_for ((DB_TYPE) v->dbtype);
  for (; t < n; t++)
    {
      int r = rows[t];
      cubxasl::aggregate_accumulator * acc = &accs[t][node_ord];
      SUM_ACC *sum = &acc->sum_acc;
      bool over;

      if (acc->shared_from > 0 || EB_NULL_AT (v, r))
	{
	  continue;
	}
      if (!sum->is_active || sum->sum_type != want)
	{
	  *pos = t;
	  return NO_ERROR;
	}
      switch (v->dbtype)
	{
	case DB_TYPE_SHORT:
	  sum->v.int_sum += EB_I64_AT (v, r);
	  over = OR_CHECK_SHORT_OVERFLOW (sum->v.int_sum);
	  break;
	case DB_TYPE_INTEGER:
	  sum->v.int_sum += EB_I64_AT (v, r);
	  over = OR_CHECK_INT_OVERFLOW (sum->v.int_sum);
	  break;
	case DB_TYPE_BIGINT:
	  over = __builtin_add_overflow (sum->v.int_sum, EB_I64_AT (v, r), &sum->v.int_sum);
	  break;
	case DB_TYPE_FLOAT:
	case DB_TYPE_DOUBLE:
	  sum->v.dbl_sum += EB_F64_AT (v, r);
	  over = OR_CHECK_DOUBLE_OVERFLOW (sum->v.dbl_sum);
	  break;
	case DB_TYPE_NUMERIC:
	  if (eb_agg_sum_numeric_one (v, r, sum) != NO_ERROR)
	    {
	      return ER_FAILED;
	    }
	  over = false;
	  break;
	default:
	  assert (false);
	  return ER_FAILED;
	}
      if (over)
	{
	  sum->is_active = false;
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_OVERFLOW_ADDITION, 0);
	  return ER_QPROC_OVERFLOW_ADDITION;
	}
      acc->curr_cnt++;
    }
  *pos = n;
  return NO_ERROR;
}

/* ---------------------------------------------------------------------------------------- */

/* ---------------------------------------------------------------------------------------- */
/* chunks between nodes */

void
expr_chunk_node_init (EXPR_CHUNK_NODE * node, const char *name, EXPR_CHUNK_CONSUME consume, void *state,
		      EXPR_CHUNK_NODE * next)
{
  node->name = name;
  node->consume = consume;
  node->next = next;
  node->state = state;
  node->chunks = 0;
  node->rows = 0;
}

int
expr_chunk_push (THREAD_ENTRY * thread_p, EXPR_CHUNK_NODE * node, EXPR_BATCH_PLAN * plan, EXPR_BATCH * batch)
{
  if (node == NULL)
    {
      return NO_ERROR;
    }
  node->chunks++;
  node->rows += batch->n_rows;
  return node->consume (thread_p, node, plan, batch);
}

int
expr_chunk_eval_consume (THREAD_ENTRY * thread_p, EXPR_CHUNK_NODE * node, EXPR_BATCH_PLAN * plan, EXPR_BATCH * batch)
{
  int rc = expr_batch_run (plan, batch, thread_p, (struct val_descr *) node->state);

  if (rc != NO_ERROR || batch->n_sel == 0)
    {
      return rc;
    }
  return expr_chunk_push (thread_p, node->next, plan, batch);
}

const char *
expr_batch_fallback_why (const EXPR_BATCH_PLAN * plan)
{
  return (plan != NULL) ? plan->fallback_why : NULL;
}

/* A page in, taken or handed back.  A scan whose pages keep going to the row path pays for the batch's
 * collection and run on each before the row path walks it again: once EB_GIVE_UP_MIN_PAGES pages are in and more
 * than half of them went that way, the plan gives up and the pages after them go to the row path without a try
 * (scan_batch_collect_chunk ()); the trace's last cause says so.  A page handed over at a record whose visible
 * version is not on the page (off_page: relocated, overflow, an older version in the log) is the heap's, not the
 * plan's: the rows before that record were taken, and the row path walks only the rest.  Such pages stay out of
 * both counts, so that a table whose records grew out of their pages keeps its batch. */
void
expr_batch_plan_note_page (EXPR_BATCH_PLAN * plan, bool fallback, bool off_page)
{
  INT64 tried, declined;

  if (plan != NULL)
    {
      assert (fallback || !off_page);
      plan->pages++;
      plan->pages_fallback += fallback ? 1 : 0;
      if (off_page)
	{
	  plan->pages_off_page++;
	  plan->fallback_why = EXPR_BATCH_WHY_OFF_PAGE;
	}
      tried = plan->pages - plan->pages_off_page;
      declined = plan->pages_fallback - plan->pages_off_page;
      if (!plan->gave_up && tried >= EB_GIVE_UP_MIN_PAGES && declined * 2 > tried)
	{
	  plan->gave_up = true;
	  plan->fallback_why = "gave up: most early pages fell back";
	}
    }
}

bool
expr_batch_plan_gave_up (const EXPR_BATCH_PLAN * plan)
{
  return plan != NULL && plan->gave_up;
}

const REPR_ID *
expr_batch_plan_repids (const EXPR_BATCH_PLAN * plan, int *n)
{
  if (plan == NULL || plan->n_reprs == 0)
    {
      *n = 0;
      return NULL;
    }
  *n = plan->n_reprs;
  return plan->repids;
}

/* the plan's representations and its rejected list: is repid among them (its index, or -1) */
static int
eb_repr_known (const EXPR_BATCH_PLAN * plan, REPR_ID repid, bool * rejected)
{
  int i;

  *rejected = false;
  for (i = 0; i < plan->n_reprs; i++)
    {
      if (plan->repids[i] == repid)
	{
	  return i;
	}
    }
  for (i = 0; i < plan->n_rejected; i++)
    {
      if (plan->rejected[i] == repid)
	{
	  *rejected = true;
	  break;
	}
    }
  return -1;
}

/* the attribute of a representation with this id, or NULL */
static const OR_ATTRIBUTE *
eb_repr_attr (const OR_CLASSREP * rep, ATTR_ID attrid)
{
  int i;

  for (i = 0; i < rep->n_attributes; i++)
    {
      if (rep->attributes[i].id == attrid)
	{
	  return &rep->attributes[i];
	}
    }
  return NULL;
}

/* A representation the scan met is learned when every column and key of the plan is present in it with the
 * type, width and domain (precision, scale, codeset, collation) the plan was built for, so that the cell readers
 * read a record of it as they read one of entry 0: then its locators make a new entry.  Anything else -- a column
 * the representation lacks (the row path supplies its default value), a column of another type or domain, the
 * table full, the representation unreadable -- rejects it, and the rejected id is remembered so it is not fetched
 * again (the row path takes a page from its first record).  NO_ERROR when the representation is (now) decoded, ER_FAILED
 * when it is not; no error is set either way (a capability, not a fault) -- but an interrupt the class record's fix
 * met, ER_INTERRUPTED, which stays set and goes up, the representation neither learned nor rejected. */
int
expr_batch_plan_learn_repr (THREAD_ENTRY * thread_p, EXPR_BATCH_PLAN * plan, REPR_ID repid)
{
  OR_CLASSREP *rep = NULL;
  EB_REPR *e;
  EB_LOC *cols = NULL, *keys = NULL;
  int idx_incache = -1;
  bool rejected = false;
  bool ok = true;
  int err_before = er_errid_if_has_error ();
  int i;

  if (plan == NULL || plan->n_reprs == 0 || repid == NULL_REPRID)
    {
      return ER_FAILED;
    }
  if (eb_repr_known (plan, repid, &rejected) >= 0)
    {
      return NO_ERROR;
    }
  if (rejected)
    {
      return ER_FAILED;
    }
  if (plan->n_reprs == EB_MAX_REPRS)
    {
      ok = false;
      goto done;
    }
  rep = heap_classrepr_get (thread_p, &plan->class_oid, NULL, repid, &idx_incache);
  if (rep == NULL || idx_incache < 0)
    {
      /* one the cache does not hold (it is full) would be fetched again by every read of its rows */
      ok = false;
      goto done;
    }
  if (plan->n_cols > 0)
    {
      cols = (EB_LOC *) db_private_alloc (thread_p, sizeof (EB_LOC) * plan->n_cols);
      if (cols == NULL)
	{
	  ok = false;
	  goto done;
	}
    }
  if (plan->n_keys > 0)
    {
      keys = (EB_LOC *) db_private_alloc (thread_p, sizeof (EB_LOC) * plan->n_keys);
      if (keys == NULL)
	{
	  ok = false;
	  goto done;
	}
    }
  for (i = 0; i < plan->n_cols && ok; i++)
    {
      const EB_COL *col = &plan->cols[i];
      const EB_VEC_SRC *src = &plan->vsrc[col->vec];
      const OR_ATTRIBUTE *attr = eb_repr_attr (rep, col->attrid);

      if (attr == NULL || attr->domain == NULL || attr->type != (DB_TYPE) col->type
	  || (attr->is_fixed != 0) != (col->is_fixed != 0) || attr->domain->precision != src->precision
	  || attr->domain->scale != src->scale || (int) TP_DOMAIN_CODESET (attr->domain) != col->codeset
	  || TP_DOMAIN_COLLATION (attr->domain) != col->collation)
	{
	  ok = false;
	  break;
	}
      cols[i].location = attr->location;
      cols[i].position = attr->position;
      cols[i].size = 0;
    }
  for (i = 0; i < plan->n_keys && ok; i++)
    {
      const EB_KEY *key = &plan->keys[i];
      const OR_ATTRIBUTE *attr = eb_repr_attr (rep, key->attrid);
      int size;

      if (attr == NULL || attr->domain == NULL || attr->type != (DB_TYPE) key->type
	  || (attr->is_fixed != 0) != (key->is_fixed != 0) || attr->domain->precision != key->precision
	  || attr->domain->scale != key->scale || (int) TP_DOMAIN_CODESET (attr->domain) != key->codeset
	  || TP_DOMAIN_COLLATION (attr->domain) != key->collation)
	{
	  ok = false;
	  break;
	}
      size = key->is_fixed ? tp_domain_disk_size (attr->domain) : 0;
      if (size != key->size)
	{
	  ok = false;
	  break;
	}
      keys[i].location = attr->location;
      keys[i].position = attr->position;
      keys[i].size = size;
    }
  if (ok)
    {
      e = &plan->reprs[plan->n_reprs];
      e->repid = repid;
      e->n_variable = rep->n_variable;
      e->fixed_length = rep->fixed_length;
      e->cols = cols;
      e->keys = keys;
      e->rep = rep;
      e->idx_incache = idx_incache;
      cols = NULL;
      keys = NULL;
      rep = NULL;
      plan->repids[plan->n_reprs] = repid;
      plan->n_reprs++;
    }

done:
  if (rep != NULL)
    {
      /* not learned (idx_incache -1: the representation was read for this call alone and is freed here) */
      heap_classrepr_free (rep, &idx_incache);
    }
  db_private_free_and_init (thread_p, cols);
  db_private_free_and_init (thread_p, keys);
  if (!ok && er_errid () == ER_INTERRUPTED)
    {
      /* pgbuf_fix () took the transaction's interrupt flag down when it raised this, so nothing after would see the
       * interrupt again: it is not about the representation, and goes up as expr_batch_run () lets one go */
      return ER_INTERRUPTED;
    }
  if (!ok && plan->n_rejected < EB_MAX_REPRS)
    {
      plan->rejected[plan->n_rejected++] = repid;
    }
  if (!ok && err_before == NO_ERROR && er_errid_if_has_error () != NO_ERROR)
    {
      /* heap_classrepr_get () or an allocation set one: not learning is not a fault (the header's promise).  An error
       * set before the call stays, and a warning left before is not one (CBRD-28049, as expr_batch_run ()) */
      er_clear ();
    }
  return ok ? NO_ERROR : ER_FAILED;
}

void
expr_batch_dump (FILE * fp, const EXPR_BATCH_PLAN * plan, const char *why_not, int indent)
{
  char reprs[64] = "";
  int i, n_pointed = 0;

  if (plan == NULL)
    {
      fprintf (fp, "%*cEXPR_BATCH: inactive (%s)\n", indent, ' ', (why_not != NULL) ? why_not : "not tried");
      return;
    }
  for (i = 0; i < plan->n_cols; i++)
    {
      n_pointed += (plan->vecs[plan->cols[i].vec].kind == EB_VK_PTR);
    }
  if (plan->n_reprs > 1)
    {
      /* more than the representation the plan was built from: the ones it learned from the scan's records */
      snprintf (reprs, sizeof (reprs), ", representations %d", plan->n_reprs);
    }

  /* the plan's shape only, for the trace's plan section: the pages it took and handed back are the scan's
   * runtime counts and go on the scan's own trace line (the parallel scan's, summed per worker) */
  fprintf (fp, "%*cEXPR_BATCH: active, usecols %d (pointed %d), chunk %d rows, filter terms raw %d / row %d%s, "
	   "shared values %d, vector steps %d, aggregates %d%s\n",
	   indent, ' ', plan->n_cols, n_pointed, plan->cap, plan->n_raw_kids, plan->n_row_kids,
	   (plan->n_rtfs > 0) ? " + runtime filter" : "", plan->n_shared, plan->n_steps, plan->n_aggs, reprs);
  if (plan->n_proj > 0)
    {
      fprintf (fp, "%*cEXPR_BATCH: output columns as vectors %d / on the row path %d%s%s\n", indent, ' ',
	       plan->n_proj_vec, plan->n_proj_rows, (plan->proj_why_not != NULL) ? ", program on the row path: " : "",
	       (plan->proj_why_not != NULL) ? plan->proj_why_not : "");
    }
}

/*
 * expr_batch_plan_shape () - the plan's shape for the trace's plan section (SCAN_BATCH_SHAPE, scan_manager.h)
 *   plan(in): a built plan
 *   shape(out): its filter terms, output columns and aggregates as the batch runs them
 *
 * Read while the plan is alive -- the scan keeps the numbers when the plan is parked or freed (scan_batch_park ()),
 * a parallel worker's dump reads them from its own plan before its scan ends.
 */
void
expr_batch_plan_shape (const EXPR_BATCH_PLAN * plan, SCAN_BATCH_SHAPE * shape)
{
  memset (shape, 0, sizeof (*shape));
  if (plan == NULL)
    {
      return;
    }
  shape->built = true;
  shape->filter_raw = plan->n_raw_kids;
  shape->filter_row = plan->n_row_kids;
  shape->proj_vec = plan->n_proj_vec;
  shape->proj_rows = plan->n_proj_rows;
  shape->aggs = plan->n_aggs;
  shape->proj_why = plan->proj_why_not;
}

/* ---------------------------------------------------------------------------------------- */
/* a plan kept between two opens of the same scan (SCAN_BATCH_KEEP, scan_manager.h) */

/* the chunk's per-scan state; its lines are the plan's arena's and stay */
void
expr_batch_reset (EXPR_BATCH * batch)
{
  batch->n_rows = 0;
  batch->n_sel = 0;
  memset (batch->rtf_rows, 0, sizeof (batch->rtf_rows));
  memset (batch->rtf_dropped, 0, sizeof (batch->rtf_dropped));
  batch->page_watcher = NULL;
}

/* The plan's per-scan state, so that the next scan it serves counts from nothing: the trace's pages, the pages
 * handed back, the give-up those counts decided, the last chunk's fallback cause, the leaves' constants (the next
 * scan may run under other host variables), the per-chunk decode marks and the mask depth (a give-up judged on one
 * open's pages does not hold the next open to the row path with no cause shown).  What the plan learned of the class
 * stays -- the representations it decodes (reprs, repids) and the ones it rejected -- and so does what it built from
 * the clone: the arena and the lines carved from it, the columns, the vectors and their sources, the steps, the leaves, the keys, the shared values, the projection columns, the
 * compiled filter and the operand program.  The runtime filter is the execution's (expr_batch_plan_rebind ()). */
void
expr_batch_plan_reset_scan (EXPR_BATCH_PLAN * plan)
{
  int i;

  plan->pages = 0;
  plan->pages_fallback = 0;
  plan->pages_off_page = 0;
  plan->gave_up = false;
  plan->fallback_why = NULL;
  plan->mask_depth = 0;
  plan->consts_loaded = false;
  plan->consts_why = NULL;
  for (i = 0; i < plan->n_cols; i++)
    {
      plan->cols[i].decoded = 0;
    }
}

void
expr_batch_plan_reset_consts (EXPR_BATCH_PLAN * plan)
{
  if (plan != NULL)
    {
      plan->consts_loaded = false;
      plan->consts_why = NULL;
    }
}

/* Check whether a cached batch plan can be reused with the current open's runtime filter list.
 * Plans with runtime filters are rebuilt per open so entry->in_batch flags, domains, and filter
 * pointers stay exact. */
bool
expr_batch_plan_rebind_rtfs (EXPR_BATCH_PLAN * plan, struct hjoin_rtf_list *rtf_list)
{
  bool has_rtf = (rtf_list != NULL && rtf_list->count > 0);

  if (plan->n_rtfs == 0 && !has_rtf)
    {
      return true;
    }
  /* Plans with runtime filters are rebuilt per open so entry->in_batch flags, domains, and filter pointers
   * always match the active execution cleanly. */
  return false;
}
