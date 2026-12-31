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
 * expr_compile.c - compile regu variable lists into flat step programs
 *
 * See expr_compile.h for the design.  Every kernel MIRRORS the semantics of the
 * interpreted path (fetch_peek_arith () + the qdata_* helpers in query_opfunc.c):
 * the same NULL propagation, the same overflow checks and error codes, and the same
 * trailing coercion of the result into the regu variable's result domain.  What the
 * kernels do NOT repeat is the per-row work whose outcome never changes across rows:
 * operator dispatch, operand type inspection, system parameter reads and cast
 * probing all happen once, in expr_prog_compile ().
 */

#ident "$Id$"

#include "config.h"

#include <assert.h>
#include <string.h>

#include "expr_compile.h"

#include "db_date.h"
#include "dbtype.h"
#include "error_manager.h"
#if defined (SERVER_MODE) || defined (SA_MODE)
#include "fetch.h"
#include "fetch_arith_ops.h"
#include "query_dump.h"		/* qdump_arith_opcode_name () for the listing */
#include "query_executor.h"
#endif /* SERVER_MODE || SA_MODE */
#include "memory_alloc.h"
#include "memory_segment.h"
#include "numeric_opfunc.h"
#include "object_domain.h"
#include "object_primitive.h"
#include "object_representation.h"
#include "string_opfunc.h"
#include "system_parameter.h"
#include "xasl.h"
#include "xasl_aggregate.hpp"
#include "xasl_predicate.hpp"

// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

#define EXPR_INTEGER_STRING_SIZE (TP_BIGINT_PRECISION + 2)	/* a BIGINT's sign and digits, and the terminator */

#define EXPR_MAX_STEPS 128	/* a list needing more is left to the interpreted path */

/* A node this deep in one program is compiled as a program of its own behind one step, before any table can run
 * out: a deep chain then costs one compile per EXPR_NEST_DEPTH levels instead of a rewind and recompile of its whole
 * subtree at every level where a table runs out (CBRD-27661: "1 + (2 + (3 + ...))" 399 levels deep took 312 s and was
 * declined; now each level compiles once).  32 keeps a chain inside the 128-entry tables with room to spare: a level
 * emits at most three steps (two operand coercions and the operator) and one guard (a lazy right-hand side), so 32
 * levels take at most 96 steps and 32 guards, plus the leaves and literals the chain reads.  The nested program
 * counts its depth from zero, so the next 32 levels nest again inside it.
 * Only a node compiled under a guard (bctx->cur_guard != 0) nests here.  A guard is open for an arithmetic
 * node's right-hand operand -- expr_rhs_begin () runs before the operand compiles, lazy or not -- and for both
 * operands of a scan-filter leaf (EXPR_GUARD_SCAN_SIDE).  The right-deep chain is the one that overflows the guard
 * table on the way down and recompiles its subtree at every level.  A chain deep on the left ("((a + 1) + 2) + 3
 * ...") in an output list opens no guard; its steps fill the step table on the way up, where the overflow fallback
 * nests the subtree once per 64 levels, so nesting it at 32 would only double the per-row nested-program dispatch
 * (measured +17% on a 128-level left chain) for nothing.  The same left chain inside a WHERE filter is compiled
 * under the scan-side guard and does nest at 32; there the overflow fallback was nesting it already, and the fixed
 * depth needs one nested program fewer. */
#define EXPR_NEST_DEPTH 32

/* how often the value in a cell can change (EXPR_BUILD_CTX.cell_fixed) */
#define EXPR_CELL_ROW 0		/* per row */
#define EXPR_CELL_LITERAL 1	/* never: a literal or computed from literals only */
#define EXPR_CELL_EXEC 2	/* between executions: a host variable is involved */

#define EXPR_CACHE_LINE 64

/* argument cells are carried 1-BASED through the build phase (0 must stay
 * distinguishable from "argument unused" == NULL); decoded in materialization */
#define EXPR_ARG_ENCODE(cell_idx) ((DB_VALUE **) (intptr_t) ((cell_idx) + 1))

/* a generic step's aux: WIDTH_BUCKET fetches its two bounds in the step (expr_generic_operand_spec's '^') */
#define EXPR_GENERIC_WIDTH_BUCKET 1

/* compiled predicate tree for the CASE family; the evaluator MIRRORS eval_pred ():
 * B_AND/B_OR right-linear loops reduce to three-valued Kleene logic with immediate exit
 * on V_ERROR, comparison terms yield V_UNKNOWN when either side is NULL */
enum expr_pred_kind
{ EXPR_PRED_COMP, EXPR_PRED_COMP_TORDER, EXPR_PRED_AND, EXPR_PRED_OR, EXPR_PRED_NOT, EXPR_PRED_ISNULL,
  /* a chain of one connective flattened into one node (scan filters): kids[] in evaluation
   * order, one loop instead of a recursive descent per row */
  EXPR_PRED_AND_N, EXPR_PRED_OR_N,
  EXPR_PRED_LIKE, EXPR_PRED_COMP_FETCH, EXPR_PRED_INTERP, EXPR_PRED_INTERP_COMP0
};

typedef struct expr_pred EXPR_PRED;

/* one entry of a compiled scan filter's share registry (EXPR_PRED.share) */
struct expr_share
{
  const REGU_VARIABLE *regu;
  DB_VALUE *slot;
  int cell;			/* the root program's cell the node publishes into (its address is slot) */
};
/* comparison leaf resolved at compile time from (operand type, relational operator) */
typedef DB_LOGICAL (*EXPR_PRED_EVAL_FN) (const EXPR_PRED * pred);

struct expr_pred
{
  enum expr_pred_kind kind;
  bool in_clone;		/* its memory is the clone's: nothing to free */
  EXPR_PRED_EVAL_FN eval;	/* EXPR_PRED_COMP only: the (type, op) leaf */

  EXPR_PRED *lhs;		/* and/or/not */
  EXPR_PRED *rhs;		/* and/or */
  EXPR_PRED **kids;		/* and_n/or_n: the flattened operands, in evaluation order */
  int n_kids;

  DB_VALUE **arg1p;		/* comp/isnull/like operand cells (1-based indexes until materialized) */
  DB_VALUE **arg2p;
  DB_VALUE **arg3p;		/* LIKE escape, when present */
  REL_OP rel_op;
  DB_TYPE fast_type;		/* direct-compare type, or DB_TYPE_UNKNOWN -> the term's decided comparison */
  /* comp leaves: the comparison the unpack decided for the term (COMP_EVAL_TERM.compare), set on the server by
   * expr_pred_bind (); a leaf that is not a direct compare makes it as eval_value_rel_cmp () does, a pinned literal
   * compares in its target domain, and a pinned host variable is converted by its conv[1] into target[1] once per
   * execution (expr_pred_pin_hostvar ()); NULL for a term left to its values */
  const DOMAIN_COMPARE *compare;

  /* scan-filter leaves (EXPR_PRED_COMP_FETCH): the operands are fetched per row through
   * the regular fetch path into the two holders below, which arg1p/arg2p were wired to
   * at build time so the resolved leaf above compares them unchanged.  fetch_src is the
   * original term, which the interpreted kinds evaluate verbatim. */
  REGU_VARIABLE *fetch_lhs;
  REGU_VARIABLE *fetch_rhs;
  const void *fetch_src;
  DB_VALUE *fetched1;
  DB_VALUE *fetched2;

  /* scan-filter leaves with COMPILED operands (EXPR_PRED_COMP_FETCH): an arithmetic side is
   * compiled into a step range of the tree's program instead of being fetched through
   * the interpreter; the leaf runs the region exactly where eval_pred () would have fetched
   * that side (the right one only for a non-NULL left one), so short-circuit and lazy
   * decode behavior are unchanged.  Ranges are build-order indexes until materialized. */
  bool lhs_compiled, rhs_compiled;
  /* the side's region computes one value for the execution (expr_scan_region_once ()): the leaf runs it on the first
   * row of an execution that reaches it and keeps the value (expr_run_once_region ()) */
  bool lhs_once, rhs_once;
  int lhs_start, lhs_n;
  int rhs_start, rhs_n;
  /* a literal right side of another type than the left, coerced once to the left side's type
   * (expr_scan_pred_build ()); the row compares same-typed values directly */
  bool rhs_pinned;
  DB_VALUE pinned_rhs;
  /* a host variable right side (an auto-parameterized literal) pinned the same way: its value comes with each
   * execution, so the build only marks it, and the execution's bound value is converted into pinned_rhs once per
   * execution (expr_pred_pin_hostvar ()); pin_stamp is the query id of the execution whose value it holds */
  bool rhs_pin_hostvar;
  bool pin_stamp_valid;
  unsigned long long pin_stamp;
  /* the tree's root only: whether a leaf pins a host variable -- 0 not yet known, 1 no, 2 yes */
  signed char pin_hostvar_any;
  EXPR_PROG *prog;		/* the tree's root only: the operand program it owns */

  /* the tree's root only: the compiled arithmetic nodes whose values a consumer of the
   * same scan (the node's projection, its aggregate operands) may read instead of
   * recomputing -- every node under a leaf that a qualifying row is guaranteed to have
   * evaluated (see expr_scan_pred_build ()), with the slot the node publishes into */
  struct expr_share *share;
  int n_share;
};

/* What a compile reads besides the tree (CBRD-27361): the server compiles on a clone's first evaluation with the
 * execution's value descriptor; a client compiles at XASL generation, where only the plan's host variable count is
 * known, and where what the server's unpack derives from the stream (a regu's converter, a term's comparison, an
 * arithmetic node's decision) is not set on the tree yet.  A generation compile takes every host variable position
 * the plan names: the client sends a value for each (the interpreter reads vd->dbval_ptr[val_pos] unchecked), and
 * the count XASL generation keeps (XASL_NODE.dbval_cnt) is the generator's, which a MERGE's leaves at 0. */
typedef struct expr_compile_env EXPR_COMPILE_ENV;
struct expr_compile_env
{
  cubthread::entry * thread_p;
  val_descr *vd;		/* the server's value descriptor; NULL at XASL generation */
  int n_hostvars;		/* the server: the host variable values of the execution (vd->dbval_cnt) */
  bool at_generation;		/* compiled by a client at XASL generation */
  const void *share_pred;	/* at generation: share_spec's data filter compiled there (EXPR_PRED *); the server
				 * takes the one its scan compiled (expr_share_attach ()) */
  struct expr_nest_memo *nest_memo;	/* the nested programs of the compile this one is a part of; NULL at its
					 * entry, where the build context puts its own (expr_build_ctx_begin ()) */
};

/* The nested programs one compile has built, by the node each is the program of (CBRD-28631).
 * A node whose tables run out is rewound and compiled again as a program of its own (expr_compile_node ()), and the
 * rewind drops the nested programs made below it; the compile of that program walks the same subtree and makes them
 * again.  Along a chain deep on the left whose operands take several steps each ("case ... end + case ... end + ...",
 * 200 terms) every such level doubled the work of the levels below: 29,522 nested compiles for 200 nodes.  A nested
 * program depends on its node and the environment only -- it reads no cell of the program around it -- so the first
 * one made for a node serves every later request for that node within the compile, the dropped ones included.  The
 * table holds a reference of its own on each (EXPR_PROG.refcount) until the compile that opened it ends; a node that
 * could not be compiled is kept with a NULL program, so it is not tried again either. */
typedef struct expr_nest_memo_ent EXPR_NEST_MEMO_ENT;
struct expr_nest_memo_ent
{
  const REGU_VARIABLE *regu;
  EXPR_PROG *prog;		/* NULL: the node does not compile */
};

typedef struct expr_nest_memo EXPR_NEST_MEMO;
struct expr_nest_memo
{
  EXPR_NEST_MEMO_ENT *ents;
  int n, cap;
};

/* the environment of a compile on the server, on a clone's first evaluation */
static EXPR_COMPILE_ENV
expr_server_env (cubthread::entry * thread_p, val_descr * vd)
{
  EXPR_COMPILE_ENV env;

  env.thread_p = thread_p;
  env.vd = vd;
#if defined (SERVER_MODE) || defined (SA_MODE)
  env.n_hostvars = (vd != NULL) ? vd->dbval_cnt : 0;
#else
  env.n_hostvars = 0;
#endif
  env.at_generation = false;
  env.share_pred = NULL;
  env.nest_memo = NULL;
  return env;
}

/* growable build-time buffers, sized once and converted to tight arrays at the end */
typedef struct expr_build_ctx EXPR_BUILD_CTX;
struct expr_build_ctx
{
  EXPR_STEP steps[EXPR_MAX_STEPS];
  int n_steps;

  /* cell[i] holds the address a consumer reads; slot-producing steps point their cell
   * at their own slot, wired leaves point it at the stable external DB_VALUE */
  DB_VALUE *cells[EXPR_MAX_STEPS];
  int n_cells;
  bool cell_is_slot[EXPR_MAX_STEPS];	/* the cell is published by a step into slots[] */
  unsigned char cell_src[EXPR_MAX_STEPS];	/* enum expr_cell_src: where the cell's address comes from */
  REGU_VARIABLE *cell_regu[EXPR_MAX_STEPS];	/* the literal's or value slot's regu */
  short cell_share[EXPR_MAX_STEPS];	/* the filter's share index */

  /* step reads only compile-time literals; hoisted to run once per program lifetime */
  bool step_prologue[EXPR_MAX_STEPS];

  /* step reads only host variables (publish or coerce); hoisted to run once per
   * execution (see expr_prog.n_exec_prologue) */
  bool step_exec_prologue[EXPR_MAX_STEPS];

  /* How often can the value in a cell change?  A literal never does, a host variable only
   * between executions, everything else per row.  A computing step whose inputs are all
   * fixed produces a fixed value itself, so the class is derived bottom-up as the tree is
   * compiled (expr_step_hoist ()): that is what lets "? * 2" or "1 + 2" run once instead
   * of once per row, where before only the leaf publish and its coercion were hoisted. */
  signed char cell_fixed[EXPR_MAX_STEPS];

  int in_branch;		/* > 0 while compiling a CASE branch: emitted steps run only when the branch is taken,
				 * prologue hoisting is off, and nested CASE nodes are rejected */

  /* Nesting depth of the construct being compiled, counted the way the interpreted path
   * counts its thread recursion depth: one per arithmetic node (fetch_peek_arith ()) and one
   * per predicate node (eval_pred ()), leaves excluded.  A node deeper than depth_limit
   * (max_recursion_sql_depth) is declined, so its root falls back to the interpreter and
   * raises ER_MAX_RECURSION_SQL_DEPTH exactly as a build without this feature does; a
   * compiled tree cannot bypass a documented safety limit.  Only the tree's own depth is
   * known here -- the interpreter also counts the frames it is called from -- so this is
   * the lower bound of what the interpreter would reject, never more. */
  int depth;
  int depth_max;		/* the deepest level reached so far (a predicate's nodes included) */
  int pred_level;		/* the deepest level the predicate compiled last reached: its test step's level */

  bool full;			/* a table (steps, cells, guards) ran out: the node being compiled becomes a nested
				 * program behind one step (expr_compile_node) */
  int force_nest_depth;		/* > 0: every arithmetic node at this depth is compiled as a nested program outright --
				 * the retry of a nested program whose root overflowed its own table (expr_node_compile).
				 * Independent of EXPR_NEST_DEPTH, which nests every program's nodes at a fixed depth. */

  int n_slots;			/* slots are materialized after counting */

  /* common sub-expression table: structural key -> cell index */
  struct
  {
    const void *id;		/* identity of the covered construct (see expr_cse_key ()) */
    int opcode;			/* -1 for leaves */
    int child1, child2, child3;	/* child cell indexes, -1 when absent */
    int cell;
    int guard;			/* the guard the cell is published under (see guards[]); 0 = always */
    bool commutable;		/* a + b / a * b whose operands are both evaluated on every row: the
				 * entry also serves the operand-swapped node (expr_cse_find_commuted ()) */
  } cse[EXPR_MAX_STEPS];
  int n_cse;

  /* Guards: the condition under which a right-hand operand's steps run.  A right-hand side
   * that can fail becomes a lazy region the node's kernel runs only when its left cell says
   * so (non-NULL for arithmetic and NULLIF, NULL for NVL), so a cell such a region publishes
   * is valid only under that condition.  Instead of forgetting those cells, the CSE table
   * remembers the guard they were published under: a later right-hand side compiled under
   * the SAME guard -- the same left cell, the same skip condition, the same enclosing
   * guards -- may reuse them, because its own region runs exactly when theirs did (and the
   * producing node comes first in step order).  This is what keeps "ep * (1 - disc)" a
   * single chain when it occurs in several aggregates of one list.  Guard ids form a trie
   * (parent = enclosing guard, 0 = the main loop); cur_guard is the id in effect while a
   * right-hand side compiles. */
  struct
  {
    int parent;
    int cell;
    int kind;
  } guards[EXPR_MAX_STEPS];
  int n_guards;
  int cur_guard;
  int scan_side_seq;		/* distinct guard key per compiled scan-filter operand side */

  /* every arithmetic node compiled so far and the cell it publishes; a scan-filter build
   * marks the ranges a qualifying row is guaranteed to have evaluated (shareable).  guard
   * and in_branch record the condition the node was compiled under: a node inside a lazy
   * right-hand region (guard != the enclosing one) or a CASE branch runs only on the rows
   * that take that path, so a row the filter accepts may not have computed it -- such a
   * node is never offered for sharing (review 2026-09-22, NVL/CASE operand shared stale). */
  struct
  {
    const REGU_VARIABLE *regu;
    int cell;
    bool shareable;
    int guard;			/* bctx->cur_guard when the node was registered */
    bool in_branch;		/* registered while compiling a CASE branch */
  } node_cells[EXPR_MAX_STEPS];
  int n_node_cells;

  /* a consumer compiling over a scan may wire a node to the slot the scan's compiled data
   * filter already computes for the same expression (expr_share_find ()) */
  const ACCESS_SPEC_TYPE *share_spec;	/* the scan: its regu lists map value-list slots to attributes */
  const EXPR_PRED *share_pred;	/* the filter's compiled tree, holding the registry */
  unsigned int share_gen;	/* that filter's compile generation (PRED_EXPR.scan_prog_gen) */
  bool cell_shared[EXPR_MAX_STEPS];	/* the cell reads a filter slot: computed, though no step here */
  int n_shared;

  EXPR_COMPILE_ENV env;		/* who compiles, and the plan's host variables */
  EXPR_NEST_MEMO own_memo;	/* env.nest_memo of the compile this context opens (expr_build_ctx_begin ()) */
};

/* the build context of a compile: zeroed, with the caller's environment.  The context of a compile that is not a part
 * of another one (env->nest_memo is NULL) opens the table of nested programs its parts share */
static void
expr_build_ctx_begin (EXPR_BUILD_CTX * bctx, const EXPR_COMPILE_ENV * env)
{
  memset (bctx, 0, sizeof (*bctx));
  bctx->env = *env;
  if (bctx->env.nest_memo == NULL)
    {
      bctx->env.nest_memo = &bctx->own_memo;
    }
}

/* the end of the context: the table it opened gives its references back -- a nested program no step of the finished
 * program holds is freed here */
static void
expr_build_ctx_end (EXPR_BUILD_CTX * bctx)
{
  int i;

  if (bctx->env.nest_memo != &bctx->own_memo)
    {
      return;
    }
  for (i = 0; i < bctx->own_memo.n; i++)
    {
      expr_prog_free (bctx->own_memo.ents[i].prog);
    }
  if (bctx->own_memo.ents != NULL)
    {
      db_private_free_and_init (NULL, bctx->own_memo.ents);
    }
  bctx->own_memo.n = bctx->own_memo.cap = 0;
}

/* the nested program the compile has for the node: true when it has an entry (*prog NULL: the node does not compile) */
static bool
expr_nest_memo_find (const EXPR_NEST_MEMO * memo, const REGU_VARIABLE * regu, EXPR_PROG ** prog)
{
  int i;

  for (i = memo->n - 1; i >= 0; i--)
    {
      if (memo->ents[i].regu == regu)
	{
	  *prog = memo->ents[i].prog;
	  return true;
	}
    }
  return false;
}

/* keep the node's nested program (NULL: it does not compile) with a reference of the table's own; a table that cannot
 * grow keeps nothing, and the node is compiled again when asked for */
static void
expr_nest_memo_add (EXPR_NEST_MEMO * memo, const REGU_VARIABLE * regu, EXPR_PROG * prog)
{
  if (memo->n >= memo->cap)
    {
      const int cap = (memo->cap > 0) ? memo->cap * 2 : 16;
      EXPR_NEST_MEMO_ENT *ents =
	(EXPR_NEST_MEMO_ENT *) db_private_realloc (NULL, memo->ents, sizeof (EXPR_NEST_MEMO_ENT) * cap);

      if (ents == NULL)
	{
	  return;
	}
      memo->ents = ents;
      memo->cap = cap;
    }
  memo->ents[memo->n].regu = regu;
  memo->ents[memo->n].prog = prog;
  memo->n++;
  if (prog != NULL)
    {
      prog->refcount++;
    }
}

static void
expr_pred_free (EXPR_PRED * pred)
{
  if (pred == NULL)
    {
      return;
    }
  expr_pred_free (pred->lhs);
  expr_pred_free (pred->rhs);
  if (pred->kids != NULL)
    {
      int i;

      for (i = 0; i < pred->n_kids; i++)
	{
	  expr_pred_free (pred->kids[i]);
	}
    }
  if (pred->rhs_pinned)
    {
      pr_clear_value (&pred->pinned_rhs);
    }
  if (pred->in_clone)
    {
      return;
    }
  if (pred->kids != NULL)
    {
      shmem_free_and_init (pred->kids);
    }
  shmem_free_and_init (pred);
}

/* The domain a host variable leaf's value is of: its compiled domain, which the XASL fixes for every execution (a
 * value without a converter is of its type, expr_k_hostvar asserts it). The one place where a position the plan leaves
 * to its value's type would be excepted. */
static const TP_DOMAIN *
expr_hostvar_domain (const REGU_VARIABLE * regu)
{
  assert (regu->type == TYPE_POS_VALUE);
  return regu->domain;
}

#if defined (SERVER_MODE) || defined (SA_MODE)
/* the kernels and the row loop run on the server; a client compiles programs at XASL generation (CBRD-27361) */

/******************************************************************************
 * kernels
 *
 * A kernel returns NO_ERROR or an error code.  NULL propagation mirrors the
 * interpreted path: an arithmetic result with any NULL operand is NULL (the
 * result slot was made NULL when the step cleared it).
 ******************************************************************************/

/* mirror of qdata_coerce_result_to_domain () (static in query_opfunc.c): the node's converter (CBRD-27583) for a
 * value of the planned type, which the step compiler copied (a node without one is not compiled into a kernel) */
int
expr_coerce_result_to_domain (DB_VALUE * result_p, TP_DOMAIN * domain_p, DB_TYPE planned, TP_VALUE_CONVERTER conv)
{
  assert (domain_p != NULL && conv != NULL);
  if (DB_IS_NULL (result_p))
    {
      /* tp_value_coerce's: a NULL comes out bare */
      db_make_null (result_p);
      return NO_ERROR;
    }
  assert (DB_VALUE_DOMAIN_TYPE (result_p) == planned);
  const TP_DOMAIN_STATUS dom_status = tp_value_coerce_with_converter (result_p, result_p, domain_p, planned, conv);
  if (unlikely (dom_status != DOMAIN_COMPATIBLE))
    {
      /* CBRD-28928: as in qdata_coerce_result_to_domain (), the failed in-place coercion left result_p NULL; the
       * error names the type the value had before it (tp_domain_status_er_set reads only the type of its source) */
      DB_VALUE source;
      db_make_null (&source);
      db_value_domain_init (&source, planned, DB_DEFAULT_PRECISION, DB_DEFAULT_SCALE);
      int error = tp_domain_status_er_set (dom_status, ARG_FILE_LINE, &source, domain_p);
      assert_release (error != NO_ERROR);
      return error;
    }
  return NO_ERROR;
}

/* mirror of qdata_coerce_dbval_to_numeric () (static in query_opfunc.c) */
static void
expr_coerce_dbval_to_numeric (const DB_VALUE * dbval_p, DB_VALUE * result_p)
{
  DB_DATA_STATUS data_stat;

  db_value_domain_init (result_p, DB_TYPE_NUMERIC, DB_DEFAULT_PRECISION, DB_DEFAULT_SCALE);
  (void) numeric_db_value_coerce_to_num ((DB_VALUE *) dbval_p, result_p, &data_stat);
}

/* Arithmetic kernels own a fixed-size result slot -- INTEGER, BIGINT, DOUBLE and NUMERIC
 * all live inside the DB_VALUE -- so the slot never takes ownership of heap memory and the
 * per-row pr_clear_value () of the interpreted path is redundant here: the db_make_* below
 * overwrites the whole slot, and the NULL path sets the NULL flag directly (the same state
 * pr_clear_value () left behind, minus the out-of-line call and its type switch).
 *
 * The result pointer is NOT published per row either.  A slot-owning step writes the same
 * address into the same cell on every row, so expr_prog_materialize () does it once. */
#define EXPR_ARITH_PROLOGUE(a, b) \
  DB_VALUE *a = *step->arg1p; \
  DB_VALUE *b = *step->arg2p; \
  if (DB_IS_NULL (a) || DB_IS_NULL (b)) \
    { \
      PRIM_SET_NULL (step->out); \
      return NO_ERROR; \
    }

/* A typed kernel is bound because both operands were of its type at compile time, and that holds for the whole
 * execution: a list column has the unified domain of every branch that fills it (a recursive CTE's anchor and recursive
 * parts included) and a bind has the type of its signature, so no row brings a value of another type. */
#define EXPR_ARITH_REQUIRE_TYPE(a, b, t) \
  assert (DB_VALUE_DOMAIN_TYPE (a) == (t) && DB_VALUE_DOMAIN_TYPE (b) == (t))

/* A result domain the kernel's own type already satisfies is dropped at compile time
 * (step->domain == NULL), so only the parameterized NUMERIC case reaches the coercion. */
#define EXPR_ARITH_EPILOGUE() \
  return (step->domain == NULL) ? NO_ERROR \
    : expr_coerce_result_to_domain (step->out, step->domain, arith_result_type (step->regu->value.arithptr), \
				    step->result_conv)

/* ---- INTEGER ---- */

static int
expr_k_add_int (EXPR_STEP * step, EXPR_EVAL_CTX * ctx)
{
  EXPR_ARITH_PROLOGUE (a, b);
  EXPR_ARITH_REQUIRE_TYPE (a, b, DB_TYPE_INTEGER);
  int i1 = db_get_int (a), i2 = db_get_int (b);
  int result;
  if (unlikely (OR_ADD_OVERFLOW (i1, i2, &result)))
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_OVERFLOW_ADDITION, 0);
      return ER_QPROC_OVERFLOW_ADDITION;
    }
  db_make_int (step->out, result);
  EXPR_ARITH_EPILOGUE ();
}

static int
expr_k_sub_int (EXPR_STEP * step, EXPR_EVAL_CTX * ctx)
{
  EXPR_ARITH_PROLOGUE (a, b);
  EXPR_ARITH_REQUIRE_TYPE (a, b, DB_TYPE_INTEGER);
  int i1 = db_get_int (a), i2 = db_get_int (b);
  int itmp;
  if (unlikely (OR_SUB_OVERFLOW (i1, i2, &itmp)))
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_OVERFLOW_SUBTRACTION, 0);
      return ER_FAILED;
    }
  db_make_int (step->out, itmp);
  EXPR_ARITH_EPILOGUE ();
}

static int
expr_k_mul_int (EXPR_STEP * step, EXPR_EVAL_CTX * ctx)
{
  EXPR_ARITH_PROLOGUE (a, b);
  EXPR_ARITH_REQUIRE_TYPE (a, b, DB_TYPE_INTEGER);
  /* OR_MULT_OVERFLOW checks via the overflow flag -- no volatile pinning of the operands,
   * which forced a per-row store/reload round trip in the interpreted qdata_multiply_int */
  int i1 = db_get_int (a), i2 = db_get_int (b);
  int itmp;
  if (unlikely (OR_MULT_OVERFLOW (i1, i2, &itmp)))
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_OVERFLOW_MULTIPLICATION, 0);
      return ER_FAILED;
    }
  db_make_int (step->out, itmp);
  EXPR_ARITH_EPILOGUE ();
}

static int
expr_k_div_int (EXPR_STEP * step, EXPR_EVAL_CTX * ctx)
{
  EXPR_ARITH_PROLOGUE (a, b);
  EXPR_ARITH_REQUIRE_TYPE (a, b, DB_TYPE_INTEGER);
  int i1 = db_get_int (a), i2 = db_get_int (b);
  if (i2 == 0)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_ZERO_DIVIDE, 0);
      return ER_FAILED;
    }
  /* INT_MIN / -1 has no representable result: the machine divide raises SIGFPE, so it is
   * caught before dividing exactly as the interpreted qdata_divide_int () does (CBRD-27229) */
  if (unlikely (OR_CHECK_INT_DIV_OVERFLOW (i1, i2)))
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_OVERFLOW_DIVISION, 0);
      return ER_FAILED;
    }
  db_make_int (step->out, i1 / i2);
  EXPR_ARITH_EPILOGUE ();
}

/* ---- BIGINT ---- */

static int
expr_k_add_bigint (EXPR_STEP * step, EXPR_EVAL_CTX * ctx)
{
  EXPR_ARITH_PROLOGUE (a, b);
  EXPR_ARITH_REQUIRE_TYPE (a, b, DB_TYPE_BIGINT);
  DB_BIGINT bi1 = db_get_bigint (a), bi2 = db_get_bigint (b);
  DB_BIGINT result;
  if (unlikely (OR_ADD_OVERFLOW (bi1, bi2, &result)))
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_OVERFLOW_ADDITION, 0);
      return ER_QPROC_OVERFLOW_ADDITION;
    }
  db_make_bigint (step->out, result);
  EXPR_ARITH_EPILOGUE ();
}

static int
expr_k_sub_bigint (EXPR_STEP * step, EXPR_EVAL_CTX * ctx)
{
  EXPR_ARITH_PROLOGUE (a, b);
  EXPR_ARITH_REQUIRE_TYPE (a, b, DB_TYPE_BIGINT);
  DB_BIGINT bi1 = db_get_bigint (a), bi2 = db_get_bigint (b);
  DB_BIGINT bitmp;
  if (unlikely (OR_SUB_OVERFLOW (bi1, bi2, &bitmp)))
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_OVERFLOW_SUBTRACTION, 0);
      return ER_FAILED;
    }
  db_make_bigint (step->out, bitmp);
  EXPR_ARITH_EPILOGUE ();
}

static int
expr_k_mul_bigint (EXPR_STEP * step, EXPR_EVAL_CTX * ctx)
{
  EXPR_ARITH_PROLOGUE (a, b);
  EXPR_ARITH_REQUIRE_TYPE (a, b, DB_TYPE_BIGINT);
  DB_BIGINT bi1 = db_get_bigint (a), bi2 = db_get_bigint (b);
  DB_BIGINT bitmp;
  if (unlikely (OR_MULT_OVERFLOW (bi1, bi2, &bitmp)))
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_OVERFLOW_MULTIPLICATION, 0);
      return ER_FAILED;
    }
  db_make_bigint (step->out, bitmp);
  EXPR_ARITH_EPILOGUE ();
}

static int
expr_k_div_bigint (EXPR_STEP * step, EXPR_EVAL_CTX * ctx)
{
  EXPR_ARITH_PROLOGUE (a, b);
  EXPR_ARITH_REQUIRE_TYPE (a, b, DB_TYPE_BIGINT);
  DB_BIGINT bi1 = db_get_bigint (a), bi2 = db_get_bigint (b);
  if (bi2 == 0)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_ZERO_DIVIDE, 0);
      return ER_FAILED;
    }
  if (unlikely (OR_CHECK_BIGINT_DIV_OVERFLOW (bi1, bi2)))
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_OVERFLOW_DIVISION, 0);
      return ER_FAILED;
    }
  db_make_bigint (step->out, bi1 / bi2);
  EXPR_ARITH_EPILOGUE ();
}

/* ---- DOUBLE (division is left to the interpreted path; see the compiler) ---- */

static int
expr_k_add_double (EXPR_STEP * step, EXPR_EVAL_CTX * ctx)
{
  EXPR_ARITH_PROLOGUE (a, b);
  EXPR_ARITH_REQUIRE_TYPE (a, b, DB_TYPE_DOUBLE);
  double result = db_get_double (a) + db_get_double (b);
  if (unlikely (OR_CHECK_DOUBLE_OVERFLOW (result)))
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_OVERFLOW_ADDITION, 0);
      return ER_QPROC_OVERFLOW_ADDITION;
    }
  db_make_double (step->out, result);
  EXPR_ARITH_EPILOGUE ();
}

static int
expr_k_sub_double (EXPR_STEP * step, EXPR_EVAL_CTX * ctx)
{
  EXPR_ARITH_PROLOGUE (a, b);
  EXPR_ARITH_REQUIRE_TYPE (a, b, DB_TYPE_DOUBLE);
  double dtmp = db_get_double (a) - db_get_double (b);
  if (unlikely (OR_CHECK_DOUBLE_OVERFLOW (dtmp)))
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_OVERFLOW_SUBTRACTION, 0);
      return ER_FAILED;
    }
  db_make_double (step->out, dtmp);
  EXPR_ARITH_EPILOGUE ();
}

static int
expr_k_mul_double (EXPR_STEP * step, EXPR_EVAL_CTX * ctx)
{
  EXPR_ARITH_PROLOGUE (a, b);
  EXPR_ARITH_REQUIRE_TYPE (a, b, DB_TYPE_DOUBLE);
  double dtmp = db_get_double (a) * db_get_double (b);
  if (unlikely (OR_CHECK_DOUBLE_OVERFLOW (dtmp)))
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_OVERFLOW_MULTIPLICATION, 0);
      return ER_FAILED;
    }
  db_make_double (step->out, dtmp);
  EXPR_ARITH_EPILOGUE ();
}

/* ---- NUMERIC ----
 *
 * The interpreted helper (qdata_number_numeric ()) runs every NUMERIC pair through the
 * float_numeric_db_value_* family, a SHORT/INTEGER/BIGINT side coerced to NUMERIC first
 * (expr_k_coerce_numeric), so one kernel per operator mirrors it. */
#define EXPR_NUMERIC_BINOP_KERNEL(name, call, err) \
static int \
name (EXPR_STEP * step, EXPR_EVAL_CTX * ctx) \
{ \
  EXPR_ARITH_PROLOGUE (a, b); \
  EXPR_ARITH_REQUIRE_TYPE (a, b, DB_TYPE_NUMERIC); \
  if (call (a, b, step->out) != NO_ERROR) \
    { \
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, err, 0); \
      return err; \
    } \
  EXPR_ARITH_EPILOGUE (); \
}

EXPR_NUMERIC_BINOP_KERNEL (expr_k_add_numeric_float, float_numeric_db_value_add, ER_QPROC_OVERFLOW_ADDITION)
EXPR_NUMERIC_BINOP_KERNEL (expr_k_sub_numeric_float, float_numeric_db_value_sub, ER_QPROC_OVERFLOW_SUBTRACTION)
/* the float call of qdata_number_numeric () */
     static int expr_k_mul_numeric (EXPR_STEP * step, EXPR_EVAL_CTX * ctx)
{
  EXPR_ARITH_PROLOGUE (a, b);
  EXPR_ARITH_REQUIRE_TYPE (a, b, DB_TYPE_NUMERIC);
  if (float_numeric_db_value_mul (a, b, step->out) != NO_ERROR)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_OVERFLOW_MULTIPLICATION, 0);
      return ER_QPROC_OVERFLOW_MULTIPLICATION;
    }
  EXPR_ARITH_EPILOGUE ();
}

#define EXPR_NUMERIC_DIV_KERNEL(name, call) \
static int \
name (EXPR_STEP * step, EXPR_EVAL_CTX * ctx) \
{ \
  EXPR_ARITH_PROLOGUE (a, b); \
  EXPR_ARITH_REQUIRE_TYPE (a, b, DB_TYPE_NUMERIC); \
  if (numeric_db_value_is_zero (b)) \
    { \
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_ZERO_DIVIDE, 0); \
      return ER_FAILED; \
    } \
  if (call (a, b, step->out) != NO_ERROR) \
    { \
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_OVERFLOW_DIVISION, 0); \
      return ER_QPROC_OVERFLOW_DIVISION; \
    } \
  EXPR_ARITH_EPILOGUE (); \
}

EXPR_NUMERIC_DIV_KERNEL (expr_k_div_numeric_float, float_numeric_db_value_div)
/* coerce one side to NUMERIC (the mirror of qdata_add_numeric's tmp coercion).  The result
 * is a NUMERIC, which lives inside the DB_VALUE, so the slot needs no per-row clear. */
     static int expr_k_coerce_numeric (EXPR_STEP * step, EXPR_EVAL_CTX * ctx)
{
  DB_VALUE *src = *step->arg1p;

  if (DB_IS_NULL (src))
    {
      PRIM_SET_NULL (step->out);
      return NO_ERROR;
    }
  expr_coerce_dbval_to_numeric (src, step->out);
  return NO_ERROR;
}

/* ---- NVL: pure pointer select, no copy ---- */

static int
expr_k_nvl (EXPR_STEP * step, EXPR_EVAL_CTX * ctx)
{
  DB_VALUE *a = *step->arg1p;

  *step->out_cell = DB_IS_NULL (a) ? *step->arg2p : a;
  return NO_ERROR;
}

/* ---- CAST with a compile-time-fixed target domain ---- */

static int
expr_k_cast (EXPR_STEP * step, EXPR_EVAL_CTX * ctx)
{
  DB_VALUE *src = *step->arg1p;
  TP_DOMAIN_STATUS dom_status;

  /* the target domain may be a string type, so this slot CAN own heap memory and keeps
   * the per-row clear */
  pr_clear_value (step->out);

  /* T_CAST is the explicit CAST the user wrote, and T_CAST_WRAP the cast the parser wraps an
   * operand in (a CASE arm typed by the CASE, an operand widened to its operator's type); the
   * interpreted path coerces both with tp_value_cast_force () -- it allows conversions the
   * plain (non-forced) cast rejects, such as a character string to BIT -- except a
   * STRICT_TYPE_CAST-flagged T_CAST_WRAP, which takes tp_value_cast () (expr_k_cast_strict,
   * the same choice fetch_cast_operand () makes), each with the converter the node found at unpack. */
  dom_status = arith_cast_value (step->regu->value.arithptr, 1, src, step->out, step->domain,
				 step->regu->value.arithptr->domain, ARITH_CAST_FORCE);
  if (unlikely (dom_status != DOMAIN_COMPATIBLE))
    {
      return tp_domain_status_er_set (dom_status, ARG_FILE_LINE, src, step->domain);
    }
  return NO_ERROR;
}

/* the STRICT_TYPE_CAST-flagged T_CAST_WRAP: the plain cast, which rejects what the forced one allows */
static int
expr_k_cast_strict (EXPR_STEP * step, EXPR_EVAL_CTX * ctx)
{
  DB_VALUE *src = *step->arg1p;
  TP_DOMAIN_STATUS dom_status;

  pr_clear_value (step->out);
  dom_status = arith_cast_value (step->regu->value.arithptr, 1, src, step->out, step->domain,
				 step->regu->value.arithptr->domain, ARITH_CAST_PLAIN);
  if (unlikely (dom_status != DOMAIN_COMPATIBLE))
    {
      return tp_domain_status_er_set (dom_status, ARG_FILE_LINE, src, step->domain);
    }
  return NO_ERROR;
}

/* CAST of an INTEGER or a BIGINT into a VARCHAR that holds any of them.  The slot's value owns its string, as another
 * cast's does, and no other step writes the slot: every string in it is a block of EXPR_INTEGER_STRING_SIZE bytes,
 * which takes the next row's digits.  A NULL frees it. */
static inline int
expr_cast_integer_varchar (EXPR_STEP * step, DB_BIGINT number)
{
  char *string;

  if (DB_IS_NULL (step->out))
    {
      string = (char *) db_private_alloc (NULL, EXPR_INTEGER_STRING_SIZE);
      if (string == NULL)
	{
	  return ER_FAILED;
	}
    }
  else
    {
      assert (step->out->need_clear);
      string = CONST_CAST (char *, step->out->data.ch.medium.buf);
    }
  tp_ltoa (number, string, 10);
  db_make_varchar (step->out, step->domain->precision, string, strlen (string), TP_DOMAIN_CODESET (step->domain),
		   TP_DOMAIN_COLLATION (step->domain));
  step->out->need_clear = true;
  return NO_ERROR;
}

#define EXPR_CAST_INTEGER_VARCHAR_KERNEL(name, type, get) \
static int \
name (EXPR_STEP * step, EXPR_EVAL_CTX * ctx) \
{ \
  const DB_VALUE *src = *step->arg1p; \
  if (DB_IS_NULL (src)) \
    { \
      pr_clear_value (step->out); \
      db_make_null (step->out); \
      return NO_ERROR; \
    } \
  assert (DB_VALUE_DOMAIN_TYPE (src) == (type)); \
  return expr_cast_integer_varchar (step, get (src)); \
}

EXPR_CAST_INTEGER_VARCHAR_KERNEL (expr_k_cast_int_varchar, DB_TYPE_INTEGER, db_get_int)
EXPR_CAST_INTEGER_VARCHAR_KERNEL (expr_k_cast_bigint_varchar, DB_TYPE_BIGINT, db_get_bigint)
/* ---- EXTRACT over a DATE operand ---- */
/* All EXTRACT kernels produce an INTEGER, so their slot never owns heap memory: no per-row
 * clear, and the NULL path sets the flag directly.  The field is a compile-time constant
 * used as an index into the decoded array, so no per-row field test remains either. */
#define EXPR_EXTRACT_PROLOGUE(src, t) \
  DB_VALUE *src = *step->arg1p; \
  if (DB_IS_NULL (src)) \
    { \
      PRIM_SET_NULL (step->out); \
      return NO_ERROR; \
    } \
  /* the operand type was fixed at compile time (see EXPR_ARITH_REQUIRE_TYPE) */ \
  assert (DB_VALUE_DOMAIN_TYPE (src) == (t))
/* mirror of the T_EXTRACT path (db_string_extract_dbval () DB_TYPE_DATE case) */
     static int expr_k_extract_date (EXPR_STEP * step, EXPR_EVAL_CTX * ctx)
{
  DB_DATE date;
  int extvar[NUM_MISC_OPERANDS];

  EXPR_EXTRACT_PROLOGUE (src, DB_TYPE_DATE);

  date = *db_get_date (src);
  db_date_decode (&date, &extvar[MONTH], &extvar[DAY], &extvar[YEAR]);
  db_make_int (step->out, extvar[step->aux]);
  return NO_ERROR;
}

/* mirror of the db_string_extract_dbval () DB_TYPE_TIME case */
static int
expr_k_extract_time (EXPR_STEP * step, EXPR_EVAL_CTX * ctx)
{
  DB_TIME time;
  int extvar[NUM_MISC_OPERANDS];

  EXPR_EXTRACT_PROLOGUE (src, DB_TYPE_TIME);

  time = *db_get_time (src);
  db_time_decode (&time, &extvar[HOUR], &extvar[MINUTE], &extvar[SECOND]);
  db_make_int (step->out, extvar[step->aux]);
  return NO_ERROR;
}

/* mirror of the db_string_extract_dbval () DB_TYPE_DATETIME case */
static int
expr_k_extract_datetime (EXPR_STEP * step, EXPR_EVAL_CTX * ctx)
{
  DB_DATETIME *datetime_p;
  int extvar[NUM_MISC_OPERANDS];

  EXPR_EXTRACT_PROLOGUE (src, DB_TYPE_DATETIME);

  datetime_p = db_get_datetime (src);
  db_datetime_decode (datetime_p, &extvar[MONTH], &extvar[DAY], &extvar[YEAR], &extvar[HOUR], &extvar[MINUTE],
		      &extvar[SECOND], &extvar[MILLISECOND]);
  db_make_int (step->out, extvar[step->aux]);
  return NO_ERROR;
}

/* mirror of the db_string_extract_dbval () DB_TYPE_TIMESTAMP case (session timezone
 * decode, identical to the interpreted path).  Which half of the decode the field needs
 * is fixed at compile time, so the two halves are separate kernels. */
static int
expr_k_extract_timestamp_date (EXPR_STEP * step, EXPR_EVAL_CTX * ctx)
{
  DB_UTIME *utime;
  DB_DATE date;
  DB_TIME time;
  int extvar[NUM_MISC_OPERANDS];

  EXPR_EXTRACT_PROLOGUE (src, DB_TYPE_TIMESTAMP);

  utime = db_get_timestamp (src);
  (void) db_timestamp_decode_ses (utime, &date, &time);
  db_date_decode (&date, &extvar[MONTH], &extvar[DAY], &extvar[YEAR]);
  db_make_int (step->out, extvar[step->aux]);
  return NO_ERROR;
}

static int
expr_k_extract_timestamp_time (EXPR_STEP * step, EXPR_EVAL_CTX * ctx)
{
  DB_UTIME *utime;
  DB_DATE date;
  DB_TIME time;
  int extvar[NUM_MISC_OPERANDS];

  EXPR_EXTRACT_PROLOGUE (src, DB_TYPE_TIMESTAMP);

  utime = db_get_timestamp (src);
  (void) db_timestamp_decode_ses (utime, &date, &time);
  db_time_decode (&time, &extvar[HOUR], &extvar[MINUTE], &extvar[SECOND]);
  db_make_int (step->out, extvar[step->aux]);
  return NO_ERROR;
}

/* T_NULLIF: NULL when the two sides compare equal (the comparison the unpack decided for the node, as
 * fetch_op_nullif () makes it), else the left value cast to the regu domain -- mirror of the fetch_peek_arith ()
 * T_NULLIF case.  The compiler only accepts a fixed regu->domain, so the interpreted domain-infer arm cannot arise. */
static int
expr_k_nullif (EXPR_STEP * step, EXPR_EVAL_CTX * ctx)
{
  DB_VALUE *v1 = *step->arg1p;
  DB_VALUE *v2;
  bool can_compare = false;
  int cmp_res;
  TP_DOMAIN_STATUS dom_status;

  /* the cast target may be a string type, so the slot can own heap memory */
  pr_clear_value (step->out);
  if (DB_IS_NULL (v1))
    {
      return NO_ERROR;
    }
  v2 = *step->arg2p;

  cmp_res = eval_compare_values_resolved (ctx->thread_p, arith_decided_compares (step->regu->value.arithptr), ctx->vd,
					  v1, v2, 0, &can_compare);
  if (cmp_res == DB_EQ)
    {
      return NO_ERROR;		/* the cleared slot IS the NULL result */
    }
  if (cmp_res == DB_UNK && can_compare == false)
    {
      return ER_FAILED;		/* er_set done by the comparison */
    }
  dom_status = arith_cast_value (step->regu->value.arithptr, 0, v1, step->out, step->domain,
				 step->regu->value.arithptr->domain, ARITH_CAST_PLAIN);
  if (unlikely (dom_status != DOMAIN_COMPATIBLE))
    {
      return tp_domain_status_er_set (dom_status, ARG_FILE_LINE, v1, step->domain);
    }
  return NO_ERROR;
}

/* ---- CASE family: compiled predicates, branch regions ---- */

/* The operand type and the relational operator of a comparison are both fixed when the
 * predicate is compiled, so the per-row work is one indirect call to a leaf that knows
 * both -- no switch on the type and no switch on the operator inside the row loop.  The
 * leaves below are the (type x operator) cross product for the direct-compare types; every
 * other type resolves to the generic leaf, which makes the term's decided comparison (expr_pred_compare ()). */

/* mirror of eval_pred () T_COMP_EVAL_TERM: a NULL side is V_UNKNOWN before any comparison
 * (rel_ops needing different NULL handling are rejected at compile time) */
#define EXPR_PRED_CMP_PROLOGUE(v1, v2) \
  DB_VALUE *v1 = *pred->arg1p; \
  DB_VALUE *v2; \
  if (DB_IS_NULL (v1)) \
    { \
      return V_UNKNOWN; \
    } \
  v2 = *pred->arg2p; \
  if (DB_IS_NULL (v2)) \
    { \
      return V_UNKNOWN; \
    }

/* A leaf reads both values with the db_get_* of the type it was resolved for: no row brings a value of another type
 * (see EXPR_ARITH_REQUIRE_TYPE). */
#define EXPR_PRED_CMP_LEAF(name, get, op) \
static DB_LOGICAL \
name (const EXPR_PRED * pred) \
{ \
  EXPR_PRED_CMP_PROLOGUE (v1, v2); \
  return (get (v1) op get (v2)) ? V_TRUE : V_FALSE; \
}

/* a DOUBLE leaf: cond on a and b, the two values, in the order of the type (expr_double_eq (), expr_double_lt ()) */
#define EXPR_PRED_DOUBLE_LEAF(name, cond) \
static DB_LOGICAL \
name (const EXPR_PRED * pred) \
{ \
  EXPR_PRED_CMP_PROLOGUE (v1, v2); \
  const double a = db_get_double (v1); \
  const double b = db_get_double (v2); \
  return (cond) ? V_TRUE : V_FALSE; \
}

/* *INDENT-OFF* */
EXPR_PRED_CMP_LEAF (expr_pred_int_eq, db_get_int, ==)
EXPR_PRED_CMP_LEAF (expr_pred_int_ne, db_get_int, !=)
EXPR_PRED_CMP_LEAF (expr_pred_int_lt, db_get_int, <)
EXPR_PRED_CMP_LEAF (expr_pred_int_le, db_get_int, <=)
EXPR_PRED_CMP_LEAF (expr_pred_int_gt, db_get_int, >)
EXPR_PRED_CMP_LEAF (expr_pred_int_ge, db_get_int, >=)
EXPR_PRED_CMP_LEAF (expr_pred_bigint_eq, db_get_bigint, ==)
EXPR_PRED_CMP_LEAF (expr_pred_bigint_ne, db_get_bigint, !=)
EXPR_PRED_CMP_LEAF (expr_pred_bigint_lt, db_get_bigint, <)
EXPR_PRED_CMP_LEAF (expr_pred_bigint_le, db_get_bigint, <=)
EXPR_PRED_CMP_LEAF (expr_pred_bigint_gt, db_get_bigint, >)
EXPR_PRED_CMP_LEAF (expr_pred_bigint_ge, db_get_bigint, >=)
EXPR_PRED_DOUBLE_LEAF (expr_pred_double_eq, expr_double_eq (a, b))
EXPR_PRED_DOUBLE_LEAF (expr_pred_double_ne, !expr_double_eq (a, b))
EXPR_PRED_DOUBLE_LEAF (expr_pred_double_lt, expr_double_lt (a, b))
EXPR_PRED_DOUBLE_LEAF (expr_pred_double_le, !expr_double_lt (b, a))
EXPR_PRED_DOUBLE_LEAF (expr_pred_double_gt, expr_double_lt (b, a))
EXPR_PRED_DOUBLE_LEAF (expr_pred_double_ge, !expr_double_lt (a, b))
/* a DATE is one unsigned int (mr_cmpval_date () orders it the same way) */
#define EXPR_GET_DATE(v) (*db_get_date (v))
EXPR_PRED_CMP_LEAF (expr_pred_date_eq, EXPR_GET_DATE, ==)
EXPR_PRED_CMP_LEAF (expr_pred_date_ne, EXPR_GET_DATE, !=)
EXPR_PRED_CMP_LEAF (expr_pred_date_lt, EXPR_GET_DATE, <)
EXPR_PRED_CMP_LEAF (expr_pred_date_le, EXPR_GET_DATE, <=)
EXPR_PRED_CMP_LEAF (expr_pred_date_gt, EXPR_GET_DATE, >)
EXPR_PRED_CMP_LEAF (expr_pred_date_ge, EXPR_GET_DATE, >=)
/* *INDENT-ON* */

/* mirror of the eval_value_rel_cmp () rel_op mapping for ordinal comparisons */
static DB_LOGICAL
expr_pred_map_cmp (int result, REL_OP rel_op)
{
  if (result == DB_UNK)
    {
      return V_UNKNOWN;
    }
  switch (rel_op)
    {
    case R_EQ:
      return (result == DB_EQ) ? V_TRUE : V_FALSE;
    case R_NE:
      return (result != DB_EQ) ? V_TRUE : V_FALSE;
    case R_LT:
      return (result == DB_LT) ? V_TRUE : V_FALSE;
    case R_LE:
      return (result == DB_LT || result == DB_EQ) ? V_TRUE : V_FALSE;
    case R_GT:
      return (result == DB_GT) ? V_TRUE : V_FALSE;
    case R_GE:
      return (result == DB_GT || result == DB_EQ) ? V_TRUE : V_FALSE;
    default:
      return V_ERROR;
    }
}

/* the comparison of a leaf's two values: the term's decided one, as eval_value_rel_cmp () makes it, and for a pinned
 * literal the cmpval of its type, which both sides have (the leaf checks the left's per row); exception to deciding
 * before the rows: a term left to its values (no comparison, or the VALUES method) compares the values */
static DB_VALUE_COMPARE_RESULT
expr_pred_compare (const EXPR_PRED * pred, const DB_VALUE * v1, const DB_VALUE * v2, int total_order, bool * comparable)
{
  if (pred->rhs_pinned)
    {
      return domain_compare_in_domain (pred->compare->target[1], v1, v2, 1, total_order);
    }
  return eval_compare_values_resolved (NULL, pred->compare, NULL, v1, v2, total_order, comparable);
}

/* the type is not one of the direct-compare kinds: the term's decided comparison */
static DB_LOGICAL
expr_pred_generic_cmp (const EXPR_PRED * pred)
{
  bool comparable = true;
  int result;

  EXPR_PRED_CMP_PROLOGUE (v1, v2);

  result = expr_pred_compare (pred, v1, v2, 0, &comparable);
  if (!comparable)
    {
      return V_ERROR;
    }
  return expr_pred_map_cmp (result, pred->rel_op);
}

/* the values of a direct-compare leaf are of the type it was resolved for (see EXPR_ARITH_REQUIRE_TYPE) */
#define EXPR_PRED_ASSERT_TYPES(pred, v1, v2) \
  assert ((pred)->fast_type == DB_TYPE_UNKNOWN || DB_IS_NULL (v1) || DB_IS_NULL (v2) \
	  || (DB_VALUE_DOMAIN_TYPE (v1) == (pred)->fast_type && DB_VALUE_DOMAIN_TYPE (v2) == (pred)->fast_type))

/* resolve the (type, operator) pair to its leaf once, at compile time */
static EXPR_PRED_EVAL_FN
expr_pred_cmp_leaf (DB_TYPE fast_type, REL_OP rel_op)
{
  static const struct
  {
    DB_TYPE type;
    REL_OP op;
    EXPR_PRED_EVAL_FN fn;
  } leaves[] =
  {
    /* *INDENT-OFF* */
    { DB_TYPE_INTEGER, R_EQ, expr_pred_int_eq }, { DB_TYPE_INTEGER, R_NE, expr_pred_int_ne },
    { DB_TYPE_INTEGER, R_LT, expr_pred_int_lt }, { DB_TYPE_INTEGER, R_LE, expr_pred_int_le },
    { DB_TYPE_INTEGER, R_GT, expr_pred_int_gt }, { DB_TYPE_INTEGER, R_GE, expr_pred_int_ge },
    { DB_TYPE_BIGINT, R_EQ, expr_pred_bigint_eq }, { DB_TYPE_BIGINT, R_NE, expr_pred_bigint_ne },
    { DB_TYPE_BIGINT, R_LT, expr_pred_bigint_lt }, { DB_TYPE_BIGINT, R_LE, expr_pred_bigint_le },
    { DB_TYPE_BIGINT, R_GT, expr_pred_bigint_gt }, { DB_TYPE_BIGINT, R_GE, expr_pred_bigint_ge },
    { DB_TYPE_DOUBLE, R_EQ, expr_pred_double_eq }, { DB_TYPE_DOUBLE, R_NE, expr_pred_double_ne },
    { DB_TYPE_DOUBLE, R_LT, expr_pred_double_lt }, { DB_TYPE_DOUBLE, R_LE, expr_pred_double_le },
    { DB_TYPE_DOUBLE, R_GT, expr_pred_double_gt }, { DB_TYPE_DOUBLE, R_GE, expr_pred_double_ge },
    { DB_TYPE_DATE, R_EQ, expr_pred_date_eq }, { DB_TYPE_DATE, R_NE, expr_pred_date_ne },
    { DB_TYPE_DATE, R_LT, expr_pred_date_lt }, { DB_TYPE_DATE, R_LE, expr_pred_date_le },
    { DB_TYPE_DATE, R_GT, expr_pred_date_gt }, { DB_TYPE_DATE, R_GE, expr_pred_date_ge },
    /* *INDENT-ON* */
  };
  size_t i;

  for (i = 0; i < sizeof (leaves) / sizeof (leaves[0]); i++)
    {
      if (leaves[i].type == fast_type && leaves[i].op == rel_op)
	{
	  return leaves[i].fn;
	}
    }
  return expr_pred_generic_cmp;
}

typedef struct expr_eval_ctx EXPR_EVAL_CTX;
static DB_LOGICAL expr_scan_pred_eval_node (EXPR_PRED * pred, EXPR_EVAL_CTX * ctx);
static DB_LOGICAL expr_pred_eval (const EXPR_PRED * pred);

/* One flattened AND / OR chain for the current row: the operands in order, leaving at the
 * first V_FALSE (AND) or V_TRUE (OR) and at the first V_ERROR, exactly where the recursive
 * evaluation of the nested pairs would have stopped -- the interpreter evaluates
 * "(a AND b) AND c" and "a AND (b AND c)" both as a, b, c.  What the chain saves is the
 * descent: one call and one kind switch per operand instead of per nesting level.  ctx is
 * NULL for a value predicate (CASE), set for a scan filter. */
static DB_LOGICAL
expr_pred_eval_chain (const EXPR_PRED * pred, EXPR_EVAL_CTX * ctx, bool is_and)
{
  DB_LOGICAL acc = is_and ? V_TRUE : V_FALSE;
  DB_LOGICAL exit_on = is_and ? V_FALSE : V_TRUE;
  int i;

  for (i = 0; i < pred->n_kids; i++)
    {
      DB_LOGICAL r = (ctx != NULL) ? expr_scan_pred_eval_node (pred->kids[i], ctx) : expr_pred_eval (pred->kids[i]);

      if (r == exit_on || r == V_ERROR)
	{
	  return r;
	}
      if (r == V_UNKNOWN)
	{
	  acc = V_UNKNOWN;
	}
    }
  return acc;
}

static DB_LOGICAL
expr_pred_eval (const EXPR_PRED * pred)
{
  DB_LOGICAL r1, r2;

  switch (pred->kind)
    {
    case EXPR_PRED_COMP:
      EXPR_PRED_ASSERT_TYPES (pred, *pred->arg1p, *pred->arg2p);
      return pred->eval (pred);

    case EXPR_PRED_COMP_TORDER:
      {
	/* mirror of eval_value_rel_cmp () with R_EQ_TORDER (DECODE equality): total
	 * order comparison, so NULLs compare instead of short-circuiting to UNKNOWN
	 * -- NULL == NULL is TRUE, NULL vs value is FALSE */
	DB_VALUE *v1 = *pred->arg1p;
	DB_VALUE *v2 = *pred->arg2p;
	int result;
	bool comparable = true;

	if (DB_IS_NULL (v1) || DB_IS_NULL (v2))
	  {
	    return (DB_IS_NULL (v1) && DB_IS_NULL (v2)) ? V_TRUE : V_FALSE;
	  }

	EXPR_PRED_ASSERT_TYPES (pred, v1, v2);
	switch (pred->fast_type)
	  {
	  case DB_TYPE_INTEGER:
	    result = (db_get_int (v1) == db_get_int (v2)) ? DB_EQ : DB_NE;
	    break;
	  case DB_TYPE_BIGINT:
	    result = (db_get_bigint (v1) == db_get_bigint (v2)) ? DB_EQ : DB_NE;
	    break;
	  case DB_TYPE_DOUBLE:
	    result = expr_double_eq (db_get_double (v1), db_get_double (v2)) ? DB_EQ : DB_NE;
	    break;
	  default:
	    result = expr_pred_compare (pred, v1, v2, 1, &comparable);
	    if (!comparable)
	      {
		return V_ERROR;
	      }
	    break;
	  }
	if (result == DB_UNK)
	  {
	    return V_UNKNOWN;
	  }
	return (result == DB_EQ) ? V_TRUE : V_FALSE;
      }

    case EXPR_PRED_ISNULL:
      /* mirror of eval_pred_comp1 () for non-OID operands */
      return DB_IS_NULL (*pred->arg1p) ? V_TRUE : V_FALSE;

    case EXPR_PRED_LIKE:
      {
	/* mirror of the eval_pred () T_LIKE_EVAL_TERM case */
	DB_VALUE *src = *pred->arg1p;
	DB_VALUE *pattern;
	int like_res;

	if (DB_IS_NULL (src))
	  {
	    return V_UNKNOWN;
	  }
	pattern = *pred->arg2p;
	if (DB_IS_NULL (pattern))
	  {
	    return V_UNKNOWN;
	  }
	/* the interpreted path ignores the db_string_like () return code as well */
	db_string_like (src, pattern, (pred->arg3p != NULL) ? *pred->arg3p : NULL, &like_res);
	return (DB_LOGICAL) like_res;
      }

    case EXPR_PRED_AND:
      /* Kleene AND with immediate exit on V_FALSE/V_ERROR == the eval_pred () loop */
      r1 = expr_pred_eval (pred->lhs);
      if (r1 == V_FALSE || r1 == V_ERROR)
	{
	  return r1;
	}
      r2 = expr_pred_eval (pred->rhs);
      if (r2 == V_FALSE || r2 == V_ERROR)
	{
	  return r2;
	}
      return (r1 == V_UNKNOWN || r2 == V_UNKNOWN) ? V_UNKNOWN : V_TRUE;

    case EXPR_PRED_OR:
      r1 = expr_pred_eval (pred->lhs);
      if (r1 == V_TRUE || r1 == V_ERROR)
	{
	  return r1;
	}
      r2 = expr_pred_eval (pred->rhs);
      if (r2 == V_TRUE || r2 == V_ERROR)
	{
	  return r2;
	}
      return (r1 == V_UNKNOWN || r2 == V_UNKNOWN) ? V_UNKNOWN : V_FALSE;

    case EXPR_PRED_AND_N:
      return expr_pred_eval_chain (pred, NULL, true);
    case EXPR_PRED_OR_N:
      return expr_pred_eval_chain (pred, NULL, false);

    case EXPR_PRED_NOT:
      /* mirror of eval_negative () */
      r1 = expr_pred_eval (pred->lhs);
      if (r1 == V_TRUE)
	{
	  return V_FALSE;
	}
      if (r1 == V_FALSE)
	{
	  return V_TRUE;
	}
      return r1;

    default:
      return V_ERROR;
    }
}

/* Run the steps of [start, end) for the current row.  A kernel that returns EXPR_JUMPED has
 * put the step the row continues at into ctx->jump; every other non-zero return is an
 * error.  Jumps never leave the range they were compiled in (a lazy node jumps past
 * itself, a CASE jumps within its own steps), so a caller running a sub-range -- a scan
 * filter leaf running one operand side -- stays inside it. */
static int expr_run_range_checked (EXPR_PROG * prog, int start, int end, EXPR_EVAL_CTX * ctx);

/* The recursion limit the interpreter enforces at every node: only a row whose frames above the program leave no room
 * for the program's deepest node pays the per-step check (expr_run_range_checked). */
static inline void
expr_ctx_arm_depth (EXPR_EVAL_CTX * ctx, const EXPR_PROG * prog)
{
  ctx->check_outer = thread_get_recursion_depth (ctx->thread_p);
  ctx->check_limit = prm_get_integer_value (PRM_ID_MAX_RECURSION_SQL_DEPTH);
  ctx->checked = (ctx->check_outer + prog->max_level - 1 > ctx->check_limit);
}


static int
expr_run_range (EXPR_PROG * prog, int start, int end, EXPR_EVAL_CTX * ctx)
{
  int i = start, rc;

  if (unlikely (ctx->checked))
    {
      return expr_run_range_checked (prog, start, end, ctx);
    }
  while (i < end)
    {
      rc = prog->steps[i].kernel (&prog->steps[i], ctx);
      if (unlikely (rc != NO_ERROR))
	{
	  if (rc == EXPR_JUMPED)
	    {
	      i = ctx->jump;
	      continue;
	    }
	  return rc;
	}
      i++;
    }
  return NO_ERROR;
}

/* ---- lazy right-hand operands: mirror of the fetch order of fetch_peek_arith () ----
 *
 * The interpreted arithmetic (and NULLIF) arm fetches the right operand only when the left
 * one is not NULL, and the NVL arm fetches it only when the left one IS NULL, so a right
 * operand that would fail (a division by zero, an overflow, a failing cast) never fails
 * when it is not needed.  These check steps sit right before the right operand's steps:
 * when the operand is not needed they produce the node's result themselves and jump past
 * the node; otherwise the row falls through into the operand steps and the plain kernel. */
static int
expr_k_jump_null_arith (EXPR_STEP * step, EXPR_EVAL_CTX * ctx)
{
  if (DB_IS_NULL (*step->arg1p))
    {
      PRIM_SET_NULL (step->out);	/* the node's slot (alias_of): a NULL left operand makes the node NULL */
      ctx->jump = step->jump_to;
      return EXPR_JUMPED;
    }
  return NO_ERROR;
}

static int
expr_k_jump_null_nullif (EXPR_STEP * step, EXPR_EVAL_CTX * ctx)
{
  if (DB_IS_NULL (*step->arg1p))
    {
      pr_clear_value (step->out);	/* the cleared slot IS the NULL result */
      ctx->jump = step->jump_to;
      return EXPR_JUMPED;
    }
  return NO_ERROR;
}

static int
expr_k_jump_notnull_nvl (EXPR_STEP * step, EXPR_EVAL_CTX * ctx)
{
  DB_VALUE *a = *step->arg1p;

  if (!DB_IS_NULL (a))
    {
      *step->out_cell = a;	/* NVL of a non-NULL left operand is the left operand */
      ctx->jump = step->jump_to;
      return EXPR_JUMPED;
    }
  return NO_ERROR;
}

/* unconditional jump (the end of a CASE's THEN branch skips the ELSE branch) */
static int
expr_k_jump (EXPR_STEP * step, EXPR_EVAL_CTX * ctx)
{
  ctx->jump = step->jump_to;
  return EXPR_JUMPED;
}

/* T_CASE / T_IF: the branch test evaluates the compiled predicate and falls through into
 * the THEN steps or jumps to the ELSE steps (V_FALSE and V_UNKNOWN both select the ELSE
 * side, as in fetch_peek_arith ()); each branch ends with a publisher that puts the branch
 * value into the node's cell -- a pointer select when both branches already carry the
 * result type, otherwise a cast into the node's slot (the ELSE publisher writes the THEN
 * publisher's slot through alias_of).  Only the selected branch's steps run, so a
 * never-taken branch cannot raise an error the interpreted path would not raise
 * (e.g. "WHEN b <> 0 THEN a / b"). */
static int
expr_k_case_branch (EXPR_STEP * step, EXPR_EVAL_CTX * ctx)
{
  DB_LOGICAL pred = expr_pred_eval ((const EXPR_PRED *) step->pred);

  if (pred == V_ERROR)
    {
      return ER_FAILED;
    }
  if (pred == V_TRUE)
    {
      return NO_ERROR;
    }
  ctx->jump = step->jump_to;
  return EXPR_JUMPED;
}

static int
expr_k_case_pub_select (EXPR_STEP * step, EXPR_EVAL_CTX * ctx)
{
  *step->out_cell = *step->arg1p;
  return NO_ERROR;
}

static int
expr_k_case_pub_cast (EXPR_STEP * step, EXPR_EVAL_CTX * ctx)
{
  DB_VALUE *sel = *step->arg1p;
  TP_DOMAIN_STATUS dom_status;

  /* the result domain can be a string type, so the slot may own heap memory */
  pr_clear_value (step->out);
  /* aux: the branch's operand (0 the THEN, 1 the ELSE) */
  dom_status = arith_cast_value (step->regu->value.arithptr, step->aux, sel, step->out, step->domain,
				 step->regu->value.arithptr->domain, ARITH_CAST_AUTO);
  if (unlikely (dom_status != DOMAIN_COMPATIBLE))
    {
      return tp_domain_status_er_set (dom_status, ARG_FILE_LINE, sel, step->domain);
    }
  return NO_ERROR;
}

/* T_PREDICATE: the predicate result as a value -- 1, 0 or NULL.  An INTEGER result needs no
 * trailing cast (verified no-op), which the compiler decides, so again two kernels. */
#define EXPR_PREDICATE_VALUE() \
  DB_LOGICAL pred = expr_pred_eval ((const EXPR_PRED *) step->pred); \
  if (pred == V_ERROR) \
    { \
      return ER_FAILED; \
    } \
  if (pred == V_UNKNOWN) \
    { \
      PRIM_SET_NULL (step->out); \
    } \
  else \
    { \
      db_make_int (step->out, (pred == V_TRUE) ? 1 : 0); \
    }

static int
expr_k_predicate (EXPR_STEP * step, EXPR_EVAL_CTX * ctx)
{
  EXPR_PREDICATE_VALUE ();
  return NO_ERROR;
}

static int
expr_k_predicate_cast (EXPR_STEP * step, EXPR_EVAL_CTX * ctx)
{
  TP_DOMAIN_STATUS dom_status;

  /* the slot can hold the cast result, so it keeps the per-row clear */
  pr_clear_value (step->out);
  EXPR_PREDICATE_VALUE ();

  dom_status = arith_cast_value (step->regu->value.arithptr, 0, step->out, step->out, step->domain,
				 step->regu->value.arithptr->domain, ARITH_CAST_AUTO);
  if (unlikely (dom_status != DOMAIN_COMPATIBLE))
    {
      return tp_domain_status_er_set (dom_status, ARG_FILE_LINE, step->out, step->domain);
    }
  return NO_ERROR;
}

/* The interpreter counts one thread frame per arithmetic node it enters; a program enters none, so a step whose body
 * calls back into the fetch path (a CASE body fetching its own operands, a function's arguments, a nested program) puts
 * the frames of the nodes above it on the counter for the duration of the call, and the interpreted part counts on
 * from where the interpreter would have been. */
static inline void
expr_frames_add (EXPR_EVAL_CTX * ctx, int n)
{
  ctx->thread_p->xasl_recursion_depth += n;
}

/* ---- leaves and fallback ---- */

/* publish a leaf's value through the regular fetch path (TODO in expr_compile.h:
 * compile the leaf fetch itself in a later stage) */
static int
expr_k_leaf_fetch (EXPR_STEP * step, EXPR_EVAL_CTX * ctx)
{
  DB_VALUE *peek = NULL;

  if (fetch_peek_dbval (ctx->thread_p, step->regu, ctx->vd, NULL, ctx->obj_oid, ctx->tpl, &peek) != NO_ERROR)
    {
      return ER_FAILED;
    }
  *step->out_cell = peek;
  return NO_ERROR;
}


/* publish the address of a host variable; rebinding per evaluation keeps the program
 * valid when a new request supplies a different value array */
static int
expr_k_hostvar (EXPR_STEP * step, EXPR_EVAL_CTX * ctx)
{
  /* the consumers read the bound value (val_descr.dbval_ptr is const) */
  *step->out_cell = (DB_VALUE *) ctx->vd->dbval_ptr + step->aux;
#if !defined (NDEBUG)
  /* the kernels were chosen for that domain */
  const TP_DOMAIN *domain = expr_hostvar_domain (step->regu);
  assert (domain != NULL
	  && (DB_IS_NULL (*step->out_cell) || DB_VALUE_DOMAIN_TYPE (*step->out_cell) == TP_DOMAIN_TYPE (domain)));
#endif
  return NO_ERROR;
}

/* whole-subtree fallback through the interpreted path */
static int
expr_k_fallback (EXPR_STEP * step, EXPR_EVAL_CTX * ctx)
{
  DB_VALUE *peek = NULL;
  int rc;

  expr_frames_add (ctx, step->level - 1);
  rc = fetch_peek_dbval (ctx->thread_p, step->regu, ctx->vd, NULL, ctx->obj_oid, ctx->tpl, &peek);
  expr_frames_add (ctx, -(step->level - 1));
  if (rc != NO_ERROR)
    {
      return ER_FAILED;
    }
  *step->out_cell = peek;
  return NO_ERROR;
}

/* A leaf the fetch path evaluates: a linked scalar subquery (a TYPE_CONSTANT whose XASL the fetch executes first), a
 * function (TYPE_FUNC), a list position, an OID, a COLLATE-flagged or variable-domain column -- the slow fetch's own
 * epilogue (the collation relabel, the variable domain's resolution) runs inside it.  Unlike expr_k_leaf_fetch, which
 * a scan column takes, this step can fail for the row's values (a function's error), so it is fallible. */
static int
expr_k_fetch (EXPR_STEP * step, EXPR_EVAL_CTX * ctx)
{
  DB_VALUE *peek = NULL;
  int rc;

  expr_frames_add (ctx, step->level - 1);
  rc = fetch_peek_dbval (ctx->thread_p, step->regu, ctx->vd, NULL, ctx->obj_oid, ctx->tpl, &peek);
  expr_frames_add (ctx, -(step->level - 1));
  if (rc != NO_ERROR)
    {
      return ER_FAILED;
    }
  *step->out_cell = peek;
  return NO_ERROR;
}

/* Copy a value into a step's own slot, failing when the copy fails.  pr_clone_value () drops the error of the type's
 * setval (the allocation of a string's copy) and answers NO_ERROR with the slot left NULL -- a value the step would
 * publish, and a step that computes once per execution would keep, where the interpreter, which reads the node's
 * value in place, copies nothing and cannot fail. */
static int
expr_slot_clone (const DB_VALUE * src, DB_VALUE * slot)
{
  const PR_TYPE *type = (src != NULL && !DB_IS_NULL (src)) ? pr_type_from_id (DB_VALUE_DOMAIN_TYPE (src)) : NULL;

  if (type == NULL)
    {
      return pr_clone_value (src, slot);	/* a NULL keeps its domain: nothing to allocate */
    }
  if (type->setval (slot, src, true) != NO_ERROR)
    {
      pr_clear_value (slot);
      return ER_FAILED;
    }
  return NO_ERROR;
}

/* A COLLATE-flagged arithmetic node (REGU_VARIABLE_APPLY_COLLATION): the interpreted path does not cast the value but
 * re-labels its codeset and collation with the node's domain (fetch_peek_dbval_slow ()'s epilogue).  The step clones
 * the node's value into its own slot before the relabel: the producing step's slot may serve another reader through
 * CSE, and that reader keeps the value's own collation. */
static int
expr_k_relabel (EXPR_STEP * step, EXPR_EVAL_CTX * ctx)
{
  const TP_DOMAIN *collate = regu_produced_domain (step->regu);

  pr_clear_value (step->out);
  if (expr_slot_clone (*step->arg1p, step->out) != NO_ERROR)
    {
      return ER_FAILED;
    }
  if (TP_IS_CHAR_TYPE (TP_DOMAIN_TYPE (collate)))
    {
      db_string_put_cs_and_collation (step->out, collate->codeset, collate->collation_id);
    }
  else
    {
      assert (TP_DOMAIN_TYPE (collate) == DB_TYPE_ENUMERATION);
      db_enum_put_cs_and_collation (step->out, collate->codeset, collate->collation_id);
    }
  return NO_ERROR;
}

/* a subtree compiled as a program of its own (the parent's tables were full): its root cell is this step's value */
static int
expr_k_nested_prog (EXPR_STEP * step, EXPR_EVAL_CTX * ctx)
{
  EXPR_PROG *sub = (EXPR_PROG *) step->fn;
  int rc;

  expr_frames_add (ctx, step->level - 1);
  rc = expr_prog_eval (sub, ctx->thread_p, ctx->vd, ctx->obj_oid, ctx->tpl);
  expr_frames_add (ctx, -(step->level - 1));
  if (rc != NO_ERROR)
    {
      return rc;
    }
  *step->out_cell = sub->cells[sub->root_cells[0]];
  return NO_ERROR;
}

/* ---- the generic step: an operator the kernel table does not cover ----
 *
 * The step runs the opcode's body (fetch_arith_ops.c) on the operand cells its emitter wired, inside the node protocol
 * the interpreter runs around the same body (fetch_arith_node_resolve): the node's domains, its slot cleared.  The
 * result is the node's own slot (arithptr->value), published by pointer like a leaf fetch -- the body
 * writes there and the interpreter's consumers read there, so nothing is copied.  T_INCR/T_DECR publish their left
 * operand itself (FETCH_ARITH_RAW_LEFT), outside the epilogue, as the interpreter does.
 *
 * A step that owns a slot (expr_compile_generic ()) computes once per execution, as the interpreter keeps such a node
 * (FETCH_ALL_CONST): on the first row of an execution that reaches it, it copies the value into the slot its cell was
 * wired to, and on the later rows it returns at once -- clearing the mark of a '?' check, which skips the same operands
 * on every row of the execution.  It copies because the node's slot is the interpreter's: an interpreted evaluation of
 * the same node rewrites it, and a clear of the XASL node empties it (qexec_clear_arith_list () -- at the end of the
 * execution, and at the start of every run of a BUILD_SCHEMA_PROC's iterations), while a step that returns at once
 * reads nothing again.  The slot is the program's and keeps the value until expr_prog_reset (). */
static int
expr_k_generic (EXPR_STEP * step, EXPR_EVAL_CTX * ctx)
{
  FETCH_ARITH_ARGS a;
  const int skip = step->skip;
  int rc;

  step->skip = 0;
  if (step->out != NULL && step->once_exec != 0 && step->once_exec == ctx->prog->n_executions)
    {
      return NO_ERROR;
    }
  a.regu_var = step->regu;
  a.arithptr = step->regu->value.arithptr;
  a.vd = ctx->vd;
  a.obj_oid = ctx->obj_oid;
  a.tplrec = ctx->tpl;
  a.peek_left = (step->arg1p != NULL) ? *step->arg1p : NULL;
  /* an operand the lazy check skipped this row is one the interpreter did not fetch: NULL */
  a.peek_right = (step->arg2p != NULL && !(skip & 2)) ? *step->arg2p : NULL;
  a.peek_third = (step->arg3p != NULL && !(skip & 4)) ? *step->arg3p : NULL;
  a.peek_fourth = (step->arg4p != NULL) ? *step->arg4p : NULL;
  if (step->aux == EXPR_GENERIC_WIDTH_BUCKET)
    {
      /* the interpreter's order: the two bounds, then the bucket count (neither is a step) */
      if (fetch_peek_min_max_value_of_width_bucket_func (ctx->thread_p, a.arithptr->rightptr, ctx->vd, ctx->obj_oid,
							 ctx->tpl, &a.peek_right, &a.peek_third) != NO_ERROR
	  || fetch_peek_dbval (ctx->thread_p, a.arithptr->thirdptr, ctx->vd, NULL, ctx->obj_oid, ctx->tpl,
			       &a.peek_fourth) != NO_ERROR)
	{
	  return ER_FAILED;
	}
    }
  fetch_arith_node_domains (ctx->vd, &a);
  rc = fetch_arith_node_resolve (ctx->vd, &a);
  if (rc != NO_ERROR)
    {
      return rc;
    }
  /* as fetch_peek_arith (), which this step replaces */
  assert (!regu_opcode_may_wait (a.arithptr->opcode) || !pgbuf_holds_heap_or_btree_page (ctx->thread_p));
  /* a scalar stream marker is no operand (fetch_peek_arith () refuses it the same way) */
  if (fetch_arith_reject_stream_operands (&a) != NO_ERROR)
    {
      return ER_FAILED;
    }
  expr_frames_add (ctx, step->level);
  rc = ((FETCH_ARITH_OP) step->fn) (ctx->thread_p, &a);
  expr_frames_add (ctx, -step->level);
  if (rc == FETCH_ARITH_RAW_LEFT)
    {
      assert (step->out == NULL);	/* T_INCR, T_DECR: never once per execution (fetch_opcode_caches ()) */
      *step->out_cell = a.peek_left;
      return NO_ERROR;
    }
  if (rc != NO_ERROR)
    {
      return ER_FAILED;		/* the interpreter's error exit: the body set the error */
    }

  /* an operator such as ABS returns its fixed operand without conversion */
  numeric_db_value_to_float_domain (a.arithptr->value, a.domain);
  if (step->out != NULL)
    {
      pr_clear_value (step->out);
      if (expr_slot_clone (a.arithptr->value, step->out) != NO_ERROR)
	{
	  return ER_FAILED;	/* the copy failed: nothing is kept for the execution */
	}
      step->once_exec = ctx->prog->n_executions;
      return NO_ERROR;
    }
  *step->out_cell = a.arithptr->value;
  return NO_ERROR;
}

/* The lazy check of a generic step's '?' rule: a NULL left operand jumps over the right (and third) operand's steps
 * onto the generic step and tells it, through its skip mask, which operands the row did not fetch. */
static int
expr_k_jump_skip_generic (EXPR_STEP * step, EXPR_EVAL_CTX * ctx)
{
  if (DB_IS_NULL (*step->arg1p))
    {
      ctx->prog->steps[step->alias_of].skip |= step->aux;
      ctx->jump = step->jump_to;
      return EXPR_JUMPED;
    }
  return NO_ERROR;
}

/* The operand of a date or time function whose fetch error the interpreter replaces (is_argument_wrapped_with_cast_op
 * -- the operand is a CAST the parser wrapped, so the user's value, not the function, failed to convert): the step runs
 * the operand's steps itself and, on an error, sets the conversion error (step->aux) in its place. */
static int
expr_k_try_operand (EXPR_STEP * step, EXPR_EVAL_CTX * ctx)
{
  const int first = (int) (step - ctx->prog->steps) + 1;
  int rc = expr_run_range (ctx->prog, first, step->jump_to, ctx);

  if (rc != NO_ERROR)
    {
      if (er_errid () != ER_OUT_OF_VIRTUAL_MEMORY)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, step->aux, 0);
	}
      return ER_FAILED;
    }
  ctx->jump = step->jump_to;
  return EXPR_JUMPED;
}

#endif /* SERVER_MODE || SA_MODE */

/******************************************************************************
 * compiler
 ******************************************************************************/

static int expr_compile_node (EXPR_BUILD_CTX * bctx, REGU_VARIABLE * regu, bool * compiled_something);
static EXPR_PROG *expr_node_compile (const EXPR_COMPILE_ENV * env, REGU_VARIABLE * regu);
static int expr_compile_nested (EXPR_BUILD_CTX * bctx, REGU_VARIABLE * regu, bool * compiled_something);
static void expr_scan_pred_share_build (EXPR_BUILD_CTX * bctx, EXPR_PRED * root);
static bool expr_literal_same (const DB_VALUE * a, const DB_VALUE * b);
static const TP_DOMAIN *expr_stream_domain (const EXPR_COMPILE_ENV * env, const TP_DOMAIN * domain);

/******************************************************************************
 * sharing a scan's filter values with the scan's other consumers
 *
 * A node's projection and aggregate operands read the scan's columns through
 * TYPE_CONSTANT cells (value-list slots the scan fills), while its data filter
 * names the same columns as TYPE_ATTR_ID; the scan's regu lists say which slot
 * each attribute is fetched into (vfetch_to).  With that mapping an expression
 * in the SELECT list can be recognized as one the filter already computed for
 * the row, and the consumer's cell is wired to the filter's result slot.
 ******************************************************************************/

/* take the scan whose compiled data filter may serve values, when it has one */
static void
expr_share_attach (EXPR_BUILD_CTX * bctx, const void *share_spec)
{
  const ACCESS_SPEC_TYPE *spec = (const ACCESS_SPEC_TYPE *) share_spec;
  const EXPR_PRED *pred;

  if (spec == NULL || spec->type != TARGET_CLASS || spec->where_pred == NULL)
    {
      return;
    }
  if (bctx->env.at_generation)
    {
      /* the filter compiled at XASL generation; the server binds the program to the one its scan holds then */
      pred = (const EXPR_PRED *) bctx->env.share_pred;
    }
  else
    {
      pred = (spec->where_pred->scan_prog_state == 1) ? (const EXPR_PRED *) spec->where_pred->scan_prog : NULL;
    }
  if (pred == NULL || pred->n_share == 0)
    {
      return;
    }
  bctx->share_spec = spec;
  bctx->share_pred = pred;
  bctx->share_gen = bctx->env.at_generation ? 0 : spec->where_pred->scan_prog_gen;
}

/* the attribute the scan fetches into a value-list slot, or -1 */
static int
expr_share_slot_attr (const ACCESS_SPEC_TYPE * spec, const DB_VALUE * slot)
{
  const REGU_VARIABLE_LIST lists[2] = { spec->s.cls_node.cls_regu_list_pred, spec->s.cls_node.cls_regu_list_rest };
  int k;

  for (k = 0; k < 2; k++)
    {
      REGU_VARIABLE_LIST r;

      for (r = lists[k]; r != NULL; r = r->next)
	{
	  if (r->value.type == TYPE_ATTR_ID && r->value.vfetch_to == slot)
	    {
	      return r->value.value.attr_descr.id;
	    }
	}
    }
  return -1;
}

static bool expr_arith_side_effect (OPERATOR_TYPE opcode);

/* is the consumer's subtree (mine) the same expression as the filter's (theirs)? */
static bool
expr_share_same (const EXPR_BUILD_CTX * bctx, const REGU_VARIABLE * mine, const REGU_VARIABLE * theirs)
{
  if (mine == NULL || theirs == NULL)
    {
      return mine == theirs;
    }
  if (REGU_VARIABLE_IS_FLAGED (mine, REGU_VARIABLE_APPLY_COLLATION)
      || REGU_VARIABLE_IS_FLAGED (theirs, REGU_VARIABLE_APPLY_COLLATION))
    {
      return false;
    }
  switch (mine->type)
    {
    case TYPE_CONSTANT:
      /* a value-list slot of the scan vs. the attribute the filter names */
      if (theirs->type == TYPE_ATTR_ID)
	{
	  return mine->xasl == NULL && expr_share_slot_attr (bctx->share_spec, mine->value.dbvalptr) >= 0
	    && expr_share_slot_attr (bctx->share_spec, mine->value.dbvalptr) == theirs->value.attr_descr.id;
	}
      return theirs->type == TYPE_CONSTANT && mine->xasl == NULL && theirs->xasl == NULL
	&& mine->value.dbvalptr == theirs->value.dbvalptr;
    case TYPE_ATTR_ID:
      return theirs->type == TYPE_ATTR_ID && mine->value.attr_descr.id == theirs->value.attr_descr.id;
    case TYPE_DBVAL:
      return theirs->type == TYPE_DBVAL && expr_literal_same (&mine->value.dbval, &theirs->value.dbval);
    case TYPE_POS_VALUE:
      return theirs->type == TYPE_POS_VALUE && mine->value.val_pos == theirs->value.val_pos;
    case TYPE_INARITH:
    case TYPE_OUTARITH:
      {
	const ARITH_TYPE *a = mine->value.arithptr, *b = theirs->value.arithptr;

	if ((theirs->type != TYPE_INARITH && theirs->type != TYPE_OUTARITH) || a == NULL || b == NULL)
	  {
	    return false;
	  }
	if (a->opcode != b->opcode || a->pred != NULL || b->pred != NULL || a->thirdptr != NULL || b->thirdptr != NULL)
	  {
	    return false;
	  }
	if (expr_arith_side_effect (a->opcode))
	  {
	    /* RAND (1), a serial, a session variable: each node keeps a state of its own (the seed, the values it
	     * consumed), so the filter's value is not the projection's (review 2026-10-15) */
	    return false;
	  }
	if (mine->domain == NULL || theirs->domain == NULL || TP_DOMAIN_TYPE (mine->domain) == DB_TYPE_VARIABLE
	    || !tp_domain_match (expr_stream_domain (&bctx->env, mine->domain),
				 expr_stream_domain (&bctx->env, theirs->domain), TP_EXACT_MATCH))
	  {
	    /* the whole domain, not type/precision/scale alone: CAST (s AS ENUM ('b', 'a')) is not CAST (s AS
	     * ENUM ('a', 'b')), and a VARCHAR COLLATE utf8_bin value is not a utf8_en_ci one -- a reader comparing
	     * it with another string hits db_string_compare ()'s collation assert (review 2026-10-15) */
	    return false;
	  }
	if (a->opcode == T_EXTRACT && a->misc_operand != b->misc_operand)
	  {
	    return false;
	  }
	return expr_share_same (bctx, a->leftptr, b->leftptr) && expr_share_same (bctx, a->rightptr, b->rightptr);
      }
    default:
      return false;
    }
}

/* the filter's share index for an expression it already computes, or -1 */
static int
expr_share_find (const EXPR_BUILD_CTX * bctx, const REGU_VARIABLE * regu)
{
  int i;

  for (i = 0; i < bctx->share_pred->n_share; i++)
    {
      if (expr_share_same (bctx, regu, bctx->share_pred->share[i].regu))
	{
	  return i;
	}
    }
  return -1;
}

static void expr_build_free_preds (EXPR_BUILD_CTX * bctx);
static void expr_pred_bind (EXPR_PRED * pred);
static EXPR_PROG *expr_prog_finish (EXPR_BUILD_CTX * bctx, const int *root_cells, int n_roots, EXPR_PRED * extra_pred);
static int expr_prog_prepare (EXPR_PROG * prog, EXPR_EVAL_CTX * ctx);

static int
expr_new_cell (EXPR_BUILD_CTX * bctx, DB_VALUE * stable_addr, int src, REGU_VARIABLE * regu, int share)
{
  if (bctx->n_cells >= EXPR_MAX_STEPS)
    {
      bctx->full = true;
      return -1;
    }
  bctx->cells[bctx->n_cells] = stable_addr;	/* NULL when a step will publish it */
  bctx->cell_is_slot[bctx->n_cells] = (stable_addr == NULL);
  bctx->cell_src[bctx->n_cells] = (unsigned char) src;
  bctx->cell_regu[bctx->n_cells] = regu;
  bctx->cell_share[bctx->n_cells] = (short) share;
  bctx->cell_fixed[bctx->n_cells] = EXPR_CELL_ROW;
  return bctx->n_cells++;
}

/* Hoisting class of a step from the classes of its input cells (a missing input counts as
 * fixed): fixed for the program's lifetime when every input is a literal or was itself
 * derived from literals only, fixed per execution when a host variable is involved, per
 * row otherwise.  Mirrors the once-eval lattice of a register machine: constants seed it
 * and an operation is hoistable exactly when all its operands are. */
static int
expr_cells_fixed_class (const EXPR_BUILD_CTX * bctx, int c1, int c2)
{
  int f1 = (c1 >= 0) ? bctx->cell_fixed[c1] : EXPR_CELL_LITERAL;
  int f2 = (c2 >= 0) ? bctx->cell_fixed[c2] : EXPR_CELL_LITERAL;

  if (f1 == EXPR_CELL_ROW || f2 == EXPR_CELL_ROW)
    {
      return EXPR_CELL_ROW;
    }
  return (f1 == EXPR_CELL_EXEC || f2 == EXPR_CELL_EXEC) ? EXPR_CELL_EXEC : EXPR_CELL_LITERAL;
}

/* Decide whether the step just emitted for cell runs once (literal prologue), once per
 * execution (host-variable prologue) or per row, and record the class on its cell for the
 * steps built on top of it.  Never inside a CASE branch (a branch's steps are a region the
 * branch jump skips).  A step that can fail is hoisted only from the main loop, not from a
 * guarded right-hand side: the interpreter reaches such a side only for the rows whose left
 * operand is not NULL, so computing it unconditionally could raise an error it never would
 * have (1 / ? for a NULL divisor is skipped by "a + 1 / ?" when a is NULL).  A step that
 * cannot fail is hoisted from anywhere but a branch, as the leaf coercions were before. */
static bool expr_step_is_fallible (const EXPR_STEP * step);

static void
expr_step_hoist (EXPR_BUILD_CTX * bctx, EXPR_STEP * step, int cell, int c1, int c2, bool fallible)
{
  int cls = EXPR_CELL_ROW;
  int idx = (int) (step - bctx->steps);

  if (bctx->in_branch == 0 && (!fallible || bctx->cur_guard == 0))
    {
      cls = expr_cells_fixed_class (bctx, c1, c2);
    }
  if (cls != EXPR_CELL_ROW && fallible)
    {
      /* Keep the interpreter's error order.  A hoisted step runs on the first row before
       * every row step, so if a step that can fail was emitted before it -- an earlier
       * column, an earlier operand -- and both fail on that first row, the hoisted one
       * would report its error first where the interpreter reports the other.  Hoist a
       * fallible step only when nothing fallible precedes it in the row loop. */
      int j;

      for (j = 0; j < idx; j++)
	{
	  if (!bctx->step_prologue[j] && !bctx->step_exec_prologue[j] && expr_step_is_fallible (&bctx->steps[j]))
	    {
	      cls = EXPR_CELL_ROW;
	      break;
	    }
	}
    }
  bctx->step_prologue[idx] = (cls == EXPR_CELL_LITERAL);
  bctx->step_exec_prologue[idx] = (cls == EXPR_CELL_EXEC);
  bctx->cell_fixed[cell] = (signed char) cls;
}

/* The kernels by id.  A step names its kernel by id (EXPR_STEP.kernel_id): that is what the compiler decides
 * and what a program carried apart from this process can hold.  The row loop calls the function the id maps to
 * (expr_Kernels, set into EXPR_STEP.kernel when the program is materialized); 0 is no kernel. */
#define EXPR_KERNEL_LIST(X) \
  X (add_int) \
  X (sub_int) \
  X (mul_int) \
  X (div_int) \
  X (add_bigint) \
  X (sub_bigint) \
  X (mul_bigint) \
  X (div_bigint) \
  X (add_double) \
  X (sub_double) \
  X (mul_double) \
  X (add_numeric_float) \
  X (sub_numeric_float) \
  X (mul_numeric) \
  X (div_numeric_float) \
  X (coerce_numeric) \
  X (nvl) \
  X (cast) \
  X (cast_strict) \
  X (cast_int_varchar) \
  X (cast_bigint_varchar) \
  X (extract_date) \
  X (extract_time) \
  X (extract_datetime) \
  X (extract_timestamp_date) \
  X (extract_timestamp_time) \
  X (nullif) \
  X (jump_null_arith) \
  X (jump_null_nullif) \
  X (jump_notnull_nvl) \
  X (jump) \
  X (case_branch) \
  X (case_pub_select) \
  X (case_pub_cast) \
  X (predicate) \
  X (predicate_cast) \
  X (leaf_fetch) \
  X (hostvar) \
  X (fallback) \
  X (fetch) \
  X (relabel) \
  X (nested_prog) \
  X (generic) \
  X (jump_skip_generic) \
  X (try_operand)

enum expr_kernel_id
{
  EXPR_KID_NONE = 0,
#define EXPR_KID_ENUM(name) EXPR_KID_ ## name,
  EXPR_KERNEL_LIST (EXPR_KID_ENUM)
#undef EXPR_KID_ENUM
  EXPR_KID_COUNT
};

#if defined (SERVER_MODE) || defined (SA_MODE)
static const EXPR_KERNEL_FN expr_Kernels[EXPR_KID_COUNT] = {
  NULL,
#define EXPR_KID_FN(name) expr_k_ ## name,
  EXPR_KERNEL_LIST (EXPR_KID_FN)
#undef EXPR_KID_FN
};
#endif /* SERVER_MODE || SA_MODE */

static EXPR_STEP *
expr_new_step (EXPR_BUILD_CTX * bctx, int kernel, int out_cell)
{
  EXPR_STEP *step;

  if (bctx->n_steps >= EXPR_MAX_STEPS)
    {
      bctx->full = true;
      return NULL;
    }
  step = &bctx->steps[bctx->n_steps++];
  memset (step, 0, sizeof (*step));
  step->kernel_id = (unsigned char) kernel;
  step->out_cell = (DB_VALUE **) (intptr_t) out_cell;	/* index; fixed up in materialize */
  step->jump_to = -1;
  step->alias_of = -1;
  step->level = bctx->depth;
  return step;
}

/* Insert a step BEFORE position pos, shifting the steps emitted since then: the NULL check
 * of a lazy right operand is only known to be needed after that operand compiled, yet it
 * must run first.  Every build-order step reference that points at or past pos moves with
 * the steps.  NULL when the program is full. */
static EXPR_STEP *
expr_build_insert_step (EXPR_BUILD_CTX * bctx, int pos, int kernel, int out_cell)
{
  EXPR_STEP *step;
  int j;

  if (bctx->n_steps >= EXPR_MAX_STEPS)
    {
      bctx->full = true;
      return NULL;
    }
  memmove (&bctx->steps[pos + 1], &bctx->steps[pos], sizeof (EXPR_STEP) * (bctx->n_steps - pos));
  memmove (&bctx->step_prologue[pos + 1], &bctx->step_prologue[pos], sizeof (bool) * (bctx->n_steps - pos));
  memmove (&bctx->step_exec_prologue[pos + 1], &bctx->step_exec_prologue[pos], sizeof (bool) * (bctx->n_steps - pos));
  bctx->n_steps++;
  for (j = 0; j < bctx->n_steps; j++)
    {
      if (j == pos)
	{
	  continue;
	}
      /* a jump target is a BOUNDARY ("continue before step r"): inserting at that very
       * boundary keeps it -- the row lands on the inserted step, which precedes the steps
       * that were there.  An alias names a step and moves with it. */
      if (bctx->steps[j].jump_to > pos)
	{
	  bctx->steps[j].jump_to++;
	}
      if (bctx->steps[j].alias_of >= pos)
	{
	  bctx->steps[j].alias_of++;
	}
    }
  step = &bctx->steps[pos];
  memset (step, 0, sizeof (*step));
  step->kernel_id = (unsigned char) kernel;
  step->out_cell = (DB_VALUE **) (intptr_t) out_cell;
  step->jump_to = -1;
  step->alias_of = -1;
  step->level = bctx->depth;
  bctx->step_prologue[pos] = false;
  bctx->step_exec_prologue[pos] = false;
  return step;
}

/* Reserve a step together with the cell it publishes.  Reserving them one after the other
 * left a step in the program when only the cell ran out of room (kernel set, operands and
 * out cell unset): the rejected node's caller went on, the step was materialized against
 * cells[-1] and the kernel dereferenced NULL on the first row.  Neither is emitted unless
 * both fit, so a rejected node leaves nothing behind. */
static EXPR_STEP *
expr_new_step_with_cell (EXPR_BUILD_CTX * bctx, int kernel, int *cell_out)
{
  EXPR_STEP *step;
  int cell;

  if (bctx->n_steps >= EXPR_MAX_STEPS || bctx->n_cells >= EXPR_MAX_STEPS)
    {
      bctx->full = true;
      *cell_out = -1;
      return NULL;
    }
  cell = expr_new_cell (bctx, NULL, EXPR_CSRC_STEP, NULL, -1);
  step = expr_new_step (bctx, kernel, cell);
  assert (cell >= 0 && step != NULL);
  step->out_cell = (DB_VALUE **) (intptr_t) cell;	/* index; fixed up in materialize */
  *cell_out = cell;
  return step;
}

/* build-time position, taken before a node (or a root) is compiled so that everything the
 * attempt emitted can be dropped again when it is rejected */
typedef struct expr_build_mark_s EXPR_BUILD_MARK;
struct expr_build_mark_s
{
  int n_steps, n_cells, n_cse, n_slots, n_guards, n_node_cells, cur_guard, in_branch;
};

static void
expr_build_mark (const EXPR_BUILD_CTX * bctx, EXPR_BUILD_MARK * mark)
{
  mark->n_steps = bctx->n_steps;
  mark->n_cells = bctx->n_cells;
  mark->n_cse = bctx->n_cse;
  mark->n_slots = bctx->n_slots;
  mark->n_guards = bctx->n_guards;
  mark->n_node_cells = bctx->n_node_cells;
  mark->cur_guard = bctx->cur_guard;
  mark->in_branch = bctx->in_branch;
}

/* drop every step, cell, CSE entry and slot emitted since the mark: the predicate trees
 * those steps own go too, and so do their hoisting flags, so a later step landing on the
 * same index starts clean */
static void
expr_build_rewind (EXPR_BUILD_CTX * bctx, const EXPR_BUILD_MARK * mark)
{
  int j;

  for (j = mark->n_steps; j < bctx->n_steps; j++)
    {
      expr_pred_free ((EXPR_PRED *) bctx->steps[j].pred);
      bctx->steps[j].pred = NULL;
      if (bctx->steps[j].kernel_id == EXPR_KID_nested_prog)
	{
	  expr_prog_free ((EXPR_PROG *) bctx->steps[j].fn);
	  bctx->steps[j].fn = NULL;
	}
      bctx->step_prologue[j] = false;
      bctx->step_exec_prologue[j] = false;
    }
  for (j = mark->n_cells; j < bctx->n_cells; j++)
    {
      /* a cell that read a filter slot was counted with it (expr_compile_node_arith ()): the count goes with the
       * cell, or the image claims more shared cells than it carries and its reader refuses it (CBRD-27994), and the
       * flag goes too, or the next cell built at this index passes for a computed one */
      if (bctx->cell_shared[j])
	{
	  bctx->cell_shared[j] = false;
	  bctx->n_shared--;
	}
    }
  bctx->n_steps = mark->n_steps;
  bctx->n_cells = mark->n_cells;
  bctx->n_cse = mark->n_cse;
  bctx->n_slots = mark->n_slots;
  bctx->n_guards = mark->n_guards;
  bctx->n_node_cells = mark->n_node_cells;
  bctx->cur_guard = mark->cur_guard;	/* a failure inside a right-hand region leaves its guard in effect */
  bctx->in_branch = mark->in_branch;
}

/* can this step fail for a non-NULL input?  Publishing a host variable, coercing to NUMERIC
 * and the pure pointer selects cannot; every computing kernel can (an overflow, a division
 * by zero, a failing cast, a comparison that raises); a CASE branch test can (its
 * predicate may raise) and a cast publisher can, so a CASE inside a right operand makes it
 * fallible through them.
 *
 * A leaf fetch is classified as non-failing on purpose, although fetch_peek_dbval () can
 * return an error for it: that happens only when the row itself cannot be decoded (an
 * uninitialized attribute value, a list-file tuple that does not read back), i.e. the
 * record is corrupt, not because of the operand's value.  Treating leaves as fallible
 * would make every right operand that names a column a deferred region -- an indirect
 * call and a region loop on every row of every arithmetic node -- to reproduce, on a
 * corrupt record only, whether the interpreter would have reported the error one fetch
 * earlier or later.  The row fails on either path; only the failing operand differs. */
static bool
expr_step_is_fallible (const EXPR_STEP * step)
{
  return !(step->kernel_id == EXPR_KID_hostvar || step->kernel_id == EXPR_KID_leaf_fetch
	   || step->kernel_id == EXPR_KID_coerce_numeric || step->kernel_id == EXPR_KID_nvl
	   || step->kernel_id == EXPR_KID_extract_date || step->kernel_id == EXPR_KID_extract_time
	   || step->kernel_id == EXPR_KID_extract_datetime || step->kernel_id == EXPR_KID_extract_timestamp_date
	   || step->kernel_id == EXPR_KID_extract_timestamp_time || step->kernel_id == EXPR_KID_jump_null_arith
	   || step->kernel_id == EXPR_KID_jump_null_nullif || step->kernel_id == EXPR_KID_jump_notnull_nvl
	   || step->kernel_id == EXPR_KID_jump || step->kernel_id == EXPR_KID_case_pub_select
	   || step->kernel_id == EXPR_KID_jump_skip_generic);
}

static bool
expr_steps_fallible (const EXPR_BUILD_CTX * bctx, int start)
{
  int j;

  for (j = start; j < bctx->n_steps; j++)
    {
      if (expr_step_is_fallible (&bctx->steps[j]))
	{
	  return true;
	}
    }
  return false;
}

/* The row-step range emitted since start: the steps a scan-filter leaf runs for one operand
 * side.  Hoisted steps (a literal coerced once, a host variable published once per
 * execution) are laid out in the prologues and excluded; the remaining steps stay
 * contiguous after the prologue remap, so the range is [first, first + n) in build order. */
static void
expr_build_row_range (EXPR_BUILD_CTX * bctx, int start, int *range_start, int *range_n)
{
  int j, first = -1, n = 0;

  for (j = start; j < bctx->n_steps; j++)
    {
      if (bctx->step_prologue[j] || bctx->step_exec_prologue[j])
	{
	  continue;
	}
      if (first < 0)
	{
	  first = j;
	}
      n++;
    }
  *range_start = (first < 0) ? start : first;
  *range_n = n;
}

/* CSE lookup: identical construct already compiled in this list? */
static int
expr_cse_find (EXPR_BUILD_CTX * bctx, const void *id, int opcode, int c1, int c2, int c3)
{
  int i;

  for (i = 0; i < bctx->n_cse; i++)
    {
      if (bctx->cse[i].id == id && bctx->cse[i].opcode == opcode && bctx->cse[i].child1 == c1
	  && bctx->cse[i].child2 == c2 && bctx->cse[i].child3 == c3
	  /* a cell published unconditionally, or under exactly the guard in effect here */
	  && (bctx->cse[i].guard == 0 || bctx->cse[i].guard == bctx->cur_guard))
	{
	  return bctx->cse[i].cell;
	}
    }
  return -1;
}

/* guard: the guard the cell is published under -- bctx->cur_guard for a step's cell, 0 for
 * a wired cell (a constant, a host variable published once per execution), which is valid
 * wherever it is read */
static void
expr_cse_add (EXPR_BUILD_CTX * bctx, const void *id, int opcode, int c1, int c2, int c3, int cell, int guard)
{
  if (bctx->n_cse < EXPR_MAX_STEPS)
    {
      bctx->cse[bctx->n_cse].id = id;
      bctx->cse[bctx->n_cse].opcode = opcode;
      bctx->cse[bctx->n_cse].child1 = c1;
      bctx->cse[bctx->n_cse].child2 = c2;
      bctx->cse[bctx->n_cse].child3 = c3;
      bctx->cse[bctx->n_cse].cell = cell;
      bctx->cse[bctx->n_cse].guard = guard;
      bctx->cse[bctx->n_cse].commutable = false;
      bctx->n_cse++;
    }
}

/* Commutation.  a + b and b + a (a * b and b * a) compute the same bits for every operand
 * type the arithmetic arm compiles -- integer and NUMERIC arithmetic is exact before the
 * rounding step, and IEEE 754 addition and multiplication are commutative -- so a node may
 * read the cell of its operand-swapped twin.  Not when either side is evaluated
 * conditionally: "a + b / c" skips b / c for a NULL a while "b / c + a" always computes it
 * (fetch_peek_arith () fetches the right operand only for a non-NULL left one), so the two
 * differ in whether a failing b / c raises.  Only entries whose both operands run on every
 * row are marked commutable (see the arithmetic arm), and only a node whose own right side
 * is eager may take one.  Associativity is not applied: NUMERIC (a + b) + c and a + (b + c)
 * round differently. */
static bool
expr_arith_commutative (OPERATOR_TYPE opcode)
{
  return opcode == T_ADD || opcode == T_MUL;
}

static int
expr_cse_find_commuted (EXPR_BUILD_CTX * bctx, int opcode, int c1, int c2, int c3)
{
  int i;

  for (i = 0; i < bctx->n_cse; i++)
    {
      if (bctx->cse[i].id == NULL && bctx->cse[i].opcode == opcode && bctx->cse[i].commutable
	  && bctx->cse[i].child1 == c2 && bctx->cse[i].child2 == c1 && bctx->cse[i].child3 == c3
	  && (bctx->cse[i].guard == 0 || bctx->cse[i].guard == bctx->cur_guard))
	{
	  return bctx->cse[i].cell;
	}
    }
  return -1;
}

/* the result domain of the step that publishes cell (NULL when the step carries none);
 * a commuted twin may share a NUMERIC cell only when the plan gave both nodes the same
 * precision and scale (it does -- the result domain of + and * is symmetric in its operands --
 * but the trailing coercion writes the first node's domain, so verify) */
static TP_DOMAIN *
expr_cell_step_domain (const EXPR_BUILD_CTX * bctx, int cell)
{
  int i;

  for (i = 0; i < bctx->n_steps; i++)
    {
      if ((int) (intptr_t) bctx->steps[i].out_cell == cell && bctx->steps[i].out != NULL)
	{
	  return bctx->steps[i].domain;
	}
    }
  return NULL;
}

/* Inline literals are immutable, so two literal nodes carrying the same value of the same
 * domain are interchangeable -- the "1" of "1 - disc" and the "1" of "1 + tax" are distinct
 * regu nodes in the plan, one per occurrence in the statement, and without this every
 * sub-expression built on a literal is a CSE miss.  Only exact, non-string types take part
 * (no collation, no coercion); the values are compared bit for bit. */
#define EXPR_CSE_LITERAL (-3)	/* the opcode of a by-value literal entry; id is the DB_VALUE */

static bool
expr_literal_shareable (const DB_VALUE * val)
{
  if (DB_IS_NULL (val))
    {
      return false;
    }
  switch (DB_VALUE_DOMAIN_TYPE (val))
    {
    case DB_TYPE_SHORT:
    case DB_TYPE_INTEGER:
    case DB_TYPE_BIGINT:
    case DB_TYPE_FLOAT:
    case DB_TYPE_DOUBLE:
    case DB_TYPE_NUMERIC:
    case DB_TYPE_DATE:
    case DB_TYPE_TIME:
    case DB_TYPE_TIMESTAMP:
    case DB_TYPE_DATETIME:
      return true;
    default:
      return false;
    }
}

static bool
expr_literal_same (const DB_VALUE * a, const DB_VALUE * b)
{
  DB_TYPE type = DB_VALUE_DOMAIN_TYPE (a);

  if (type != DB_VALUE_DOMAIN_TYPE (b))
    {
      return false;
    }
  switch (type)
    {
    case DB_TYPE_SHORT:
      return db_get_short (a) == db_get_short (b);
    case DB_TYPE_INTEGER:
      return db_get_int (a) == db_get_int (b);
    case DB_TYPE_BIGINT:
      return db_get_bigint (a) == db_get_bigint (b);
    case DB_TYPE_FLOAT:
      return memcmp (&a->data.f, &b->data.f, sizeof (float)) == 0;
    case DB_TYPE_DOUBLE:
      return memcmp (&a->data.d, &b->data.d, sizeof (double)) == 0;
    case DB_TYPE_NUMERIC:
      /* A NUMERIC value keeps its sign in the numeric header, NOT in the magnitude buffer
       * db_locate_numeric () points at (see DB_VALUE_NUMERIC_IS_VALUE_NEGATIVE and
       * numeric_coerce_num_to_num (), which carries the sign as its own argument).
       * Comparing only the buffer made 1.5 and -1.5 the same literal, so "n * 1.5,
       * n * -1.5" shared one step and returned the first column's value twice. */
      {
	int precision_a, scale_a, precision_b, scale_b;
	bool is_float_a, is_float_b;

	/* a float NUMERIC keeps its digits and scale in the value header, not in the domain */
	db_get_numeric_precision_and_scale (a, &precision_a, &scale_a, NULL, &is_float_a);
	db_get_numeric_precision_and_scale (b, &precision_b, &scale_b, NULL, &is_float_b);
	return is_float_a == is_float_b && precision_a == precision_b && scale_a == scale_b
	  && (DB_VALUE_NUMERIC_IS_VALUE_NEGATIVE (a) ? 1 : 0) == (DB_VALUE_NUMERIC_IS_VALUE_NEGATIVE (b) ? 1 : 0)
	  && memcmp (db_locate_numeric (a), db_locate_numeric (b), DB_NUMERIC_BUF_SIZE) == 0;
      }
    case DB_TYPE_DATE:
      return *db_get_date (a) == *db_get_date (b);
    case DB_TYPE_TIME:
      return *db_get_time (a) == *db_get_time (b);
    case DB_TYPE_TIMESTAMP:
      return *db_get_timestamp (a) == *db_get_timestamp (b);
    case DB_TYPE_DATETIME:
      return memcmp (db_get_datetime (a), db_get_datetime (b), sizeof (DB_DATETIME)) == 0;
    default:
      return false;
    }
}

static int
expr_cse_find_literal (EXPR_BUILD_CTX * bctx, const DB_VALUE * val)
{
  int i;

  for (i = 0; i < bctx->n_cse; i++)
    {
      if (bctx->cse[i].opcode == EXPR_CSE_LITERAL && expr_literal_same ((const DB_VALUE *) bctx->cse[i].id, val))
	{
	  return bctx->cse[i].cell;
	}
    }
  return -1;
}

/* the two skip conditions a lazy right-hand side can run under */
#define EXPR_GUARD_LHS_NOT_NULL 1	/* arithmetic, NULLIF: the right side runs for a non-NULL left */
#define EXPR_GUARD_LHS_NULL 2	/* NVL / IFNULL / COALESCE: the right side runs for a NULL left */
#define EXPR_GUARD_SCAN_SIDE 3	/* a scan-filter leaf's operand: runs only when the leaf reaches that side */

/* Enter the guard a right-hand operand compiles under: (enclosing guard, left cell, kind).
 * Two nodes with the same left cell and skip condition, nested the same way, get the same
 * id.  Returns the previous guard through saved; -1 when the guard table is full (the
 * caller declines the node). */
static int
expr_rhs_begin (EXPR_BUILD_CTX * bctx, int lhs_cell, int kind, int *saved)
{
  int i;

  *saved = bctx->cur_guard;
  for (i = 0; i < bctx->n_guards; i++)
    {
      if (bctx->guards[i].parent == *saved && bctx->guards[i].cell == lhs_cell && bctx->guards[i].kind == kind)
	{
	  bctx->cur_guard = i + 1;
	  return bctx->cur_guard;
	}
    }
  if (bctx->n_guards >= EXPR_MAX_STEPS)
    {
      bctx->full = true;
      return -1;
    }
  bctx->guards[bctx->n_guards].parent = *saved;
  bctx->guards[bctx->n_guards].cell = lhs_cell;
  bctx->guards[bctx->n_guards].kind = kind;
  bctx->n_guards++;
  bctx->cur_guard = bctx->n_guards;
  return bctx->cur_guard;
}

/* Leave the right-hand side's guard.  A right-hand side that stays eager (no fallible step,
 * so no region) publishes its cells on every row after all: its CSE entries and its
 * registered nodes (node_cells, from node_start) are re-tagged with the enclosing guard so
 * any later reader may share them; a lazy one keeps its own guard on both. */
static void
expr_rhs_end (EXPR_BUILD_CTX * bctx, int saved, int guard, int cse_start, int node_start, bool lazy)
{
  int i;

  bctx->cur_guard = saved;
  if (!lazy)
    {
      for (i = cse_start; i < bctx->n_cse; i++)
	{
	  if (bctx->cse[i].guard == guard)
	    {
	      bctx->cse[i].guard = saved;
	    }
	}
      for (i = node_start; i < bctx->n_node_cells; i++)
	{
	  if (bctx->node_cells[i].guard == guard)
	    {
	      bctx->node_cells[i].guard = saved;
	    }
	}
    }
}

/******************************************************************************
 * the arithmetic kernel table
 *
 * One cell per (operator, result type, operand mix): the kernel a binary arithmetic node
 * runs, or EXPR_KID_NONE where no kernel exists and the node stays interpreted.  The table is the
 * whole policy -- a reviewer reads a cell, not a switch.
 *
 *   mix SAME         both operands already have the result type: the typed operator
 *   mix NUMERIC_INT  a NUMERIC result over a SHORT/INTEGER/BIGINT side the kernel coerces
 *                    (expr_k_coerce_numeric) -- the "plain" numeric kernels
 ******************************************************************************/
enum expr_arith_op
{ EXPR_OP_ADD = 0, EXPR_OP_SUB, EXPR_OP_MUL, EXPR_OP_DIV, EXPR_OP_COUNT };
enum expr_arith_type
{ EXPR_AT_INTEGER = 0, EXPR_AT_BIGINT, EXPR_AT_DOUBLE, EXPR_AT_NUMERIC, EXPR_AT_COUNT };
/* row = operator, column = result type */
static const int expr_Arith_kernels[EXPR_OP_COUNT][EXPR_AT_COUNT] = {
  /* T_ADD */
  {
   /* INTEGER */ EXPR_KID_add_int,
   /* BIGINT  */ EXPR_KID_add_bigint,
   /* DOUBLE  */ EXPR_KID_add_double,
   /* NUMERIC */ EXPR_KID_add_numeric_float,
   },
  /* T_SUB */
  {
   /* INTEGER */ EXPR_KID_sub_int,
   /* BIGINT  */ EXPR_KID_sub_bigint,
   /* DOUBLE  */ EXPR_KID_sub_double,
   /* NUMERIC */ EXPR_KID_sub_numeric_float,
   },
  /* T_MUL */
  {
   /* INTEGER */ EXPR_KID_mul_int,
   /* BIGINT  */ EXPR_KID_mul_bigint,
   /* DOUBLE  */ EXPR_KID_mul_double,
   /* NUMERIC */ EXPR_KID_mul_numeric,
   },
  /* T_DIV */
  {
   /* INTEGER */ EXPR_KID_div_int,
   /* BIGINT  */ EXPR_KID_div_bigint,
   /* DOUBLE: no kernel -- the overflow-check gating of a double division differs, keep interpreted */
   EXPR_KID_NONE,
   /* NUMERIC */ EXPR_KID_div_numeric_float,
   },
};

/* the table's row for an operator, -1 for one the table does not hold */
static int
expr_arith_op_index (OPERATOR_TYPE opcode)
{
  switch (opcode)
    {
    case T_ADD:
      return EXPR_OP_ADD;
    case T_SUB:
      return EXPR_OP_SUB;
    case T_MUL:
      return EXPR_OP_MUL;
    case T_DIV:
      return EXPR_OP_DIV;
    default:
      return -1;
    }
}

/* the table's column for a result type, -1 for one the table does not hold */
static int
expr_arith_type_index (DB_TYPE type)
{
  switch (type)
    {
    case DB_TYPE_INTEGER:
      return EXPR_AT_INTEGER;
    case DB_TYPE_BIGINT:
      return EXPR_AT_BIGINT;
    case DB_TYPE_DOUBLE:
      return EXPR_AT_DOUBLE;
    case DB_TYPE_NUMERIC:
      return EXPR_AT_NUMERIC;
    default:
      return -1;
    }
}

/* the arithmetic kernel for (opcode, result type) -- a table cell; NULL when unsupported */
static int
expr_arith_kernel (OPERATOR_TYPE opcode, DB_TYPE type)
{
  const int op = expr_arith_op_index (opcode);
  const int at = expr_arith_type_index (type);

  if (op < 0 || at < 0)
    {
      return EXPR_KID_NONE;
    }
  return expr_Arith_kernels[op][at];
}

/******************************************************************************
 * domains (PR#8022, CBRD-27510, CBRD-27583)
 *
 * The compiler fixes a node's domain; a node it leaves DB_TYPE_VARIABLE leaves its type to its values, which the
 * interpreted path computes with (an exception to deciding before the rows).  A program declines such a node.
 ******************************************************************************/

/* The value a TYPE_POS_VALUE publishes: the bound value itself.  The index is into vd->dbval_ptr; -1 when the
 * execution binds no such value (at generation, every position the plan names is bound: see EXPR_COMPILE_ENV) */
static int
expr_pos_value_index (const EXPR_BUILD_CTX * bctx, const REGU_VARIABLE * regu)
{
  if (bctx == NULL || regu->value.val_pos < 0)
    {
      return -1;
    }
  if (bctx->env.at_generation)
    {
      return regu->value.val_pos;
    }
  return (regu->value.val_pos < bctx->env.n_hostvars) ? regu->value.val_pos : -1;
}

/* What the server's unpack derives from the stream, read on the tree the compile runs over (CBRD-27361).  On the
 * server the unpack has set it; at XASL generation the client decides it here the way XASL_TO_STREAM decides what it
 * packs, so both compile the same program. */

/* does the regu convert its value into the domain its consumer wants (CBRD-27583, REGU_VARIABLE.conv)?  The stream
 * carries a conversion when the regu's original domain is another than its domain (xts_regu_converts ()) */
static bool
expr_regu_converts (const EXPR_COMPILE_ENV * env, const REGU_VARIABLE * regu)
{
  if (env->at_generation)
    {
      return regu->original_domain != NULL && regu->original_domain != regu->domain;
    }
  return regu->conv != NULL;
}

/* regu_produced_domain () on either side */
static TP_DOMAIN *
expr_regu_produced_domain (const EXPR_COMPILE_ENV * env, const REGU_VARIABLE * regu)
{
  return expr_regu_converts (env, regu) ? regu->original_domain : regu->domain;
}

/* an addition's, subtraction's, multiplication's or division's decision (ARITH_TYPE.decided.arith), into *out: the
 * unpack's, or at generation the one xts_arith_decided () packs; false for an operand of no fixed domain */
static bool
expr_arith_decided (const EXPR_COMPILE_ENV * env, const ARITH_TYPE * arith, DOMAIN_ARITH * out)
{
  assert (arith_decides_arith (arith));
  if (!env->at_generation)
    {
      *out = *arith_decided_arith (arith);
      return true;
    }
  if (arith->leftptr == NULL || arith->rightptr == NULL || arith->leftptr->domain == NULL
      || TP_DOMAIN_TYPE (arith->leftptr->domain) == DB_TYPE_VARIABLE || arith->rightptr->domain == NULL
      || TP_DOMAIN_TYPE (arith->rightptr->domain) == DB_TYPE_VARIABLE)
    {
      return false;
    }
  const TP_DOMAIN *left = domain_key_value_domain (arith->leftptr->domain);
  const TP_DOMAIN *right = domain_key_value_domain (arith->rightptr->domain);
  const DOMAIN_OPERAND operands[2] = {
    {left, TP_DOMAIN_TYPE (left), -1, false}, {right, TP_DOMAIN_TYPE (right), -1, false}
  };
  DOMAIN_OPERAND_COERCION coercion;
  domain_resolve_operand_coercion (arith->opcode, operands, &coercion);
  *out = coercion.arith;
  return true;
}

/* a comparison term's decided comparison (COMP_EVAL_TERM.compare), into *out: the unpack's, or at generation the one
 * xts_pack_compare () packs; NULL when the term leaves its comparison to its values */
static const DOMAIN_COMPARE *
expr_term_compare (const EXPR_COMPILE_ENV * env, const COMP_EVAL_TERM * et, DOMAIN_COMPARE * out)
{
  if (!env->at_generation)
    {
      return et->compare;
    }
  const TP_DOMAIN *const domain[2] = { et->lhs != NULL ? et->lhs->domain : NULL,
    et->rhs != NULL ? et->rhs->domain : NULL
  };
  bool by_type;
  if (domain_decide_comparison (domain, out, &by_type) != NO_ERROR || !by_type)
    {
      return NULL;
    }
  return out;
}

/* an integer against a NUMERIC whose decided comparison takes both sides as they are (by the exact values): the
 * generic leaf runs that comparison on the unconverted values */
static bool
expr_pred_exact_number (const EXPR_COMPILE_ENV * env, const COMP_EVAL_TERM * et, DB_TYPE t1, DB_TYPE t2)
{
  DOMAIN_COMPARE decided;
  const DOMAIN_COMPARE *compare;

  if (!domain_compare_is_exact_number (t1, t2))
    {
      return false;
    }
  compare = expr_term_compare (env, et, &decided);
  return compare != NULL && compare->method == DOMAIN_COMPARE_DIRECT && compare->conv[0] == NULL
    && compare->conv[1] == NULL && (DB_TYPE) compare->source[0] == t1 && (DB_TYPE) compare->source[1] == t2;
}

/* The domain the server's tree holds for a domain of the tree a compile runs over.  At generation the client's domain
 * objects are not yet what the stream makes of them -- the unpack normalizes a VARCHAR's floating precision and an
 * ENUMERATION's codeset and collation, and equal domains may be different objects -- so where a compile keys on a
 * domain's identity (a cast's or NULLIF's CSE entry, the match of a filter's shared node) it takes the domain the
 * stream gives: packed as XASL_TO_STREAM packs a regu's (OR_PACK_DOMAIN_OBJECT_TO_OID), unpacked into this
 * process's domain cache.  Only as a key: a step keeps the tree's own domain, which an image packs the way the
 * stream does (packing a domain the stream already unpacked need not give it back).  On the server the tree's
 * domains are the stream's already. */
static const TP_DOMAIN *
expr_stream_domain (const EXPR_COMPILE_ENV * env, const TP_DOMAIN * domain)
{
  int stack_buf[64];
  char *buf = (char *) stack_buf;
  TP_DOMAIN *packed, *out = NULL;
  int size, is_null = 0;

  if (!env->at_generation || domain == NULL)
    {
      return domain;
    }
  packed = CONST_CAST (TP_DOMAIN *, domain_key_value_domain (domain));
  size = or_packed_domain_size (packed, 0);
  if (size > (int) sizeof (stack_buf))
    {
      buf = (char *) db_private_alloc (NULL, size);
      if (buf == NULL)
	{
	  /* no key: two equal domains then miss each other, never meet wrongly */
	  return domain;
	}
    }
  (void) or_pack_domain (buf, packed, 0, 0);
  (void) or_unpack_domain (buf, &out, &is_null);
  if (buf != (char *) stack_buf)
    {
      db_private_free_and_init (NULL, buf);
    }
  return (out != NULL) ? out : domain;
}

/* The domain an arithmetic node computes in, as fetch_peek_arith () reads it: its compiled domain.  NULL: the node
 * leaves its type to its values -- the node is declined. */
static TP_DOMAIN *
expr_arith_exec_domain (const EXPR_BUILD_CTX * bctx, const REGU_VARIABLE * regu)
{
  TP_DOMAIN *domain = expr_regu_produced_domain (&bctx->env, regu);

  if (domain == NULL || regu->value.arithptr == NULL || TP_DOMAIN_TYPE (domain) == DB_TYPE_VARIABLE)
    {
      return NULL;
    }
  return domain;
}

/* What a binary arithmetic node the kernels can take makes of its operands (ARITH_TYPE.decided.arith, found at
 * unpack, which converts no operand: generation converts it at its regu), into *plan: one that names a number --
 * the kernels are that typed number operator, computing in its type (arith.type, what
 * qdata_number_operator reads both operands as).  False for any other node, which stays interpreted:
 * a date, string or collection one (another operator's). */
static bool
expr_arith_number_plan (const EXPR_BUILD_CTX * bctx, const ARITH_TYPE * arith, DOMAIN_ARITH * plan)
{
  return arith_decides_arith (arith) && expr_arith_decided (&bctx->env, arith, plan)
    && plan->kind == DOMAIN_ARITH_NUMBER;
}

/* the DB_TYPE a leaf will produce, as known at compile time: its compiled domain's */
static DB_TYPE
expr_leaf_type (EXPR_BUILD_CTX * bctx, REGU_VARIABLE * regu)
{
  if (regu->type == TYPE_POS_VALUE)
    {
      const TP_DOMAIN *domain = expr_hostvar_domain (regu);
      return domain != NULL ? TP_DOMAIN_TYPE (domain) : DB_TYPE_UNKNOWN;
    }
  if (regu->domain != NULL)
    {
      return TP_DOMAIN_TYPE (regu->domain);
    }
  return DB_TYPE_UNKNOWN;
}

/* the compile-time type of any supported node (leaves by value/binding, arithmetic by
 * its fixed result domain) */
static DB_TYPE
expr_node_type (EXPR_BUILD_CTX * bctx, REGU_VARIABLE * regu)
{
  if (regu->type == TYPE_INARITH || regu->type == TYPE_OUTARITH)
    {
      const TP_DOMAIN *domain = expr_arith_exec_domain (bctx, regu);
      return (domain != NULL) ? TP_DOMAIN_TYPE (domain) : DB_TYPE_UNKNOWN;
    }
  return expr_leaf_type (bctx, regu);
}

/* whether a cast is one of the integer cast kernels' (expr_cast_integer_varchar ()): the VARCHAR holds any number of
 * the type, so that neither cast rejects or cuts one */
static bool
expr_cast_is_integer_varchar (DB_TYPE src_type, const TP_DOMAIN * domain)
{
  return (src_type == DB_TYPE_INTEGER || src_type == DB_TYPE_BIGINT) && TP_DOMAIN_TYPE (domain) == DB_TYPE_VARCHAR
    && domain->collation_flag == TP_DOMAIN_COLL_NORMAL && domain->next == NULL
    && (domain->precision == TP_FLOATING_PRECISION_VALUE || domain->precision >= EXPR_INTEGER_STRING_SIZE - 1);
}

/* generic tp_value_compare () is only used for same-type pairs the interpreted path
 * compares without any pre-coercion */
static bool
expr_pred_generic_cmp_type (DB_TYPE type)
{
  switch (type)
    {
    case DB_TYPE_NUMERIC:
    case DB_TYPE_CHAR:
    case DB_TYPE_VARCHAR:
    case DB_TYPE_DATE:
    case DB_TYPE_TIME:
    case DB_TYPE_DATETIME:
    case DB_TYPE_TIMESTAMP:
    case DB_TYPE_SHORT:
    case DB_TYPE_FLOAT:
      return true;
    default:
      return false;
    }
}

/******************************************************************************
 * scan-filter predicates
 *
 * A scan's data filter runs eval_pred () for every row: a recursive walk that
 * re-discovers the tree shape, the term kinds and the operand types on each
 * visit, and compares through eval_value_rel_cmp ()'s per-row type dispatch.
 * The shape, the kinds and the types are all fixed when the XASL is made, so
 * the tree below is built ONCE per execution of the scan (on its first row,
 * released by qexec_clear_pred ()): AND/OR/NOT nodes reuse the compiled
 * predicate walker's Kleene logic, and every comparison is a leaf whose
 * (type, operator) function was resolved at build time.  Operands are fetched
 * per row through the regular fetch path -- lazily-deferred columns keep the
 * exact decode-skipping behavior of the interpreted walk, since a leaf whose
 * left side is NULL never touches its right side, and a term short-circuited
 * by AND/OR is never visited at all.
 *
 * Anything the builder does not cover (subqueries, IN/LIKE/REGEXP terms,
 * mismatched operand types, hostvar-typed sides) leaves the whole tree on the
 * interpreted path -- the caller keeps pr_eval_fnc as before.
 ******************************************************************************/

/* the static type of a scan-filter operand: its plan-time domain, or UNKNOWN */
static DB_TYPE
expr_scan_operand_type (const EXPR_BUILD_CTX * bctx, const REGU_VARIABLE * regu)
{
  if (regu == NULL)
    {
      return DB_TYPE_UNKNOWN;
    }
  if (regu->type == TYPE_POS_VALUE)
    {
      const TP_DOMAIN *domain = expr_hostvar_domain (regu);
      return domain != NULL ? TP_DOMAIN_TYPE (domain) : DB_TYPE_UNKNOWN;
    }
  if (regu->type == TYPE_INARITH || regu->type == TYPE_OUTARITH)
    {
      const TP_DOMAIN *domain = expr_arith_exec_domain (bctx, regu);
      return (domain != NULL) ? TP_DOMAIN_TYPE (domain) : DB_TYPE_UNKNOWN;
    }
  if (regu->domain == NULL)
    {
      return DB_TYPE_UNKNOWN;
    }
  return TP_DOMAIN_TYPE (regu->domain);
}

/* a term the compiler leaves alone: the interpreted evaluator runs the original subtree,
 * so its behavior (subqueries, LIKE/IN/REGEXP terms, mixed-type coercions) is exactly as
 * before; the tree around it still skips eval_pred ()'s per-row shape re-discovery.
 * Plain comparison terms take eval_pred_comp0 () straight -- the same function eval_fnc ()
 * would have picked -- which skips eval_pred ()'s per-call recursion accounting. */
static EXPR_PRED *
expr_scan_pred_interp_leaf (const PRED_EXPR * pr, bool comp0)
{
  EXPR_PRED *pred = (EXPR_PRED *) shmem_alloc_unlimited (SHMEM_ID_XCACHE_META, sizeof (EXPR_PRED));

  if (pred == NULL)
    {
      return NULL;
    }
  memset (pred, 0, sizeof (*pred));
  pred->kind = comp0 ? EXPR_PRED_INTERP_COMP0 : EXPR_PRED_INTERP;
  pred->fetch_src = pr;
  return pred;
}

static bool expr_cell_once_value (const EXPR_BUILD_CTX * bctx, int c, signed char *memo);

/* CBRD-29195: whether every row step emitted since start computes one value for the whole execution -- "? + 1",
 * "CAST (? AS INT)": a step that can fail stays in the region of its side, not in the execution prologue
 * (expr_step_hoist ()), because a row whose other side is NULL, or a scan without rows, must not raise its error.
 * Running such a region on the first row that reaches it, and on no other, raises the error on that same row.  A
 * region with a check or a branch in it keeps running on every row: what its last step has run for is not what the
 * whole region has. */
static bool
expr_scan_region_once (const EXPR_BUILD_CTX * bctx, int start)
{
  signed char memo[EXPR_MAX_STEPS];
  bool once = false;
  int j;

  memset (memo, -1, sizeof (memo));
  for (j = start; j < bctx->n_steps; j++)
    {
      const EXPR_STEP *step = &bctx->steps[j];

      if (bctx->step_prologue[j] || bctx->step_exec_prologue[j])
	{
	  continue;
	}
      if (step->jump_to >= 0 || step->alias_of >= 0
	  || !expr_cell_once_value (bctx, (int) (intptr_t) step->out_cell, memo))
	{
	  return false;
	}
      once = true;
    }
  return once;
}

/* build the compiled tree; NULL on allocation failure or on a tree deeper than
 * depth_limit.  The depth guard mirrors max_recursion_sql_depth: the interpreted
 * eval_pred () counts its per-row recursion and rejects a query past the limit
 * (ER_MAX_RECURSION_SQL_DEPTH), while the compiled walker deliberately skips that
 * accounting -- so a tree deep enough to be rejected must not compile at all.
 * Declining here keeps the whole filter on eval_pred (), which enforces the limit
 * exactly as a build without this feature does, and also bounds this builder's own
 * compile-time recursion. */
/* Compile one operand side of a scan-filter comparison leaf when it is an arithmetic
 * subtree.  Its steps form a range under a guard of their own: the leaf runs
 * the region exactly where eval_pred () would have fetched that side, so nothing outside
 * the leaf may read the cells it publishes (wired constants excepted).  A side the step
 * compiler declines stays on the fetch path -- the mark rewinds whatever it emitted. */
static void
expr_scan_side_compile (EXPR_BUILD_CTX * bctx, EXPR_PRED * pred, REGU_VARIABLE * regu, bool is_rhs, bool shareable)
{
  EXPR_BUILD_MARK mark;
  int saved_guard, guard, start, cse_mark, cell, region_start, region_n, node_mark, i;
  bool compiled_something = false, once;

  if (bctx == NULL || regu == NULL || (regu->type != TYPE_INARITH && regu->type != TYPE_OUTARITH))
    {
      return;
    }
  expr_build_mark (bctx, &mark);
  start = bctx->n_steps;
  cse_mark = bctx->n_cse;
  node_mark = bctx->n_node_cells;
  guard = expr_rhs_begin (bctx, -(++bctx->scan_side_seq), EXPR_GUARD_SCAN_SIDE, &saved_guard);
  if (guard < 0)
    {
      return;
    }
  cell = expr_compile_node (bctx, regu, &compiled_something);
  if (cell < 0)
    {
      /* nothing compiled: the leaf fetches this operand through the interpreter */
      bctx->full = false;
      expr_build_rewind (bctx, &mark);
      bctx->cur_guard = saved_guard;
      bctx->n_node_cells = node_mark;
      return;
    }
  expr_build_row_range (bctx, start, &region_start, &region_n);
  once = expr_scan_region_once (bctx, start);
  expr_rhs_end (bctx, saved_guard, guard, cse_mark, node_mark, true);
  /* A leaf every qualifying row is guaranteed to have evaluated publishes its nodes' values
   * for the scan's other consumers (expr_scan_pred_share_build ()) -- but only the nodes the
   * leaf computes on EVERY row it evaluates: a node under a nested lazy guard (the right side
   * of NVL/IFNULL/COALESCE or of an arithmetic whose left side may be NULL) or inside a CASE
   * branch runs on the rows that take that path only, so an accepted row may have skipped it
   * and its slot still holds the previous row's value.  The side's root and its eager
   * sub-nodes carry this side's guard (an eager right side is re-tagged by expr_rhs_end ()). */
  for (i = node_mark; shareable && i < bctx->n_node_cells; i++)
    {
      if (bctx->node_cells[i].guard == guard && !bctx->node_cells[i].in_branch)
	{
	  bctx->node_cells[i].shareable = true;
	}
    }
  if (is_rhs)
    {
      pred->arg2p = EXPR_ARG_ENCODE (cell);
      pred->rhs_start = region_start;
      pred->rhs_n = region_n;
      pred->rhs_compiled = true;
      pred->rhs_once = once;
    }
  else
    {
      pred->arg1p = EXPR_ARG_ENCODE (cell);
      pred->lhs_start = region_start;
      pred->lhs_n = region_n;
      pred->lhs_compiled = true;
      pred->lhs_once = once;
    }
}

/* shareable: every ancestor of this term is an AND, so a row the whole filter accepts has
 * evaluated this term to a definite TRUE -- both operand sides of a comparison leaf have then
 * run for that row and their compiled values are current when the node's projection or
 * aggregates look at the row.  Under an OR the term may have been skipped for an accepted
 * row, so nothing below it is offered for sharing.  The same holds under a NOT: an AND chain
 * below it short-circuits at its first FALSE, and that FALSE is exactly what makes the row
 * pass, so the later terms have not run (NOT BETWEEN compiles to NOT (a >= lo AND a <= hi) and
 * shared the upper bound's arithmetic stale -- review 2026-09-22). */
static EXPR_PRED *expr_scan_pred_build (EXPR_BUILD_CTX * bctx, const PRED_EXPR * pr, int depth, int depth_limit,
					bool shareable);

/* the operands of a chain of one connective, left to right -- the order eval_pred () visits
 * them whichever way the parser nested the pairs; -1 when the chain is longer than cap */
static int
expr_scan_pred_chain_collect (const PRED_EXPR * pr, BOOL_OP op, const PRED_EXPR ** out, int n, int cap)
{
  if (pr->type == T_PRED && pr->pe.m_pred.bool_op == op)
    {
      n = expr_scan_pred_chain_collect (pr->pe.m_pred.lhs, op, out, n, cap);
      if (n < 0)
	{
	  return -1;
	}
      return expr_scan_pred_chain_collect (pr->pe.m_pred.rhs, op, out, n, cap);
    }
  if (n >= cap)
    {
      return -1;
    }
  out[n] = pr;
  return n + 1;
}

/* A chain of ANDs (or ORs) becomes ONE node holding every operand: the per-row evaluation
 * is a loop over kids[] (expr_pred_eval_chain ()) instead of a descent through the nested
 * pairs the plan carries.  Short-circuit points and evaluation order are those of the
 * nested form, so what a qualifying row is guaranteed to have evaluated -- every operand of
 * an AND chain -- is unchanged, and so is the share registry built from it.  A chain longer
 * than EXPR_MAX_STEPS operands stays interpreted, as a tree deeper than depth_limit does. */
static EXPR_PRED *
expr_scan_pred_build_chain (EXPR_BUILD_CTX * bctx, const PRED_EXPR * pr, int depth, int depth_limit, bool shareable)
{
  const PRED_EXPR *terms[EXPR_MAX_STEPS];
  BOOL_OP op = pr->pe.m_pred.bool_op;
  EXPR_PRED *pred;
  int n, i;

  n = expr_scan_pred_chain_collect (pr, op, terms, 0, EXPR_MAX_STEPS);
  if (n < 2)
    {
      return NULL;
    }
  pred = (EXPR_PRED *) shmem_alloc_unlimited (SHMEM_ID_XCACHE_META, sizeof (EXPR_PRED));
  if (pred == NULL)
    {
      return NULL;
    }
  memset (pred, 0, sizeof (*pred));
  pred->kind = (op == B_AND) ? EXPR_PRED_AND_N : EXPR_PRED_OR_N;
  pred->kids = (EXPR_PRED **) shmem_alloc_unlimited (SHMEM_ID_XCACHE_META, sizeof (EXPR_PRED *) * n);
  if (pred->kids == NULL)
    {
      shmem_free_and_init (pred);
      return NULL;
    }
  memset (pred->kids, 0, sizeof (EXPR_PRED *) * n);
  pred->n_kids = n;		/* set first, so a partial build frees what it made */
  for (i = 0; i < n; i++)
    {
      pred->kids[i] = expr_scan_pred_build (bctx, terms[i], depth + 1, depth_limit, shareable && op == B_AND);
      if (pred->kids[i] == NULL)
	{
	  expr_pred_free (pred);
	  return NULL;
	}
    }
  return pred;
}

/* The comparisons whose host variable a leaf pins (expr_scan_pred_build ()): the left side of type to, a host
 * variable of type from that the term converts into it.  The conversion runs at execution, where the leaf can no
 * longer fall back to the interpreter, so only one that cannot fail: a narrower number into DOUBLE, BIGINT or INTEGER,
 * the types a leaf compares directly. */
static bool
expr_pin_hostvar_safe (DB_TYPE to, DB_TYPE from)
{
  switch (to)
    {
    case DB_TYPE_DOUBLE:
      return (from == DB_TYPE_SHORT || from == DB_TYPE_INTEGER || from == DB_TYPE_BIGINT || from == DB_TYPE_FLOAT
	      || from == DB_TYPE_NUMERIC || from == DB_TYPE_MONETARY);
    case DB_TYPE_BIGINT:
      return (from == DB_TYPE_SHORT || from == DB_TYPE_INTEGER);
    case DB_TYPE_INTEGER:
      return (from == DB_TYPE_SHORT);
    default:
      return false;
    }
}

static EXPR_PRED *
expr_scan_pred_build (EXPR_BUILD_CTX * bctx, const PRED_EXPR * pr, int depth, int depth_limit, bool shareable)
{
  EXPR_PRED *pred = NULL, *lhs = NULL;

  if (pr == NULL || depth >= depth_limit)
    {
      return NULL;
    }

  switch (pr->type)
    {
    case T_PRED:
      if (pr->pe.m_pred.bool_op != B_AND && pr->pe.m_pred.bool_op != B_OR)
	{
	  return expr_scan_pred_interp_leaf (pr, false);
	}
      return expr_scan_pred_build_chain (bctx, pr, depth, depth_limit, shareable);

    case T_NOT_TERM:
      /* nothing below a NOT is shared: see the note on shareable above */
      lhs = expr_scan_pred_build (bctx, pr->pe.m_not_term, depth + 1, depth_limit, false);
      if (lhs == NULL)
	{
	  return NULL;
	}
      pred = (EXPR_PRED *) shmem_alloc_unlimited (SHMEM_ID_XCACHE_META, sizeof (EXPR_PRED));
      if (pred == NULL)
	{
	  expr_pred_free (lhs);
	  return NULL;
	}
      memset (pred, 0, sizeof (*pred));
      pred->kind = EXPR_PRED_NOT;
      pred->lhs = lhs;
      return pred;

    case T_EVAL_TERM:
      {
	const COMP_EVAL_TERM *et;
	DB_TYPE t1, t2, fast_type;
	DB_VALUE pinned;
	bool pin_rhs = false, pin_hostvar = false, exact;

	if (pr->pe.m_eval_term.et_type != T_COMP_EVAL_TERM)
	  {
	    return expr_scan_pred_interp_leaf (pr, false);
	  }
	et = &pr->pe.m_eval_term.et.et_comp;

	switch (et->rel_op)
	  {
	  case R_EQ:
	  case R_NE:
	  case R_LT:
	  case R_LE:
	  case R_GT:
	  case R_GE:
	    break;
	  default:
	    /* IS NULL / EXISTS / NULLSAFE / set and list relations keep eval_pred () */
	    return expr_scan_pred_interp_leaf (pr, false);
	  }

	if (et->lhs == NULL || et->rhs == NULL || et->lhs->type == TYPE_LIST_ID || et->rhs->type == TYPE_LIST_ID)
	  {
	    /* linked subqueries evaluate through eval_pred_comp3 (); interpreted */
	    return expr_scan_pred_interp_leaf (pr, false);
	  }

	t1 = expr_scan_operand_type (bctx, et->lhs);
	t2 = expr_scan_operand_type (bctx, et->rhs);
	db_make_null (&pinned);
	if (t1 != t2 && t1 != DB_TYPE_UNKNOWN && t2 != DB_TYPE_UNKNOWN
	    && ((et->rhs->type == TYPE_DBVAL && !DB_IS_NULL (&et->rhs->value.dbval))
		|| (et->rhs->type == TYPE_POS_VALUE && expr_pin_hostvar_safe (t1, t2))))
	  {
	    /* a literal right operand the term's comparison converts into the left side's type (CBRD-27583, the
	     * compiler's decision) - a number into the more general number ("n * m > 1"), a string into the
	     * date/time it is compared with ("dt >= '2024-01-01'") - is converted once, by that comparison's converter,
	     * into the leaf's own value; the leaf then compares same-typed sides.  A literal the statement's
	     * auto-parameterization made a host variable ("d < 24" on a DOUBLE d) is pinned the same way, but its
	     * value comes with each execution: the build only marks it, and the server converts the bound value with
	     * the same converter once per execution (expr_pred_pin_hostvar ()), where the interpreter converts it on
	     * every row (CBRD-28165). */
	    DOMAIN_COMPARE decided;
	    const DOMAIN_COMPARE *compare = expr_term_compare (&bctx->env, et, &decided);
	    const bool pins = compare != NULL && compare->conv[0] == NULL && compare->conv[1] != NULL
	      && TP_DOMAIN_TYPE (compare->target[1]) == t1
	      && ((TP_IS_NUMERIC_TYPE (t1) && TP_IS_NUMERIC_TYPE (t2))
		  || (TP_IS_DATE_OR_TIME_TYPE (t1) && TP_IS_CHAR_TYPE (t2)));
	    if (pins && et->rhs->type == TYPE_POS_VALUE)
	      {
		pin_rhs = pin_hostvar = true;
		t2 = t1;
	      }
	    else if (pins && tp_value_convert (compare->conv[1], compare->target[1], &et->rhs->value.dbval, &pinned)
		     == DOMAIN_COMPATIBLE && DB_VALUE_DOMAIN_TYPE (&pinned) == t1)
	      {
		pin_rhs = true;
		t2 = t1;
	      }
	    else
	      {
		pr_clear_value (&pinned);
	      }
	  }
	exact = !pin_rhs && expr_pred_exact_number (&bctx->env, et, t1, t2);
	if (!exact && (t1 != t2 || t1 == DB_TYPE_UNKNOWN
		       || !(t1 == DB_TYPE_INTEGER || t1 == DB_TYPE_BIGINT || t1 == DB_TYPE_DOUBLE
			    || expr_pred_generic_cmp_type (t1))))
	  {
	    /* differing sides: the plain term evaluator compares them */
	    pr_clear_value (&pinned);
	    return expr_scan_pred_interp_leaf (pr, true);
	  }
	fast_type = (!exact && (t1 == DB_TYPE_INTEGER || t1 == DB_TYPE_BIGINT || t1 == DB_TYPE_DOUBLE
				|| t1 == DB_TYPE_DATE)) ? t1 : DB_TYPE_UNKNOWN;

	pred = (EXPR_PRED *) shmem_alloc_unlimited (SHMEM_ID_XCACHE_META, sizeof (EXPR_PRED));
	if (pred == NULL)
	  {
	    pr_clear_value (&pinned);
	    return NULL;
	  }
	memset (pred, 0, sizeof (*pred));
	pred->kind = EXPR_PRED_COMP_FETCH;
	pred->fetch_lhs = et->lhs;
	pred->fetch_rhs = et->rhs;
	pred->fetch_src = pr;
	if (pin_rhs)
	  {
	    /* the right holder points at the coerced literal for good (expr_pred_bind ()); the row never fetches it
	     * -- for a pinned host variable that value is the execution's (NULL here, filled on the leaf's first use) */
	    pred->rhs_pinned = true;
	    pred->pinned_rhs = pinned;
	    pred->rhs_pin_hostvar = pin_hostvar;
	  }
	pred->rel_op = et->rel_op;
	pred->fast_type = fast_type;
	/* the operands compile under this leaf's own eval_pred () frame: the predicate depth so
	 * far plus one, the way the interpreter's counter stands when it fetches them */
	bctx->depth = depth + 1;
	expr_scan_side_compile (bctx, pred, et->lhs, false, shareable);
	expr_scan_side_compile (bctx, pred, et->rhs, true, shareable);
	bctx->depth = 0;
	return pred;
      }

    default:
      return expr_scan_pred_interp_leaf (pr, false);
    }
}

/* count the compiled comparison leaves: the tree earns its keep only if at least one
 * comparison actually skips the interpreted term machinery */
static int
expr_scan_pred_fetch_leaves (const EXPR_PRED * pred)
{
  if (pred == NULL)
    {
      return 0;
    }
  if (pred->kind == EXPR_PRED_COMP_FETCH)
    {
      return 1;
    }
  if (pred->kids != NULL)
    {
      int i, n = 0;

      for (i = 0; i < pred->n_kids; i++)
	{
	  n += expr_scan_pred_fetch_leaves (pred->kids[i]);
	}
      return n;
    }
  return expr_scan_pred_fetch_leaves (pred->lhs) + expr_scan_pred_fetch_leaves (pred->rhs);
}

/* does any leaf of the tree carry a compiled operand side? */
static bool
expr_scan_pred_has_compiled_side (const EXPR_PRED * pred)
{
  if (pred == NULL)
    {
      return false;
    }
  if (pred->kind == EXPR_PRED_COMP_FETCH && (pred->lhs_compiled || pred->rhs_compiled))
    {
      return true;
    }
  if (pred->kids != NULL)
    {
      int i;

      for (i = 0; i < pred->n_kids; i++)
	{
	  if (expr_scan_pred_has_compiled_side (pred->kids[i]))
	    {
	      return true;
	    }
	}
      return false;
    }
  return expr_scan_pred_has_compiled_side (pred->lhs) || expr_scan_pred_has_compiled_side (pred->rhs);
}

static void *
expr_scan_pred_compile_env (const EXPR_COMPILE_ENV * env, const PRED_EXPR * pr)
{
  EXPR_BUILD_CTX *bctx;
  EXPR_PRED *pred;
  bool has_compiled_side;

  /* the operand steps of the comparison leaves build into one program the tree owns */
  bctx = (EXPR_BUILD_CTX *) db_private_alloc (NULL, sizeof (EXPR_BUILD_CTX));
  if (bctx == NULL)
    {
      return NULL;
    }
  expr_build_ctx_begin (bctx, env);

  /* a filter tree deeper than the limit stays interpreted (its own guard; the operand programs check theirs on the row) */
  pred = expr_scan_pred_build (bctx, pr, 0, prm_get_integer_value (PRM_ID_MAX_RECURSION_SQL_DEPTH), true);
  if (pred == NULL)
    {
      expr_build_free_preds (bctx);
      expr_build_ctx_end (bctx);
      db_private_free_and_init (NULL, bctx);
      return NULL;
    }
  has_compiled_side = expr_scan_pred_has_compiled_side (pred);
  if (!has_compiled_side
      && (expr_scan_pred_fetch_leaves (pred) == 0
	  || (pred->kind == EXPR_PRED_COMP_FETCH && pred->fast_type == DB_TYPE_UNKNOWN)))
    {
      /* nothing compiled (all-interp tree), or a single generic-compare leaf that would
       * make the same calls eval_pred_comp0 () makes: pure indirection, dropped */
      expr_pred_free (pred);
      expr_build_ctx_end (bctx);
      db_private_free_and_init (NULL, bctx);
      return NULL;
    }
  if (has_compiled_side)
    {
      pred->prog = expr_prog_finish (bctx, NULL, 0, pred);
      if (pred->prog == NULL)
	{
	  /* the step-owned predicate trees are gone with the failed finish; the tree's own
	   * encoded indexes are meaningless without a program, so the filter stays interpreted */
	  expr_pred_free (pred);
	  expr_build_ctx_end (bctx);
	  db_private_free_and_init (NULL, bctx);
	  return NULL;
	}
      expr_scan_pred_share_build (bctx, pred);
    }
  expr_pred_bind (pred);
  expr_build_ctx_end (bctx);
  db_private_free_and_init (NULL, bctx);
  return pred;
}

void *
expr_scan_pred_compile (cubthread::entry * thread_p, const PRED_EXPR * pr, val_descr * vd)
{
  const EXPR_COMPILE_ENV env = expr_server_env (thread_p, vd);

  return expr_scan_pred_compile_env (&env, pr);
}

/* CBRD-27361: the data filter compiled at XASL generation, over the client's tree, for its image
 * (expr_scan_pred_image_pack ()) */
void *
expr_scan_pred_compile_at_generation (const PRED_EXPR * pr)
{
  EXPR_COMPILE_ENV env;

  env.thread_p = NULL;
  env.vd = NULL;
  env.n_hostvars = 0;
  env.at_generation = true;
  env.share_pred = NULL;
  env.nest_memo = NULL;
  return expr_scan_pred_compile_env (&env, pr);
}

/* The registry of values the filter computes that the scan's other consumers may read:
 * every shareable arithmetic node whose step owns a result slot -- that slot's address is
 * what the node's cell holds on every row (materialized once), so a consumer can wire a
 * cell of its own to it.  Pointer-select nodes (NVL, a CASE without a cast) publish a
 * different address per row and are left out, and so is the slot of a generic step: it holds
 * the value of the execution (expr_compile_generic ()), which a consumer computes once on its
 * own, and a shared value the page batch does not carry would keep the scan off the batch. */
static void
expr_scan_pred_share_build (EXPR_BUILD_CTX * bctx, EXPR_PRED * root)
{
  int i, j, n = 0;

  for (i = 0; i < bctx->n_node_cells; i++)
    {
      n += bctx->node_cells[i].shareable ? 1 : 0;
    }
  if (n == 0)
    {
      return;
    }
  root->share = (struct expr_share *) shmem_alloc_unlimited (SHMEM_ID_XCACHE_META, sizeof (struct expr_share) * n);
  if (root->share == NULL)
    {
      return;
    }
  for (i = 0; i < bctx->n_node_cells; i++)
    {
      int cell = bctx->node_cells[i].cell;
      bool owns_slot = false;

      if (!bctx->node_cells[i].shareable)
	{
	  continue;
	}
      /* the build-time steps still carry their encoded out cell and owned-slot marker */
      for (j = 0; j < bctx->n_steps; j++)
	{
	  if ((intptr_t) bctx->steps[j].out_cell == cell && bctx->steps[j].out != NULL
	      && bctx->steps[j].kernel_id != EXPR_KID_generic)
	    {
	      owns_slot = true;
	      break;
	    }
	}
      if (owns_slot && root->prog->cells[cell] != NULL)
	{
	  root->share[root->n_share].regu = bctx->node_cells[i].regu;
	  root->share[root->n_share].slot = root->prog->cells[cell];
	  root->share[root->n_share].cell = cell;
	  root->n_share++;
	}
    }
}

#if defined (SERVER_MODE) || defined (SA_MODE)
/* The execution's value of a host variable a leaf pinned (expr_scan_pred_build ()): the bound value converted by the
 * term's decided converter into the left side's type, as eval_value_rel_cmp () converts it on every row -- here once per
 * execution, on the leaf's first use (expr_scan_side_value ()) or before a page batch loads its constants
 * (expr_scan_pred_prepare ()).  Another execution has another query id and may bind another value.  A NULL bound value
 * stays NULL, which the leaf answers UNKNOWN as it does a NULL side; without a query id the value is converted on every
 * use. */
static int
expr_pred_pin_hostvar (EXPR_PRED * pred, cubthread::entry * thread_p, val_descr * vd)
{
  const unsigned long long stamp =
    (vd != NULL && vd->xasl_state != NULL) ? (unsigned long long) vd->xasl_state->query_id : 0;
  DB_VALUE *bound = NULL;

  if (pred->pin_stamp_valid && pred->pin_stamp == stamp)
    {
      return NO_ERROR;
    }
  pr_clear_value (&pred->pinned_rhs);
  db_make_null (&pred->pinned_rhs);
  if (fetch_peek_dbval (thread_p, pred->fetch_rhs, vd, NULL, NULL, NULL, &bound) != NO_ERROR)
    {
      return ER_FAILED;
    }
  if (bound != NULL && !DB_IS_NULL (bound))
    {
      const DOMAIN_COMPARE *compare = pred->compare;
      TP_DOMAIN_STATUS status;

      if (compare == NULL || compare->conv[1] == NULL)
	{
	  /* the build pins a host variable only when the term's decided comparison converts the right side
	   * (expr_scan_pred_build ()), and the leaf takes the comparison of the term the server unpacked
	   * (expr_pred_bind ()); if the two disagree, the bound value has no converter: fail the scan instead of reading
	   * through NULL */
	  assert (false);
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
	  return ER_FAILED;
	}
      status = tp_value_convert (compare->conv[1], compare->target[1], bound, &pred->pinned_rhs);
      if (status != DOMAIN_COMPATIBLE || DB_VALUE_DOMAIN_TYPE (&pred->pinned_rhs) != pred->fast_type)
	{
	  /* expr_pin_hostvar_safe () admits only the conversions that cannot fail */
	  assert (false);
	  pr_clear_value (&pred->pinned_rhs);
	  db_make_null (&pred->pinned_rhs);
	  (void) tp_domain_status_er_set ((status == DOMAIN_COMPATIBLE) ? DOMAIN_INCOMPATIBLE : status, ARG_FILE_LINE,
					  bound, compare->target[1]);
	  return ER_FAILED;
	}
    }
  pred->pin_stamp = stamp;
  pred->pin_stamp_valid = (stamp != 0);
  return NO_ERROR;
}

/* whether a leaf of the tree pins a host variable */
static bool
expr_pred_has_pin_hostvar (const EXPR_PRED * pred)
{
  int i;

  if (pred == NULL)
    {
      return false;
    }
  if (pred->rhs_pin_hostvar || expr_pred_has_pin_hostvar (pred->lhs) || expr_pred_has_pin_hostvar (pred->rhs))
    {
      return true;
    }
  for (i = 0; pred->kids != NULL && i < pred->n_kids; i++)
    {
      if (expr_pred_has_pin_hostvar (pred->kids[i]))
	{
	  return true;
	}
    }
  return false;
}

/* the execution's value of every host variable the tree pins (expr_pred_pin_hostvar ()) */
static int
expr_pred_pin_hostvars (EXPR_PRED * pred, cubthread::entry * thread_p, val_descr * vd)
{
  int i, error;

  if (pred == NULL)
    {
      return NO_ERROR;
    }
  if (pred->rhs_pin_hostvar)
    {
      error = expr_pred_pin_hostvar (pred, thread_p, vd);
      if (error != NO_ERROR)
	{
	  return error;
	}
    }
  error = expr_pred_pin_hostvars (pred->lhs, thread_p, vd);
  if (error == NO_ERROR)
    {
      error = expr_pred_pin_hostvars (pred->rhs, thread_p, vd);
    }
  for (i = 0; error == NO_ERROR && pred->kids != NULL && i < pred->n_kids; i++)
    {
      error = expr_pred_pin_hostvars (pred->kids[i], thread_p, vd);
    }
  return error;
}

/* forget the executions the tree's pinned host variables hold values of, as expr_prog_reset () forgets its prologues --
 * the value too, so that nothing reads the last execution's before the next one converts its own */
static void
expr_pred_pin_reset (EXPR_PRED * pred)
{
  int i;

  if (pred == NULL)
    {
      return;
    }
  if (pred->rhs_pin_hostvar)
    {
      pred->pin_stamp_valid = false;
      pr_clear_value (&pred->pinned_rhs);
      db_make_null (&pred->pinned_rhs);
    }
  expr_pred_pin_reset (pred->lhs);
  expr_pred_pin_reset (pred->rhs);
  for (i = 0; pred->kids != NULL && i < pred->n_kids; i++)
    {
      expr_pred_pin_reset (pred->kids[i]);
    }
}

/* The steps [start, end) of a side that computes one value for the execution (expr_scan_region_once ()): they run on
 * the first call of an execution, where a failure leaves no mark, and not again in it.  The region's last step carries
 * the mark (EXPR_STEP.once_exec); a generic step there keeps the same one for itself (expr_k_generic ()).  The caller
 * has settled the execution (expr_prog_prepare ()); without an execution identity every row is a new one. */
STATIC_INLINE int
expr_run_once_region (EXPR_PROG * prog, int start, int end, EXPR_EVAL_CTX * ctx)
{
  EXPR_STEP *last = &prog->steps[end - 1];
  int rc;

  /* a step that has computed nothing has the mark 0 (EXPR_STEP.once_exec), which must not pass for this execution's */
  assert (prog->n_executions > 0);
  if (likely (last->once_exec == prog->n_executions))
    {
      return NO_ERROR;
    }
  rc = expr_run_range (prog, start, end, ctx);
  if (rc == NO_ERROR)
    {
      last->once_exec = prog->n_executions;
    }
  return rc;
}

/* mirror of the eval_pred () walk over the compiled tree; fetch errors are V_ERROR and
 * a NULL side is V_UNKNOWN before the right side is even fetched, exactly as
 * eval_pred_comp0 () orders them */
/* one operand side of a scan-filter leaf for the current row: its compiled region, or the
 * regular fetch into the leaf's holder.  Either way the value is then readable through the
 * side's argument cell. */
STATIC_INLINE int
expr_scan_side_value (EXPR_PRED * pred, bool is_rhs, EXPR_EVAL_CTX * ctx)
{
  if (is_rhs && pred->rhs_pinned)
    {
      /* the coerced literal sits in the leaf; a pinned host variable is converted on its first use in the execution */
      return pred->rhs_pin_hostvar ? expr_pred_pin_hostvar (pred, ctx->thread_p, ctx->vd) : NO_ERROR;
    }
  if (is_rhs ? pred->rhs_compiled : pred->lhs_compiled)
    {
      int n = is_rhs ? pred->rhs_n : pred->lhs_n;

      int start = is_rhs ? pred->rhs_start : pred->lhs_start;

      if (is_rhs ? pred->rhs_once : pred->lhs_once)
	{
	  return expr_run_once_region (ctx->prog, start, start + n, ctx);
	}
      return (n > 0) ? expr_run_range (ctx->prog, start, start + n, ctx) : NO_ERROR;
    }
  return fetch_peek_dbval (ctx->thread_p, is_rhs ? pred->fetch_rhs : pred->fetch_lhs, ctx->vd, NULL, ctx->obj_oid,
			   NULL, is_rhs ? &pred->fetched2 : &pred->fetched1);
}

static DB_LOGICAL
expr_scan_pred_eval_node (EXPR_PRED * pred, EXPR_EVAL_CTX * ctx)
{
  DB_LOGICAL r1, r2;

  switch (pred->kind)
    {
    case EXPR_PRED_COMP_FETCH:
      {
	if (expr_scan_side_value (pred, false, ctx) != NO_ERROR)
	  {
	    return V_ERROR;
	  }
	if (DB_IS_NULL (*pred->arg1p))
	  {
	    return V_UNKNOWN;
	  }
	if (expr_scan_side_value (pred, true, ctx) != NO_ERROR)
	  {
	    return V_ERROR;
	  }
	EXPR_PRED_ASSERT_TYPES (pred, *pred->arg1p, *pred->arg2p);
	return pred->eval (pred);
      }

    case EXPR_PRED_INTERP_COMP0:
      /* a plain comparison the leaf table does not cover (mixed types): the same
       * function eval_fnc () would have picked, with its coercion */
      return eval_pred_comp0 (ctx->thread_p, (const PRED_EXPR *) pred->fetch_src, ctx->vd, ctx->obj_oid);

    case EXPR_PRED_INTERP:
      /* a term the compiler left alone: the original subtree, evaluated verbatim */
      return eval_pred (ctx->thread_p, (const PRED_EXPR *) pred->fetch_src, ctx->vd, ctx->obj_oid);

    case EXPR_PRED_AND:
      /* Kleene AND with immediate exit on V_FALSE/V_ERROR == the eval_pred () loop */
      r1 = expr_scan_pred_eval_node (pred->lhs, ctx);
      if (r1 == V_FALSE || r1 == V_ERROR)
	{
	  return r1;
	}
      r2 = expr_scan_pred_eval_node (pred->rhs, ctx);
      if (r2 == V_FALSE || r2 == V_ERROR)
	{
	  return r2;
	}
      return (r1 == V_UNKNOWN || r2 == V_UNKNOWN) ? V_UNKNOWN : V_TRUE;

    case EXPR_PRED_OR:
      r1 = expr_scan_pred_eval_node (pred->lhs, ctx);
      if (r1 == V_TRUE || r1 == V_ERROR)
	{
	  return r1;
	}
      r2 = expr_scan_pred_eval_node (pred->rhs, ctx);
      if (r2 == V_TRUE || r2 == V_ERROR)
	{
	  return r2;
	}
      return (r1 == V_UNKNOWN || r2 == V_UNKNOWN) ? V_UNKNOWN : V_FALSE;

    case EXPR_PRED_AND_N:
      return expr_pred_eval_chain (pred, ctx, true);
    case EXPR_PRED_OR_N:
      return expr_pred_eval_chain (pred, ctx, false);

    case EXPR_PRED_NOT:
      /* mirror of eval_negative () */
      r1 = expr_scan_pred_eval_node (pred->lhs, ctx);
      if (r1 == V_TRUE)
	{
	  return V_FALSE;
	}
      if (r1 == V_FALSE)
	{
	  return V_TRUE;
	}
      return r1;

    default:
      assert (false);
      return V_ERROR;
    }
}

DB_LOGICAL
expr_scan_pred_eval (void *compiled, cubthread::entry * thread_p, val_descr * vd, OID * obj_oid)
{
  EXPR_PRED *root = (EXPR_PRED *) compiled;
  EXPR_EVAL_CTX ctx;

  ctx.thread_p = thread_p;
  ctx.vd = vd;
  ctx.obj_oid = obj_oid;
  ctx.tpl = NULL;
  ctx.prog = root->prog;
  ctx.checked = false;
  if (root->prog != NULL)
    {
      expr_ctx_arm_depth (&ctx, root->prog);
      if (unlikely (expr_prog_prepare (root->prog, &ctx) != NO_ERROR))
	{
	  return V_ERROR;
	}
    }
  return expr_scan_pred_eval_node (root, &ctx);
}

#endif /* SERVER_MODE || SA_MODE */

void
expr_scan_pred_free (void *compiled)
{
  EXPR_PRED *root = (EXPR_PRED *) compiled;

  if (root == NULL)
    {
      return;
    }
  if (root->prog != NULL)
    {
      expr_prog_free (root->prog);
      root->prog = NULL;
    }
  if (root->share != NULL && !root->in_clone)
    {
      shmem_free_and_init (root->share);
    }
  expr_pred_free (root);
}

#if defined (SERVER_MODE) || defined (SA_MODE)
void
expr_scan_pred_reset (void *compiled)
{
  EXPR_PRED *root = (EXPR_PRED *) compiled;

  if (root != NULL)
    {
      if (root->prog != NULL)
	{
	  expr_prog_reset (root->prog);
	}
      if (root->pin_hostvar_any != 1)
	{
	  expr_pred_pin_reset (root);
	}
    }
}

void
expr_scan_pred_dump (FILE * fp, const void *compiled, int indent)
{
  const EXPR_PRED *root = (const EXPR_PRED *) compiled;

  if (root != NULL && root->prog != NULL)
    {
      expr_prog_dump (fp, root->prog, indent);
    }
}

/* ---- views for the page batch (expr_compile.h) ---------------------------------------- */

/* the kids of a root the batch can take term by term: the single leaf itself, or the AND chain's terms */
static EXPR_PRED *
expr_scan_pred_kid (EXPR_PRED * root, int kid)
{
  if (root->kind == EXPR_PRED_AND_N)
    {
      return (kid >= 0 && kid < root->n_kids) ? root->kids[kid] : NULL;
    }
  return (kid == 0 && (root->kind == EXPR_PRED_COMP_FETCH || root->kind == EXPR_PRED_OR_N)) ? root : NULL;
}

int
expr_scan_pred_root_shape (const void *compiled, int *n_kids)
{
  const EXPR_PRED *root = (const EXPR_PRED *) compiled;

  *n_kids = 0;
  if (root == NULL)
    {
      return -1;
    }
  if (root->kind == EXPR_PRED_COMP_FETCH || root->kind == EXPR_PRED_OR_N)
    {
      /* an OR root is one term: the batch runs it as an OR of raw leaves, or per row */
      *n_kids = 1;
      return 1;
    }
  if (root->kind == EXPR_PRED_AND_N)
    {
      *n_kids = root->n_kids;
      return 2;
    }
  return -1;
}

static const DB_VALUE *expr_raw_pos_value (const REGU_VARIABLE * k, const val_descr * vd);
static bool expr_pred_term_numeric_info (const PRED_EXPR * pr, const val_descr * vd, EXPR_RAW_LEAF_INFO * out);

static bool expr_pred_term_raw_info (const PRED_EXPR * pr, const val_descr * vd, EXPR_RAW_LEAF_INFO * out);
static bool expr_scan_pred_node_raw_info (const EXPR_PRED * root, const EXPR_PRED * pred, const val_descr * vd,
					  EXPR_RAW_LEAF_INFO * out);

int
expr_scan_pred_share_count (const void *compiled)
{
  return (compiled != NULL) ? ((const EXPR_PRED *) compiled)->n_share : 0;
}

bool
expr_scan_pred_share_info (const void *compiled, int i, EXPR_SHARE_INFO * out)
{
  const EXPR_PRED *root = (const EXPR_PRED *) compiled;
  const struct expr_share *e;
  int step, k, n_kids;

  memset (out, 0, sizeof (*out));
  out->kid = -1;
  if (root == NULL || root->prog == NULL || i < 0 || i >= root->n_share)
    {
      return false;
    }
  e = &root->share[i];
  step = expr_prog_cell_publisher (root->prog, e->cell);
  if (step < 0)
    {
      return false;
    }
  out->regu = e->regu;
  out->slot = e->slot;
  out->cell = &root->prog->cells[e->cell];
  out->in_prologue = (step < root->prog->n_prologue + root->prog->n_exec_prologue);
  if (out->in_prologue)
    {
      return true;
    }
  /* the term whose compiled operand side holds the publishing step: that side runs on every row the term
   * evaluates, so the slot holds the row's value right after the term */
  if (expr_scan_pred_root_shape (compiled, &n_kids) < 0)
    {
      return true;
    }
  for (k = 0; k < n_kids; k++)
    {
      const EXPR_PRED *pred = expr_scan_pred_kid ((EXPR_PRED *) root, k);

      if (pred == NULL || pred->kind != EXPR_PRED_COMP_FETCH)
	{
	  continue;
	}
      if (pred->lhs_compiled && step >= pred->lhs_start && step < pred->lhs_start + pred->lhs_n)
	{
	  out->kid = k;
	  out->once = pred->lhs_once;
	  break;
	}
      if (pred->rhs_compiled && step >= pred->rhs_start && step < pred->rhs_start + pred->rhs_n)
	{
	  out->kid = k;
	  out->once = pred->rhs_once;
	  break;
	}
    }
  return true;
}

int
expr_scan_pred_max_level (const void *compiled)
{
  const EXPR_PRED *root = (const EXPR_PRED *) compiled;

  return (root != NULL && root->prog != NULL) ? root->prog->max_level : 0;
}

bool
expr_scan_pred_kid_raw_info (const void *compiled, int kid, const val_descr * vd, EXPR_RAW_LEAF_INFO * out)
{
  const EXPR_PRED *root = (const EXPR_PRED *) compiled;

  memset (out, 0, sizeof (*out));
  if (root == NULL)
    {
      return false;
    }
  return expr_scan_pred_node_raw_info (root, expr_scan_pred_kid ((EXPR_PRED *) root, kid), vd, out);
}

/* A compiled OR (an OR_N node, or a term left to the interpreter whose source is an OR) of disjuncts that are raw
 * leaves or AND chains of them */
int
expr_scan_pred_kid_or_leaves (const void *compiled, int kid, const val_descr * vd, EXPR_RAW_LEAF_INFO * out, int cap,
			      int *n_disj, int disj_cap)
{
  const EXPR_PRED *root = (const EXPR_PRED *) compiled;
  const EXPR_PRED *pred = (root != NULL) ? expr_scan_pred_kid ((EXPR_PRED *) root, kid) : NULL;
  int d, i, n = 0;

  if (pred == NULL)
    {
      return -1;
    }
  if (pred->kind == EXPR_PRED_INTERP)
    {
      return expr_pred_or_raw_leaves (pred->fetch_src, vd, out, cap, n_disj, disj_cap);
    }
  if (pred->kind != EXPR_PRED_OR_N || pred->n_kids < 2 || pred->n_kids > disj_cap)
    {
      return -1;
    }
  for (d = 0; d < pred->n_kids; d++)
    {
      const EXPR_PRED *dj = pred->kids[d];

      if (dj->kind == EXPR_PRED_AND_N)
	{
	  if (n + dj->n_kids > cap)
	    {
	      return -1;
	    }
	  for (i = 0; i < dj->n_kids; i++)
	    {
	      memset (&out[n], 0, sizeof (out[n]));
	      if (!expr_scan_pred_node_raw_info (root, dj->kids[i], vd, &out[n]))
		{
		  return -1;
		}
	      n++;
	    }
	  n_disj[d] = dj->n_kids;
	}
      else
	{
	  if (n + 1 > cap)
	    {
	      return -1;
	    }
	  memset (&out[n], 0, sizeof (out[n]));
	  if (!expr_scan_pred_node_raw_info (root, dj, vd, &out[n]))
	    {
	      return -1;
	    }
	  n++;
	  n_disj[d] = 1;
	}
    }
  return pred->n_kids;
}

#endif /* SERVER_MODE || SA_MODE */

/* The walkers below are built in every mode: a client that compiles a program at XASL generation asks the side-effect
 * question of a list's columns too (expr_regu_has_side_effect ()). */

/* The two questions a page batch asks of a filter term before it takes the term (expr_batch.c, eb_build_filter ()):
 * EXPR_RUNS_SIDE_EFFECT -- does a row's evaluation run a node with a side effect; EXPR_RUNS_QUERY -- does it run
 * another query.  The walkers below answer either one over the same nodes. */
typedef enum
{
  EXPR_RUNS_SIDE_EFFECT,
  EXPR_RUNS_QUERY,
  EXPR_RUNS_LINKED_QUERY
} EXPR_RUNS_KIND;

/* the question, and for EXPR_RUNS_QUERY the block whose scans evaluate the row (NULL: no block is known) */
typedef struct expr_runs_what EXPR_RUNS_WHAT;
struct expr_runs_what
{
  EXPR_RUNS_KIND kind;
  const XASL_NODE *block;
};

static bool expr_regu_runs (const REGU_VARIABLE * regu, const EXPR_RUNS_WHAT * what);
static bool expr_pred_runs (const PRED_EXPR * pr, const EXPR_RUNS_WHAT * what);

/* Does the block run the subquery before its scans open (qexec_execute_mainblock_internal ())? By what the subquery
 * is: an uncorrelated subquery of a node of the block's join or of its CONNECT BY node, which the compiler marked to
 * run through its regu variable (precomp_owner_regu). A row of the block only reads its value or list. For another
 * block that reads the same subquery (a derived table of this one, an input of its hash join) the answer stays no:
 * that block cannot tell which block runs it */
static bool
expr_block_runs_before_scans (const XASL_NODE * block, const XASL_NODE * subquery)
{
  const XASL_NODE *head, *node, *aptr;

  if (block == NULL || subquery->precomp_owner_regu == NULL)
    {
      return false;
    }
  for (head = block; head != NULL; head = (head == block ? block->connect_by_ptr : NULL))
    {
      for (node = head; node != NULL; node = node->scan_ptr)
	{
	  for (aptr = node->aptr_list; aptr != NULL; aptr = aptr->next)
	    {
	      if (aptr == subquery)
		{
		  return true;
		}
	    }
	}
    }
  return false;
}

static bool
expr_regu_list_runs (const REGU_VARIABLE_LIST list, const EXPR_RUNS_WHAT * what)
{
  REGU_VARIABLE_LIST op;

  for (op = list; op != NULL; op = op->next)
    {
      if (expr_regu_runs (&op->value, what))
	{
	  return true;
	}
    }
  return false;
}

/* an operator that reads the catalog or an index while a row is evaluated: develop turns the block's fixed scan
 * off for it (XASL_NO_FIXED_SCAN, pt_to_regu_variable ()) */
static bool
expr_arith_reads_storage (OPERATOR_TYPE opcode)
{
  return regu_opcode_may_wait (opcode);
}

/* an operator that takes a lock while a row is evaluated: INDEX_CARDINALITY locks the class it reads with SCH_S_LOCK
 * until the transaction ends and waits for it (catalog_get_cardinality_by_name ()); the estimates read the statistics
 * without a lock */
static bool
expr_arith_takes_lock (OPERATOR_TYPE opcode)
{
  return opcode == T_INDEX_CARDINALITY;
}

/* Does a row's evaluation of regu run, anywhere under its arithmetic, function and procedure-argument nodes:
 * EXPR_RUNS_SIDE_EFFECT -- a node with a side effect: a stored procedure call (TYPE_SP), or an operator
 * expr_arith_side_effect () names (a serial, INCR/DECR, a random number, a session variable).  A program that
 * computes some of a list's columns must not reorder such nodes against the others (expr_regu_has_side_effect ());
 * a page batch may evaluate a filter term on a row and then hand the row back to the row path, which evaluates it
 * again, so it must not take a term that runs such a node at all.
 * EXPR_RUNS_QUERY -- a node that runs another query: a regu with a linked XASL (a scalar subquery the fetch executes
 * before it reads the value), a list (TYPE_LIST_ID), a stored procedure call (TYPE_SP, which may run any query).
 * Such a node may open a scan whose ordered fix lets go of the page the batch holds and fixes it again, while the
 * chunk's rows still point into it.  So may the operators that read the catalog or an index while the row is
 * evaluated (expr_arith_reads_storage ()): develop turns the block's fixed scan off for them (XASL_NO_FIXED_SCAN),
 * which a filter iterator, holding its page on its own, would not see.
 * With the block whose scans evaluate the row, a linked subquery the block runs before those scans open is only
 * read (expr_block_runs_before_scans ()): by a worker of a parallel scan too, which is given the leader's result.
 * EXPR_RUNS_LINKED_QUERY -- the nodes of EXPR_RUNS_QUERY but the operators that read storage without a lock (and
 * CLASS_OF): a linked XASL, a list, a stored procedure call, and an operator that takes a lock
 * (expr_arith_takes_lock ()).  A batch over a copy of the page holds no page, but it evaluates the term on rows past
 * the row where the row path stops (LIMIT, ROWNUM, EXISTS); such a query fails on a row the row path never reaches and
 * is left failed (XASL_FAILURE), and such a lock is held to the end of the transaction, or waited for behind a schema
 * change, for a row the row path never reaches; an operator that reads storage without a lock is evaluated again by
 * the row path. */
static bool
expr_regu_runs (const REGU_VARIABLE * regu, const EXPR_RUNS_WHAT * what)
{
  if (regu == NULL)
    {
      return false;
    }
  if (regu->xasl != NULL && what->kind != EXPR_RUNS_SIDE_EFFECT
      && !expr_block_runs_before_scans (what->block, regu->xasl))
    {
      return true;
    }
  switch (regu->type)
    {
    case TYPE_SP:
      return true;
    case TYPE_LIST_ID:
      /* with a subquery: its list, which the block ran before its scans opened */
      return what->kind != EXPR_RUNS_SIDE_EFFECT && regu->xasl == NULL;
    case TYPE_INARITH:
    case TYPE_OUTARITH:
      {
	const ARITH_TYPE *arith = regu->value.arithptr;

	if (arith == NULL)
	  {
	    return false;
	  }
	return (what->kind == EXPR_RUNS_SIDE_EFFECT && expr_arith_side_effect (arith->opcode))
	  || (what->kind == EXPR_RUNS_QUERY && expr_arith_reads_storage (arith->opcode))
	  || (what->kind == EXPR_RUNS_LINKED_QUERY && expr_arith_takes_lock (arith->opcode))
	  || expr_regu_runs (arith->leftptr, what) || expr_regu_runs (arith->rightptr, what)
	  || expr_regu_runs (arith->thirdptr, what)
	  /* T_CASE, T_DECODE, T_IF, T_PREDICATE evaluate arith->pred through eval_pred () (fetch_op_case ()) */
	  || expr_pred_runs (arith->pred, what);
      }
    case TYPE_FUNC:
      return regu->value.funcp != NULL
	&& ((what->kind == EXPR_RUNS_QUERY && regu->value.funcp->ftype == F_CLASS_OF)
	    || expr_regu_list_runs (regu->value.funcp->operand, what));
    case TYPE_REGUVAL_LIST:
      {
	const REGU_VALUE_ITEM *item;

	if (regu->value.reguval_list == NULL)
	  {
	    return false;
	  }
	for (item = regu->value.reguval_list->regu_list; item != NULL; item = item->next)
	  {
	    if (expr_regu_runs (item->value, what))
	      {
		return true;
	      }
	  }
	return false;
      }
    case TYPE_REGU_VAR_LIST:
      return expr_regu_list_runs (regu->value.regu_var_list, what);
    default:
      /* a column, a literal, a host variable, a list slot: read, not computed */
      return false;
    }
}

/* the same question of a term eval_pred () evaluates verbatim: every operand of every term under it */
static bool
expr_pred_runs (const PRED_EXPR * pr, const EXPR_RUNS_WHAT * what)
{
  if (pr == NULL)
    {
      return false;
    }
  switch (pr->type)
    {
    case T_PRED:
      return expr_pred_runs (pr->pe.m_pred.lhs, what) || expr_pred_runs (pr->pe.m_pred.rhs, what);
    case T_NOT_TERM:
      return expr_pred_runs (pr->pe.m_not_term, what);
    case T_EVAL_TERM:
      switch (pr->pe.m_eval_term.et_type)
	{
	case T_COMP_EVAL_TERM:
	  return expr_regu_runs (pr->pe.m_eval_term.et.et_comp.lhs, what)
	    || expr_regu_runs (pr->pe.m_eval_term.et.et_comp.rhs, what);
	case T_ALSM_EVAL_TERM:
	  return expr_regu_runs (pr->pe.m_eval_term.et.et_alsm.elem, what)
	    || expr_regu_runs (pr->pe.m_eval_term.et.et_alsm.elemset, what);
	case T_LIKE_EVAL_TERM:
	  return expr_regu_runs (pr->pe.m_eval_term.et.et_like.src, what)
	    || expr_regu_runs (pr->pe.m_eval_term.et.et_like.pattern, what)
	    || expr_regu_runs (pr->pe.m_eval_term.et.et_like.esc_char, what);
	case T_RLIKE_EVAL_TERM:
	  return expr_regu_runs (pr->pe.m_eval_term.et.et_rlike.src, what)
	    || expr_regu_runs (pr->pe.m_eval_term.et.et_rlike.pattern, what)
	    || expr_regu_runs (pr->pe.m_eval_term.et.et_rlike.case_sensitive, what);
	default:
	  break;
	}
      [[fallthrough]];
    default:
      /* a term this file does not know: not one to evaluate twice, nor to run under the held page */
      return true;
    }
}

#if defined (SERVER_MODE) || defined (SA_MODE)
/* the same question of a node of the compiled filter: a fetched leaf's two operands (fetch_lhs/fetch_rhs are the
 * term's operands whether a side is compiled or fetched), an interpreted term's source, a connective's operands */
static bool
expr_scan_pred_node_runs (const EXPR_PRED * pred, const EXPR_RUNS_WHAT * what)
{
  int i;

  if (pred == NULL)
    {
      return false;
    }
  switch (pred->kind)
    {
    case EXPR_PRED_COMP_FETCH:
      return expr_regu_runs (pred->fetch_lhs, what) || expr_regu_runs (pred->fetch_rhs, what);
    case EXPR_PRED_INTERP:
    case EXPR_PRED_INTERP_COMP0:
      return expr_pred_runs ((const PRED_EXPR *) pred->fetch_src, what);
    case EXPR_PRED_AND:
    case EXPR_PRED_OR:
    case EXPR_PRED_NOT:
    case EXPR_PRED_AND_N:
    case EXPR_PRED_OR_N:
      if (expr_scan_pred_node_runs (pred->lhs, what) || expr_scan_pred_node_runs (pred->rhs, what))
	{
	  return true;
	}
      for (i = 0; i < pred->n_kids; i++)
	{
	  if (expr_scan_pred_node_runs (pred->kids[i], what))
	    {
	      return true;
	    }
	}
      return false;
    default:
      /* a leaf over compiled cells only (not a scan filter's shape): its operands are not reachable from here */
      return true;
    }
}

/* the same question of what a block evaluates for each joined row, with the last scan of its join on that row:
 * inst_num (), its output list and its aggregates' operands, and what group by skip evaluates between two rows. For
 * a CONNECT BY node: START WITH and its output list, which the block it reads evaluates for each of its rows */
static bool
expr_xasl_node_output_runs (const XASL_NODE * xasl, const EXPR_RUNS_WHAT * what)
{
  const AGGREGATE_TYPE *agg = NULL;

  if (expr_pred_runs (xasl->instnum_pred, what)
      || (xasl->outptr_list != NULL && expr_regu_list_runs (xasl->outptr_list->valptrp, what)))
    {
      return true;
    }
  if (xasl->type == CONNECTBY_PROC && expr_pred_runs (xasl->proc.connect_by.start_with_pred, what))
    {
      return true;
    }
  if (xasl->type == BUILDLIST_PROC)
    {
      agg = xasl->proc.buildlist.g_agg_list;
      if (expr_regu_list_runs (xasl->proc.buildlist.g_hk_scan_regu_list, what)
	  || expr_regu_list_runs (xasl->proc.buildlist.g_scan_regu_list, what)
	  || expr_regu_list_runs (xasl->proc.buildlist.a_scan_regu_list, what))
	{
	  return true;
	}
      /* group by skip ends a group between two rows of the scan: what it evaluates then, a scan joined to the block
       * still holding its page */
      if (xasl->spec_list != NULL && xasl->spec_list->indexptr != NULL && xasl->spec_list->indexptr->groupby_skip
	  && (expr_pred_runs (xasl->proc.buildlist.g_having_pred, what)
	      || expr_pred_runs (xasl->proc.buildlist.g_grbynum_pred, what)
	      || (xasl->proc.buildlist.g_outptr_list != NULL
		  && expr_regu_list_runs (xasl->proc.buildlist.g_outptr_list->valptrp, what))))
	{
	  return true;
	}
    }
  else if (xasl->type == BUILDVALUE_PROC)
    {
      agg = xasl->proc.buildvalue.agg_list;
    }
  for (; agg != NULL; agg = agg->next)
    {
      if (expr_regu_list_runs (agg->operands, what)
	  || ((agg->function == PT_PERCENTILE_CONT || agg->function == PT_PERCENTILE_DISC)
	      && expr_regu_runs (agg->info.percentile.percentile_reguvar, what)))
	{
	  return true;
	}
    }
  return false;
}

/* the same question of everything an XASL node evaluates for a row while its scan may hold a page: the filters and
 * key values of its specs, its join and block predicates, and what it puts out (expr_xasl_node_output_runs ()). The
 * subqueries the node owns (aptr, dptr), its fetches and the scans joined to it are not expressions: the caller
 * reads those lists */
static bool
expr_xasl_node_runs (const XASL_NODE * xasl, const EXPR_RUNS_WHAT * what)
{
  const ACCESS_SPEC_TYPE *spec;
  int i, pass;

  if (expr_pred_runs (xasl->during_join_pred, what) || expr_pred_runs (xasl->after_join_pred, what)
      || expr_pred_runs (xasl->if_pred, what))
    {
      return true;
    }
  for (pass = 0; pass < 2; pass++)
    {
      for (spec = (pass == 0) ? xasl->spec_list : xasl->merge_spec; spec != NULL; spec = spec->next)
	{
	  if (expr_pred_runs (spec->where_key, what) || expr_pred_runs (spec->where_pred, what)
	      || expr_pred_runs (spec->where_range, what))
	    {
	      return true;
	    }
	  /* what the scan's open evaluates for a row of the node before it: a set, JSON document, or hash probe key */
	  if ((spec->type == TARGET_SET && expr_regu_runs (spec->s.set_node.set_ptr, what))
	      || (spec->type == TARGET_JSON_TABLE && expr_regu_runs (spec->s.json_table_node.m_json_reguvar, what))
	      || (spec->type == TARGET_HASH_PROBE
		  && expr_regu_list_runs (spec->s.hash_probe_node.probe_key_list, what)))
	    {
	      return true;
	    }
	  if (spec->indexptr == NULL)
	    {
	      continue;
	    }
	  if (expr_regu_runs (spec->indexptr->key_info.key_limit_l, what)
	      || expr_regu_runs (spec->indexptr->key_info.key_limit_u, what))
	    {
	      return true;
	    }
	  for (i = 0; i < spec->indexptr->key_info.key_cnt; i++)
	    {
	      if (expr_regu_runs (spec->indexptr->key_info.key_ranges[i].key1, what)
		  || expr_regu_runs (spec->indexptr->key_info.key_ranges[i].key2, what))
		{
		  return true;
		}
	    }
	}
    }
  return expr_xasl_node_output_runs (xasl, what);
}

/* a row of the node, a node of block's join, may start another statement or wait for what the node does not hold:
 * its scan keeps no page between rows (xasl_node.runs_query_per_row, set when the block is unpacked). A subquery
 * the block runs before its scans open is not one a row starts */
bool
expr_xasl_node_runs_query (const XASL_NODE * xasl, const XASL_NODE * block)
{
  const EXPR_RUNS_WHAT what = { EXPR_RUNS_QUERY, block };

  return expr_xasl_node_runs (xasl, &what);
}

/* the same of what the block puts out for each joined row only: a scan after the block's own keeps its page through
 * that, but not through the filters, subqueries and fetches of the nodes before it */
bool
expr_xasl_node_output_runs_query (const XASL_NODE * xasl, const XASL_NODE * block)
{
  const EXPR_RUNS_WHAT what = { EXPR_RUNS_QUERY, block };

  return expr_xasl_node_output_runs (xasl, &what);
}

bool
expr_scan_pred_kid_has_side_effect (const void *compiled, int kid)
{
  const EXPR_PRED *root = (const EXPR_PRED *) compiled;
  const EXPR_PRED *pred = (root != NULL) ? expr_scan_pred_kid ((EXPR_PRED *) root, kid) : NULL;

  const EXPR_RUNS_WHAT what = { EXPR_RUNS_SIDE_EFFECT, NULL };

  return pred != NULL && expr_scan_pred_node_runs (pred, &what);
}

bool
expr_scan_pred_kid_runs_query (const void *compiled, int kid)
{
  const EXPR_PRED *root = (const EXPR_PRED *) compiled;
  const EXPR_PRED *pred = (root != NULL) ? expr_scan_pred_kid ((EXPR_PRED *) root, kid) : NULL;

  const EXPR_RUNS_WHAT what = { EXPR_RUNS_QUERY, NULL };

  return pred != NULL && expr_scan_pred_node_runs (pred, &what);
}

bool
expr_scan_pred_kid_runs_linked_query (const void *compiled, int kid)
{
  const EXPR_PRED *root = (const EXPR_PRED *) compiled;
  const EXPR_PRED *pred = (root != NULL) ? expr_scan_pred_kid ((EXPR_PRED *) root, kid) : NULL;

  const EXPR_RUNS_WHAT what = { EXPR_RUNS_LINKED_QUERY, NULL };

  return pred != NULL && expr_scan_pred_node_runs (pred, &what);
}

/* CBRD-28249, CBRD-29195: a side of a comparison that computes one value for the execution (expr_scan_region_once ()) as
 * the constant of a raw leaf: its cell, and the steps the batch computes before the rows
 * (expr_scan_pred_compute_steps ()).  false when the side is not one, or when it runs an operator that a page batch
 * runs on no row the row path does not reach (EXPR_RUNS_QUERY: INDEX_CARDINALITY keeps a lock on the class it reads to
 * the end of the transaction): the term is then one the filter build judges by the same rule (eb_build_filter ()). */
static bool
expr_scan_side_once_info (const EXPR_PRED * root, const EXPR_PRED * pred, bool is_rhs, EXPR_RAW_LEAF_INFO * out)
{
  const EXPR_RUNS_WHAT what = { EXPR_RUNS_QUERY, NULL };

  if (root->prog == NULL || !(is_rhs ? pred->rhs_once : pred->lhs_once)
      || expr_regu_runs (is_rhs ? pred->fetch_rhs : pred->fetch_lhs, &what))
    {
      return false;
    }
  out->k_cell = is_rhs ? pred->arg2p : pred->arg1p;
  out->k_cell_start = is_rhs ? pred->rhs_start : pred->lhs_start;
  out->k_cell_end = out->k_cell_start + (is_rhs ? pred->rhs_n : pred->lhs_n);
  return true;
}

/* CBRD-28249: a string column of the scan compared with a value a generic step computes once per execution, the
 * comparison generic (the decided comparison of two strings -- expr_pred_generic_cmp ()): a string leaf whose
 * constant is that step's slot.  The batch computes the step before the rows and checks that the value reads as the
 * column does, its codeset and its collation (eb_load_leaf_constants ()).  A side of any other shape, a CAST above all,
 * stays a term the batch evaluates per row: the equality of a string leaf compares the bytes of well-formed strings
 * (eb_str_eq_kind ()), and a stored string that is not well-formed UTF-8 can equal other bytes by its collation. */
static bool
expr_scan_pred_string_once_info (const EXPR_PRED * root, const EXPR_PRED * pred, EXPR_RAW_LEAF_INFO * out)
{
  const REGU_VARIABLE *col;
  EXPR_RAW_LEAF_INFO once;
  bool col_is_lhs;

  switch (pred->rel_op)
    {
    case R_EQ:
    case R_NE:
    case R_LT:
    case R_LE:
    case R_GT:
    case R_GE:
      break;
    default:
      return false;
    }
  if (pred->fetch_lhs->type == TYPE_ATTR_ID && !pred->lhs_compiled)
    {
      col = pred->fetch_lhs;
      col_is_lhs = true;
    }
  else if (pred->fetch_rhs->type == TYPE_ATTR_ID && !pred->rhs_compiled && !pred->rhs_pinned)
    {
      col = pred->fetch_rhs;
      col_is_lhs = false;
    }
  else
    {
      return false;
    }
  if (col->domain == NULL
      || (TP_DOMAIN_TYPE (col->domain) != DB_TYPE_VARCHAR && TP_DOMAIN_TYPE (col->domain) != DB_TYPE_CHAR))
    {
      return false;
    }
  memset (&once, 0, sizeof (once));
  if (!expr_scan_side_once_info (root, pred, col_is_lhs, &once) || once.k_cell_end - once.k_cell_start != 1
      || root->prog->steps[once.k_cell_start].kernel_id != EXPR_KID_generic)
    {
      return false;
    }
  *out = once;
  out->col_regu = col;
  out->col_is_lhs = col_is_lhs;
  out->fast_type = TP_DOMAIN_TYPE (col->domain);
  out->rel_op = pred->rel_op;
  return true;
}

/* a node of the compiled filter as a raw leaf */
static bool
expr_scan_pred_node_raw_info (const EXPR_PRED * root, const EXPR_PRED * pred, const val_descr * vd,
			      EXPR_RAW_LEAF_INFO * out)
{
  const REGU_VARIABLE *col, *k;
  bool col_is_lhs, numeric = false;

  if (pred != NULL && (pred->kind == EXPR_PRED_INTERP_COMP0 || pred->kind == EXPR_PRED_INTERP))
    {
      /* a term the compiler left to the interpreter: as the terms of an interpreted filter */
      return expr_pred_term_raw_info ((const PRED_EXPR *) pred->fetch_src, vd, out);
    }
  if (pred == NULL || pred->kind != EXPR_PRED_COMP_FETCH)
    {
      return false;
    }
  if (pred->fast_type == DB_TYPE_UNKNOWN)
    {
      /* the generic comparison: of its types only NUMERIC has an exact typed form here (both
       * sides were resolved to NUMERIC; the constant's scale may differ from the column's) */
      const REGU_VARIABLE *c = (pred->fetch_lhs->type == TYPE_ATTR_ID) ? pred->fetch_lhs : pred->fetch_rhs;

      if (c->type != TYPE_ATTR_ID || c->domain == NULL || TP_DOMAIN_TYPE (c->domain) != DB_TYPE_NUMERIC)
	{
	  /* another type compared generically (a CHAR column inside an OR the optimizer made of an IN list): the
	   * original term, read as an interpreted filter's term -- unless the constant is a value the row loop computes
	   * once per execution (CBRD-28249) */
	  if (expr_scan_pred_string_once_info (root, pred, out))
	    {
	      return true;
	    }
	  memset (out, 0, sizeof (*out));
	  return pred->fetch_src != NULL && expr_pred_term_raw_info ((const PRED_EXPR *) pred->fetch_src, vd, out);
	}
      numeric = true;
    }
  /* two columns of the scan of one type ("l_commitdate < l_receiptdate"): a fixed-size type the fast kernel
   * compares as it is */
  if (!numeric && pred->fetch_lhs->type == TYPE_ATTR_ID
      && pred->fetch_rhs->type == TYPE_ATTR_ID && !pred->lhs_compiled && !pred->rhs_compiled && !pred->rhs_pinned
      && pred->fetch_lhs->domain != NULL && pred->fetch_rhs->domain != NULL
      && TP_DOMAIN_TYPE (pred->fetch_lhs->domain) == pred->fast_type
      && TP_DOMAIN_TYPE (pred->fetch_rhs->domain) == pred->fast_type
      && (pred->fast_type == DB_TYPE_INTEGER || pred->fast_type == DB_TYPE_BIGINT || pred->fast_type == DB_TYPE_DATE
	  || pred->fast_type == DB_TYPE_DOUBLE))
    {
      out->col_regu = pred->fetch_lhs;
      out->col2_regu = pred->fetch_rhs;
      out->col_is_lhs = true;
      out->fast_type = pred->fast_type;
      out->rel_op = pred->rel_op;
      return true;
    }
  /* The sides a page can take: a column (TYPE_ATTR_ID) against a value fixed for the execution
   * -- an inline literal (TYPE_DBVAL), a literal the leaf pinned, a prologue-computed constant,
   * or an auto-parameterized literal / host variable (TYPE_POS_VALUE: of the type the plan was
   * compiled for, one value within one execution, which the page reads once).  A TYPE_CONSTANT
   * or TYPE_POSITION side is refilled per row by someone else and stays with the row path. */
  if (pred->fetch_lhs->type == TYPE_ATTR_ID && !pred->lhs_compiled)
    {
      col = pred->fetch_lhs;
      k = pred->fetch_rhs;
      col_is_lhs = true;
    }
  else if (pred->fetch_rhs->type == TYPE_ATTR_ID && !pred->rhs_compiled && !pred->rhs_pinned)
    {
      col = pred->fetch_rhs;
      k = pred->fetch_lhs;
      col_is_lhs = false;
    }
  else
    {
      return false;
    }
  out->col_regu = col;
  out->col_is_lhs = col_is_lhs;
  out->fast_type = numeric ? DB_TYPE_NUMERIC : pred->fast_type;
  out->rel_op = pred->rel_op;
  if (!col_is_lhs && pred->lhs_compiled)
    {
      /* a constant the program computes: only when it does so before the rows */
      if (pred->lhs_n > 0 && root->prog != NULL
	  && pred->lhs_start + pred->lhs_n <= root->prog->n_prologue + root->prog->n_exec_prologue)
	{
	  out->k_cell = pred->arg1p;
	  return true;
	}
      /* or once per execution on the first row that reaches it: the batch computes it first */
      return expr_scan_side_once_info (root, pred, false, out);
    }
  if (col_is_lhs && pred->rhs_compiled)
    {
      if (pred->rhs_n > 0 && root->prog != NULL
	  && pred->rhs_start + pred->rhs_n <= root->prog->n_prologue + root->prog->n_exec_prologue)
	{
	  out->k_cell = pred->arg2p;
	  return true;
	}
      /* or once per execution on the first row that reaches it: the batch computes it first */
      return expr_scan_side_once_info (root, pred, true, out);
    }
  if (col_is_lhs && pred->rhs_pinned)
    {
      out->k_value = &pred->pinned_rhs;
      return true;
    }
  if (k->type == TYPE_DBVAL)
    {
      out->k_value = &k->value.dbval;
      return !DB_IS_NULL (out->k_value) && DB_VALUE_DOMAIN_TYPE (out->k_value) == out->fast_type;
    }
  if (k->type == TYPE_POS_VALUE)
    {
      out->k_value = expr_raw_pos_value (k, vd);
      return out->k_value != NULL;
    }
  if (k->type == TYPE_CONSTANT && k->xasl != NULL && k->xasl->precomp_owner_regu != NULL
      && k->xasl->status == XASL_SUCCESS && k->value.dbvalptr != NULL)
    {
      /* CBRD-28429: an uncorrelated scalar subquery, run once before the scan opened
       * (qexec_execute_mainblock_internal () precomputes the aptr_list subqueries that own precomp_owner_regu): one
       * value for the scan, which the row path reads as it is (fetch_peek_dbval () does not run the subquery again).
       * The page reads it through the pointer, as a host variable's.  Checked here as a literal is; a later open's
       * value (a block run again) is checked when it is loaded (eb_load_leaf_constants ()) */
      out->k_value = k->value.dbvalptr;
      return !DB_IS_NULL (out->k_value) && DB_VALUE_DOMAIN_TYPE (out->k_value) == out->fast_type;
    }
  if (k->type == TYPE_CONSTANT && k->xasl == NULL && k->value.dbvalptr != NULL && k->conv == NULL
      && !REGU_VARIABLE_IS_FLAGED (k, REGU_VARIABLE_APPLY_COLLATION) && k->domain != NULL
      && TP_DOMAIN_TYPE (k->domain) == out->fast_type)
    {
      out->k_value = k->value.dbvalptr;
      out->k_is_outer_const = true;
      return true;
    }
  return false;
}

/* the value a TYPE_POS_VALUE operand reads in this execution, as fetch_peek_dbval () reads it: the bound value at its
 * position (a rule cast's converted value has a position of its own) */
static const DB_VALUE *
expr_raw_pos_value (const REGU_VARIABLE * k, const val_descr * vd)
{
  if (vd == NULL || k->value.val_pos < 0 || k->value.val_pos >= vd->dbval_cnt)
    {
      return NULL;
    }
  return &vd->dbval_ptr[k->value.val_pos];
}

/* the types a NUMERIC leaf's constant may be of */
static bool
expr_numeric_cmp_type_ok (DB_TYPE type)
{
  return type == DB_TYPE_SHORT || type == DB_TYPE_INTEGER || type == DB_TYPE_BIGINT || type == DB_TYPE_NUMERIC;
}

/* the types a string leaf's constant may be of */
static bool
expr_string_const_type_ok (DB_TYPE type)
{
  return type == DB_TYPE_VARCHAR || type == DB_TYPE_CHAR;
}

/* the same for a term of an interpreted filter (a PRED_EXPR the compiler left alone), such as one left to
 * eval_pred_comp0 () because its sides differ in type: a NUMERIC column against an integer constant ("l_quantity <
 * 24", the literal auto-parameterized).  eval_value_rel_cmp () coerces the constant to NUMERIC and compares exactly,
 * which a typed loop reproduces.  Only the constants that coercion takes without loss are offered
 * (expr_numeric_cmp_const_ok ()); the batch reads the value once a scan starts (eb_load_leaf_constants ()), a
 * host variable's being one value of the plan's type for the execution. */
static bool
expr_pred_term_numeric_info (const PRED_EXPR * pr, const val_descr * vd, EXPR_RAW_LEAF_INFO * out)
{
  const COMP_EVAL_TERM *et;
  const REGU_VARIABLE *col, *k;
  const DB_VALUE *kv = NULL;
  bool col_is_lhs;

  if (pr == NULL || pr->type != T_EVAL_TERM || pr->pe.m_eval_term.et_type != T_COMP_EVAL_TERM)
    {
      return false;
    }
  et = &pr->pe.m_eval_term.et.et_comp;
  switch (et->rel_op)
    {
    case R_EQ:
    case R_NE:
    case R_LT:
    case R_LE:
    case R_GT:
    case R_GE:
      break;
    default:
      return false;
    }
  if (et->lhs == NULL || et->rhs == NULL)
    {
      return false;
    }
  if (et->lhs->type == TYPE_ATTR_ID)
    {
      col = et->lhs;
      k = et->rhs;
      col_is_lhs = true;
    }
  else if (et->rhs->type == TYPE_ATTR_ID)
    {
      col = et->rhs;
      k = et->lhs;
      col_is_lhs = false;
    }
  else
    {
      return false;
    }
  if (col->domain == NULL || TP_DOMAIN_TYPE (col->domain) != DB_TYPE_NUMERIC)
    {
      return false;
    }
  bool is_outer_const = false;
  if (k->type == TYPE_DBVAL)
    {
      kv = &k->value.dbval;
    }
  else if (k->type == TYPE_POS_VALUE)
    {
      kv = expr_raw_pos_value (k, vd);
    }
  else if (k->type == TYPE_CONSTANT && k->xasl == NULL && k->value.dbvalptr != NULL && k->conv == NULL
	   && !REGU_VARIABLE_IS_FLAGED (k, REGU_VARIABLE_APPLY_COLLATION) && k->domain != NULL)
    {
      kv = k->value.dbvalptr;
      is_outer_const = true;
    }
  /* a NULL host variable or correlated outer value makes the comparison UNKNOWN for every row of the pass
   * (k_null, eb_load_leaf_constants ()): the leaf is its domain's (CBRD-27583) */
  if (kv == NULL || (DB_IS_NULL (kv) && ((k->type != TYPE_POS_VALUE && !is_outer_const) || k->domain == NULL))
      || (is_outer_const
	  ? !expr_numeric_cmp_type_ok (TP_DOMAIN_TYPE (k->domain))
	  : (DB_IS_NULL (kv) ? !expr_numeric_cmp_type_ok (TP_DOMAIN_TYPE (k->domain)) :
	     !expr_numeric_cmp_const_ok (kv))))
    {
      return false;
    }
  out->col_regu = col;
  out->col_is_lhs = col_is_lhs;
  out->fast_type = DB_TYPE_NUMERIC;
  out->rel_op = et->rel_op;
  out->k_value = kv;
  out->k_is_outer_const = is_outer_const;
  return true;
}

const DB_VALUE *
expr_raw_const_value (const REGU_VARIABLE * k, const val_descr * vd)
{
  if (k == NULL)
    {
      return NULL;
    }
  if (k->type == TYPE_DBVAL)
    {
      return &k->value.dbval;
    }
  if (k->type == TYPE_POS_VALUE)
    {
      return expr_raw_pos_value (k, vd);
    }
  return NULL;
}

/* "column IN (c1, c2, ...)" over an integer or string column of the scan, the list a set of literals and host
 * variables (fixed for the execution) */
static bool
expr_pred_term_in_info (const PRED_EXPR * pr, const val_descr * vd, EXPR_RAW_LEAF_INFO * out)
{
  const ALSM_EVAL_TERM *al;
  const REGU_VARIABLE *set, *col;
  REGU_VARIABLE_LIST op;
  DB_TYPE ct;

  if (pr == NULL || pr->type != T_EVAL_TERM || pr->pe.m_eval_term.et_type != T_ALSM_EVAL_TERM)
    {
      return false;
    }
  al = &pr->pe.m_eval_term.et.et_alsm;
  if (al->eq_flag != F_SOME || al->rel_op != R_EQ || al->elem == NULL || al->elemset == NULL
      || (al->elemset->type == TYPE_FUNC ? al->elemset->value.funcp == NULL
	  : (al->elemset->type != TYPE_DBVAL || !TP_IS_SET_TYPE (DB_VALUE_TYPE (&al->elemset->value.dbval))
	     || DB_IS_NULL (&al->elemset->value.dbval))))
    {
      return false;
    }
  if (al->elem->type == TYPE_INARITH && al->elem->value.arithptr != NULL
      && al->elem->value.arithptr->opcode == T_SUBSTRING)
    {
      /* SUBSTRING (string column, start, length) with the two fixed for the execution: the batch takes the
       * characters from the record's bytes (qstr_substring ()); the result is a VARCHAR of the column's collation */
      const ARITH_TYPE *a = al->elem->value.arithptr;

      if (a->leftptr == NULL || a->leftptr->type != TYPE_ATTR_ID || a->leftptr->domain == NULL
	  || (TP_DOMAIN_TYPE (a->leftptr->domain) != DB_TYPE_VARCHAR
	      && TP_DOMAIN_TYPE (a->leftptr->domain) != DB_TYPE_CHAR) || a->thirdptr == NULL
	  || (out->sub_start = expr_raw_const_value (a->rightptr, vd)) == NULL
	  || (out->sub_len = expr_raw_const_value (a->thirdptr, vd)) == NULL
	  || (!DB_IS_NULL (out->sub_start) && DB_VALUE_DOMAIN_TYPE (out->sub_start) != DB_TYPE_INTEGER)
	  || (!DB_IS_NULL (out->sub_len) && DB_VALUE_DOMAIN_TYPE (out->sub_len) != DB_TYPE_INTEGER))
	{
	  /* the start and the length are the function's INTEGERs, which the batch reads (eb_load_in_list ()) */
	  return false;
	}
      /* SUBSTR and SUBSTRING share the opcode; db_string_substring () tells them apart by misc_operand */
      out->sub_substr = (a->misc_operand == SUBSTR);
      col = a->leftptr;
      ct = DB_TYPE_VARCHAR;
    }
  else if (al->elem->type == TYPE_ATTR_ID && al->elem->domain != NULL)
    {
      col = al->elem;
      ct = TP_DOMAIN_TYPE (al->elem->domain);
    }
  else
    {
      return false;
    }
  set = al->elemset;
  if (set->type == TYPE_DBVAL)
    {
      /* a set literal ("in set{...}"): its elements are read where it is (expr_batch.c) */
    }
  else if (set->value.funcp->ftype != F_SET && set->value.funcp->ftype != F_SEQUENCE
	   && set->value.funcp->ftype != F_MULTISET)
    {
      return false;
    }
  for (op = (set->type == TYPE_FUNC) ? set->value.funcp->operand : NULL; op != NULL; op = op->next)
    {
      if (expr_raw_const_value (&op->value, vd) == NULL)
	{
	  return false;
	}
    }
  if (ct != DB_TYPE_INTEGER && ct != DB_TYPE_SHORT && ct != DB_TYPE_BIGINT && ct != DB_TYPE_DATE
      && ct != DB_TYPE_VARCHAR && ct != DB_TYPE_CHAR)
    {
      return false;
    }
  out->col_regu = col;
  out->col_is_lhs = true;
  out->fast_type = ct;
  out->rel_op = R_EQ;
  out->k_set = set;
  return true;
}

/* A term on a VARCHAR or CHAR column of the scan against a string constant: "col = 'x'", "col <> 'x'", "col < 'x'"
 * and the other orders (CBRD-28249), "col [NOT] LIKE 'pattern'" without an ESCAPE (a page batch compares the record's
 * bytes with the collation's own function, and matches a pattern with qstr_like_match () under the column's
 * collation, '%' and '_' as the row path takes them; without an ESCAPE a backslash is a literal) */
static bool
expr_pred_term_string_info (const PRED_EXPR * pr, const val_descr * vd, EXPR_RAW_LEAF_INFO * out)
{
  const REGU_VARIABLE *col, *k;
  const DB_VALUE *kv = NULL;
  bool negate = false, like = false, col_is_lhs = true;
  int rel_op = R_EQ;

  if (pr != NULL && pr->type == T_NOT_TERM)
    {
      negate = true;
      pr = pr->pe.m_not_term;
    }
  if (pr == NULL || pr->type != T_EVAL_TERM)
    {
      return false;
    }
  if (pr->pe.m_eval_term.et_type == T_LIKE_EVAL_TERM)
    {
      const LIKE_EVAL_TERM *lk = &pr->pe.m_eval_term.et.et_like;

      if (lk->esc_char != NULL || lk->src == NULL || lk->pattern == NULL || lk->src->type != TYPE_ATTR_ID)
	{
	  return false;
	}
      col = lk->src;
      k = lk->pattern;
      like = true;
    }
  else if (!negate && pr->pe.m_eval_term.et_type == T_COMP_EVAL_TERM)
    {
      const COMP_EVAL_TERM *et = &pr->pe.m_eval_term.et.et_comp;

      switch (et->rel_op)
	{
	case R_EQ:
	case R_NE:
	case R_LT:
	case R_LE:
	case R_GT:
	case R_GE:
	  break;
	default:
	  return false;
	}
      if (et->lhs == NULL || et->rhs == NULL)
	{
	  return false;
	}
      if (et->lhs->type == TYPE_ATTR_ID)
	{
	  col = et->lhs;
	  k = et->rhs;
	}
      else if (et->rhs->type == TYPE_ATTR_ID)
	{
	  col = et->rhs;
	  k = et->lhs;
	  col_is_lhs = false;
	}
      else
	{
	  return false;
	}
      rel_op = et->rel_op;
    }
  else
    {
      return false;
    }
  if (col->domain == NULL
      || (TP_DOMAIN_TYPE (col->domain) != DB_TYPE_VARCHAR && TP_DOMAIN_TYPE (col->domain) != DB_TYPE_CHAR))
    {
      return false;
    }
  bool is_outer_const = false;
  if (k->type == TYPE_DBVAL)
    {
      kv = &k->value.dbval;
    }
  else if (k->type == TYPE_POS_VALUE)
    {
      kv = expr_raw_pos_value (k, vd);
    }
  else if (k->type == TYPE_CONSTANT && k->xasl == NULL && k->value.dbvalptr != NULL && k->conv == NULL
	   && !REGU_VARIABLE_IS_FLAGED (k, REGU_VARIABLE_APPLY_COLLATION) && k->domain != NULL)
    {
      kv = k->value.dbvalptr;
      is_outer_const = true;
    }
  /* the constant's type is its compiled one: a host variable's or outer column's domain (CBRD-27583).  A NULL value
   * makes the comparison UNKNOWN for every row of the pass (k_null, eb_load_leaf_constants ()), so it is a leaf too */
  if (kv == NULL || (DB_IS_NULL (kv) && ((k->type != TYPE_POS_VALUE && !is_outer_const) || k->domain == NULL))
      || !expr_string_const_type_ok ((is_outer_const || DB_IS_NULL (kv)) ? TP_DOMAIN_TYPE (k->domain)
				     : DB_VALUE_DOMAIN_TYPE (kv)))
    {
      return false;
    }
  out->col_regu = col;
  out->col_is_lhs = col_is_lhs;	/* rel_op as written: the batch turns it for a column on the right */
  out->fast_type = TP_DOMAIN_TYPE (col->domain);
  out->rel_op = rel_op;
  out->k_value = kv;
  out->k_is_outer_const = is_outer_const;
  out->like = like;
  out->negate = negate;
  return true;
}

/*
 * expr_pred_raw_leaves () - an interpreted data filter as raw leaves
 *   return: the terms of its AND chain (left to right, the order eval_pred () visits them), or -1 when a term
 *	     is neither a raw leaf nor an OR term, or the chain is longer than cap
 *
 * A filter the compiler left interpreted (a NUMERIC column against an integer constant that eval_pred_comp0 ()
 * coerces per row, a string comparison, an IN list) still has terms a page batch runs as raw leaves: each term
 * as expr_pred_term_raw_info () reads it, an OR term by its disjuncts (expr_pred_or_raw_leaves ()).
 */
int
expr_pred_raw_leaves (const void *pred_expr, const val_descr * vd, EXPR_RAW_LEAF_INFO * out, int cap)
{
  const PRED_EXPR *terms[64];
  int n, i;

  if (pred_expr == NULL)
    {
      return -1;
    }
  n = expr_scan_pred_chain_collect ((const PRED_EXPR *) pred_expr, B_AND, terms, 0, (int) DIM (terms));
  if (n <= 0 || n > cap)
    {
      return -1;
    }
  for (i = 0; i < n; i++)
    {
      if (!expr_pred_term_raw_info (terms[i], vd, &out[i]))
	{
	  memset (&out[i], 0, sizeof (out[i]));
	  if (terms[i]->type != T_PRED || terms[i]->pe.m_pred.bool_op != B_OR)
	    {
	      return -1;
	    }
	  /* an OR term: the batch reads its disjuncts (expr_pred_or_raw_leaves ()) */
	  out[i].or_src = terms[i];
	}
    }
  return n;
}

/* a term of an interpreted filter as a raw leaf: a NUMERIC comparison, a string one, or an IN list */
static bool
expr_pred_term_raw_info (const PRED_EXPR * pr, const val_descr * vd, EXPR_RAW_LEAF_INFO * out)
{
  memset (out, 0, sizeof (*out));
  if (pr == NULL)
    {
      return false;
    }
  if (expr_pred_term_numeric_info (pr, vd, out))
    {
      return true;
    }
  memset (out, 0, sizeof (*out));
  if (expr_pred_term_string_info (pr, vd, out))
    {
      return true;
    }
  memset (out, 0, sizeof (*out));
  if (expr_pred_term_in_info (pr, vd, out))
    {
      return true;
    }
  memset (out, 0, sizeof (*out));
  return false;
}

int
expr_pred_or_raw_leaves (const void *or_src, const val_descr * vd, EXPR_RAW_LEAF_INFO * out, int cap, int *n_disj,
			 int disj_cap)
{
  const PRED_EXPR *disj[PRED_OR_RAW_MAX_DISJUNCTS];
  const PRED_EXPR *terms[PRED_OR_RAW_MAX_LEAVES];
  int nd, d, i, nt, n = 0;

  if (or_src == NULL || ((const PRED_EXPR *) or_src)->type != T_PRED
      || ((const PRED_EXPR *) or_src)->pe.m_pred.bool_op != B_OR)
    {
      return -1;
    }
  nd = expr_scan_pred_chain_collect ((const PRED_EXPR *) or_src, B_OR, disj, 0, MIN ((int) DIM (disj), disj_cap));
  if (nd < 2)
    {
      return -1;
    }
  for (d = 0; d < nd; d++)
    {
      nt = expr_scan_pred_chain_collect (disj[d], B_AND, terms, 0, (int) DIM (terms));
      if (nt <= 0 || n + nt > cap)
	{
	  return -1;
	}
      for (i = 0; i < nt; i++)
	{
	  if (!expr_pred_term_raw_info (terms[i], vd, &out[n + i]))
	    {
	      return -1;
	    }
	}
      n += nt;
      n_disj[d] = nt;
    }
  return nd;
}

/* "integer column = integer constant" of an interpreted filter (a column of an exact integer type or DATE, a literal
 * or host variable of a type that compares with it exactly), as a disjunct of an equality list
 * (expr_pred_eq_list ()): by itself such a term is compiled, so expr_pred_term_raw_info () does not read it */
static bool
expr_pred_term_int_eq_info (const PRED_EXPR * pr, const val_descr * vd, EXPR_RAW_LEAF_INFO * out)
{
  const COMP_EVAL_TERM *et;
  const REGU_VARIABLE *col, *k;
  const DB_VALUE *kv;
  DB_TYPE col_type, k_type;

  memset (out, 0, sizeof (*out));
  if (pr == NULL || pr->type != T_EVAL_TERM || pr->pe.m_eval_term.et_type != T_COMP_EVAL_TERM)
    {
      return false;
    }
  et = &pr->pe.m_eval_term.et.et_comp;
  if (et->rel_op != R_EQ || et->lhs == NULL || et->rhs == NULL)
    {
      return false;
    }
  if (et->lhs->type == TYPE_ATTR_ID)
    {
      col = et->lhs;
      k = et->rhs;
    }
  else if (et->rhs->type == TYPE_ATTR_ID)
    {
      col = et->rhs;
      k = et->lhs;
    }
  else
    {
      return false;
    }
  if (col->domain == NULL || col->conv != NULL || k->conv != NULL)
    {
      return false;
    }
  kv = expr_raw_const_value (k, vd);
  if (kv == NULL || DB_IS_NULL (kv))
    {
      return false;
    }
  col_type = TP_DOMAIN_TYPE (col->domain);
  k_type = DB_VALUE_DOMAIN_TYPE (kv);
  switch (col_type)
    {
    case DB_TYPE_SHORT:
    case DB_TYPE_INTEGER:
    case DB_TYPE_BIGINT:
      if (k_type != DB_TYPE_SHORT && k_type != DB_TYPE_INTEGER && k_type != DB_TYPE_BIGINT)
	{
	  return false;
	}
      break;
    case DB_TYPE_DATE:
      if (k_type != DB_TYPE_DATE)
	{
	  return false;
	}
      break;
    default:
      return false;
    }
  out->col_regu = col;
  out->col_is_lhs = (col == et->lhs);
  out->fast_type = col_type;
  out->rel_op = R_EQ;
  out->k_value = kv;
  return true;
}

/* a raw leaf that is "column = constant" and nothing more: a value fixed for the execution (not one a prologue
 * computes, not an outer column reloaded when the scan is opened again), no LIKE, no NOT, no list */
static bool
expr_raw_info_is_col_eq_const (const EXPR_RAW_LEAF_INFO * info)
{
  return (info->col_regu != NULL && info->col_regu->type == TYPE_ATTR_ID && info->rel_op == R_EQ
	  && info->k_value != NULL && info->k_cell == NULL && info->col2_regu == NULL && !info->k_is_outer_const
	  && !info->like && !info->negate && info->k_set == NULL && info->sub_start == NULL && info->or_src == NULL);
}

/* one more disjunct of an equality list: the same column and type as the first */
static bool
expr_eq_list_add (const EXPR_RAW_LEAF_INFO * info, EXPR_RAW_LEAF_INFO * first, const DB_VALUE ** values, int n)
{
  if (!expr_raw_info_is_col_eq_const (info))
    {
      return false;
    }
  if (n == 0)
    {
      *first = *info;
    }
  else if (info->fast_type != first->fast_type
	   || info->col_regu->value.attr_descr.id != first->col_regu->value.attr_descr.id
	   || info->col_regu->value.attr_descr.cache_attrinfo != first->col_regu->value.attr_descr.cache_attrinfo)
    {
      return false;
    }
  values[n] = info->k_value;
  return true;
}

/*
 * expr_pred_eq_list () - an interpreted filter's OR term as a list of values one column equals
 *   return: the number of values (2 or more), or -1 when the term is not such a list or is longer than cap
 *   or_src(in): the OR term (a PRED_EXPR)
 *   first(out): the first disjunct as a raw leaf: the column and the type of them all
 *   values(out): the constants, in the order of the disjuncts
 *
 * "col IN (c1, ..., cn)" over a column no index serves arrives as "col = c1 OR ... OR col = cn".  A page batch
 * takes an OR by its disjuncts only up to PRED_OR_RAW_MAX_DISJUNCTS (expr_pred_or_raw_leaves ()), each compared
 * for every row; an OR of this shape, of any length up to cap, is the list of an IN leaf instead, which looks the
 * row's value up once (bisecting the sorted values of a long integer list).
 */
int
expr_pred_eq_list (const void *or_src, const val_descr * vd, EXPR_RAW_LEAF_INFO * first, const DB_VALUE ** values,
		   int cap)
{
  const PRED_EXPR *disj[EXPR_EQ_LIST_MAX];
  EXPR_RAW_LEAF_INFO info;
  int nd, d;

  if (or_src == NULL || ((const PRED_EXPR *) or_src)->type != T_PRED
      || ((const PRED_EXPR *) or_src)->pe.m_pred.bool_op != B_OR)
    {
      return -1;
    }
  nd = expr_scan_pred_chain_collect ((const PRED_EXPR *) or_src, B_OR, disj, 0, MIN ((int) DIM (disj), cap));
  if (nd < 2)
    {
      return -1;
    }
  for (d = 0; d < nd; d++)
    {
      if (!expr_pred_term_raw_info (disj[d], vd, &info) && !expr_pred_term_int_eq_info (disj[d], vd, &info))
	{
	  return -1;
	}
      if (!expr_eq_list_add (&info, first, values, d))
	{
	  return -1;
	}
    }
  return nd;
}

/* the same of a compiled filter's term: an OR_N node of comparison leaves, or an OR the compiler left interpreted */
int
expr_scan_pred_kid_eq_list (const void *compiled, int kid, const val_descr * vd, EXPR_RAW_LEAF_INFO * first,
			    const DB_VALUE ** values, int cap)
{
  const EXPR_PRED *root = (const EXPR_PRED *) compiled;
  const EXPR_PRED *pred = (root != NULL) ? expr_scan_pred_kid ((EXPR_PRED *) root, kid) : NULL;
  EXPR_RAW_LEAF_INFO info;
  int d;

  if (pred == NULL)
    {
      return -1;
    }
  if (pred->kind == EXPR_PRED_INTERP)
    {
      return expr_pred_eq_list (pred->fetch_src, vd, first, values, cap);
    }
  if (pred->kind != EXPR_PRED_OR_N || pred->n_kids < 2 || pred->n_kids > cap)
    {
      return -1;
    }
  for (d = 0; d < pred->n_kids; d++)
    {
      memset (&info, 0, sizeof (info));
      if (!expr_scan_pred_node_raw_info (root, pred->kids[d], vd, &info) || !expr_eq_list_add (&info, first, values, d))
	{
	  return -1;
	}
    }
  return pred->n_kids;
}

/* the constants a NUMERIC column compares with exactly, whichever of the two forms the term took */
bool
expr_numeric_cmp_const_ok (const DB_VALUE * k)
{
  /* any value of an integer type: its magnitude takes 19 digits, and a leaf's constant that leaves the 38 digits of the
   * column at the column's scale has one result for every row (eb_num_leaf_constant ()) */
  return expr_numeric_cmp_type_ok (DB_VALUE_DOMAIN_TYPE (k));
}

int
expr_scan_pred_prepare (void *compiled, cubthread::entry * thread_p, val_descr * vd)
{
  EXPR_PRED *root = (EXPR_PRED *) compiled;
  EXPR_EVAL_CTX ctx;

  if (root == NULL)
    {
      return NO_ERROR;
    }
  /* a page batch loads the pinned host variables' values as its constants right after this (expr_batch.c,
   * eb_load_leaf_constants ()): convert them for this execution first */
  if (root->pin_hostvar_any == 0)
    {
      root->pin_hostvar_any = expr_pred_has_pin_hostvar (root) ? 2 : 1;
    }
  if (root->pin_hostvar_any == 2)
    {
      const int error = expr_pred_pin_hostvars (root, thread_p, vd);

      if (error != NO_ERROR)
	{
	  return error;
	}
    }
  if (root->prog == NULL)
    {
      return NO_ERROR;
    }
  ctx.thread_p = thread_p;
  ctx.vd = vd;
  ctx.obj_oid = NULL;
  ctx.tpl = NULL;
  ctx.prog = root->prog;
  ctx.checked = false;
  expr_ctx_arm_depth (&ctx, root->prog);
  return expr_prog_prepare (root->prog, &ctx);
}

DB_LOGICAL
expr_scan_pred_eval_kid (void *compiled, int kid, cubthread::entry * thread_p, val_descr * vd, OID * obj_oid)
{
  EXPR_PRED *root = (EXPR_PRED *) compiled;
  EXPR_PRED *pred = (root != NULL) ? expr_scan_pred_kid (root, kid) : NULL;
  EXPR_EVAL_CTX ctx;

  if (pred == NULL)
    {
      assert (false);
      return V_ERROR;
    }
  ctx.thread_p = thread_p;
  ctx.vd = vd;
  ctx.obj_oid = obj_oid;
  ctx.tpl = NULL;
  ctx.prog = root->prog;
  ctx.checked = false;
  if (root->prog != NULL)
    {
      expr_ctx_arm_depth (&ctx, root->prog);
      if (unlikely (expr_prog_prepare (root->prog, &ctx) != NO_ERROR))
	{
	  return V_ERROR;
	}
    }
  return expr_scan_pred_eval_node (pred, &ctx);
}

/* CBRD-28249, CBRD-29195: the page batch computes, before the rows, the steps [start, end) the row loop computes once per
 * execution (a leaf's side that expr_scan_region_once () takes), so that a filter term comparing a column with their
 * value is a leaf the batch runs.  They run as the row loop would run them, under the same recursion check, and mark the
 * execution they computed for (expr_run_once_region ()), so the row loop then does not run them again.  Their error is
 * not this call's to raise: the interpreter computes the side on the first row that evaluates the term, which may be a
 * later row or none (an earlier term FALSE on every row, a column that is NULL on every row, an empty table), so the
 * error is discarded with the error stack and the caller runs the term per row, or hands the scan to the row loop: either
 * computes the side again and raises the error where the interpreter does.  The steps' operands hold one value for the execution and the filter's
 * prologues have run (expr_scan_pred_prepare ()). */
int
expr_scan_pred_compute_steps (void *compiled, int start, int end, cubthread::entry * thread_p, val_descr * vd)
{
  EXPR_PRED *root = (EXPR_PRED *) compiled;
  EXPR_PROG *prog = (root != NULL) ? root->prog : NULL;
  EXPR_EVAL_CTX ctx;
  int rc;

  if (prog == NULL || start < prog->n_prologue + prog->n_exec_prologue || start >= end || end > prog->n_steps)
    {
      assert (false);
      return ER_FAILED;
    }
  ctx.thread_p = thread_p;
  ctx.vd = vd;
  ctx.obj_oid = NULL;
  ctx.tpl = NULL;
  ctx.prog = prog;
  ctx.checked = false;
  er_stack_push ();
  expr_ctx_arm_depth (&ctx, prog);
  /* the execution first (a new one rebinds the operands), then whether this execution computed the steps */
  rc = expr_prog_prepare (prog, &ctx);
  if (rc == NO_ERROR)
    {
      rc = expr_run_once_region (prog, start, end, &ctx);
    }
  er_stack_pop ();
  return (rc == NO_ERROR) ? NO_ERROR : ER_FAILED;
}

#endif /* SERVER_MODE || SA_MODE */

/* compile a PRED_EXPR into an EXPR_PRED tree; NULL when any construct is unsupported.
 * Operand sub-expressions compile through expr_compile_node (), so their steps run
 * unconditionally in the main loop.  eval_pred () does not: its AND/OR loops stop at the
 * first deciding term, a comparison fetches its right operand only for a non-NULL left one
 * (R_EQ_TORDER excepted -- DECODE compares NULLs, so both sides are always fetched) and
 * LIKE fetches its pattern and escape only for a non-NULL source.  So the right side of an
 * AND/OR, the right operand of a comparison and the pattern/escape of LIKE are compiled
 * only when none of their steps can fail (expr_steps_fallible ()): a failing step there
 * would raise an error the interpreted path never reaches, so the whole predicate stays
 * interpreted instead.  A left operand is always fetched, so its steps may fail. */
static EXPR_PRED *expr_compile_pred_impl (EXPR_BUILD_CTX * bctx, const PRED_EXPR * pr, bool * compiled_something);

static EXPR_PRED *
expr_compile_pred (EXPR_BUILD_CTX * bctx, const PRED_EXPR * pr, bool * compiled_something)
{
  EXPR_PRED *pred;

  if (pr == NULL)
    {
      return NULL;
    }
  /* eval_pred () counts one frame per predicate node, leaves included: the deepest level this predicate's nodes
   * reach is what its test step answers for in the checked loop (pred_level) */
  const int saved_max = bctx->depth_max;

  bctx->depth++;
  bctx->depth_max = bctx->depth;
  pred = expr_compile_pred_impl (bctx, pr, compiled_something);
  bctx->pred_level = bctx->depth_max;
  bctx->depth_max = MAX (saved_max, bctx->pred_level);
  bctx->depth--;
  return pred;
}

static EXPR_PRED *
expr_compile_pred_impl (EXPR_BUILD_CTX * bctx, const PRED_EXPR * pr, bool * compiled_something)
{
  EXPR_PRED *pred = NULL, *lhs = NULL, *rhs = NULL;
  int c1, c2, rhs_start;

  switch (pr->type)
    {
    case T_PRED:
      if (pr->pe.m_pred.bool_op != B_AND && pr->pe.m_pred.bool_op != B_OR)
	{
	  return NULL;
	}
      lhs = expr_compile_pred (bctx, pr->pe.m_pred.lhs, compiled_something);
      if (lhs == NULL)
	{
	  return NULL;
	}
      rhs_start = bctx->n_steps;
      rhs = expr_compile_pred (bctx, pr->pe.m_pred.rhs, compiled_something);
      if (rhs == NULL)
	{
	  expr_pred_free (lhs);
	  return NULL;
	}
      if (expr_steps_fallible (bctx, rhs_start))
	{
	  /* the left term may decide the AND/OR before eval_pred () ever fetches these
	   * operands; the whole predicate stays interpreted (see the header comment) */
	  expr_pred_free (lhs);
	  expr_pred_free (rhs);
	  return NULL;
	}
      pred = (EXPR_PRED *) shmem_alloc_unlimited (SHMEM_ID_XCACHE_META, sizeof (EXPR_PRED));
      if (pred == NULL)
	{
	  expr_pred_free (lhs);
	  expr_pred_free (rhs);
	  return NULL;
	}
      memset (pred, 0, sizeof (*pred));
      pred->kind = (pr->pe.m_pred.bool_op == B_AND) ? EXPR_PRED_AND : EXPR_PRED_OR;
      pred->lhs = lhs;
      pred->rhs = rhs;
      return pred;

    case T_NOT_TERM:
      lhs = expr_compile_pred (bctx, pr->pe.m_not_term, compiled_something);
      if (lhs == NULL)
	{
	  return NULL;
	}
      pred = (EXPR_PRED *) shmem_alloc_unlimited (SHMEM_ID_XCACHE_META, sizeof (EXPR_PRED));
      if (pred == NULL)
	{
	  expr_pred_free (lhs);
	  return NULL;
	}
      memset (pred, 0, sizeof (*pred));
      pred->kind = EXPR_PRED_NOT;
      pred->lhs = lhs;
      return pred;

    case T_EVAL_TERM:
      {
	const COMP_EVAL_TERM *et;
	DB_TYPE t1, t2, fast_type;

	if (pr->pe.m_eval_term.et_type == T_LIKE_EVAL_TERM)
	  {
	    const LIKE_EVAL_TERM *et_like = &pr->pe.m_eval_term.et.et_like;
	    DB_TYPE ts = expr_node_type (bctx, et_like->src);
	    int c3 = -1;

	    /* string operands only, mirroring the interpreted path's support */
	    if (ts != DB_TYPE_CHAR && ts != DB_TYPE_VARCHAR)
	      {
		return NULL;
	      }
	    c1 = expr_compile_node (bctx, et_like->src, compiled_something);
	    if (c1 < 0)
	      {
		return NULL;
	      }
	    /* the eval_pred () T_LIKE_EVAL_TERM arm fetches the pattern only for a non-NULL
	     * source and the escape only after a non-NULL pattern as well; a step of theirs
	     * that can fail must not run for every row (see the header comment) */
	    rhs_start = bctx->n_steps;
	    c2 = expr_compile_node (bctx, et_like->pattern, compiled_something);
	    if (c2 < 0)
	      {
		return NULL;
	      }
	    if (et_like->esc_char != NULL)
	      {
		c3 = expr_compile_node (bctx, et_like->esc_char, compiled_something);
		if (c3 < 0)
		  {
		    return NULL;
		  }
	      }
	    if (expr_steps_fallible (bctx, rhs_start))
	      {
		return NULL;
	      }
	    pred = (EXPR_PRED *) shmem_alloc_unlimited (SHMEM_ID_XCACHE_META, sizeof (EXPR_PRED));
	    if (pred == NULL)
	      {
		return NULL;
	      }
	    memset (pred, 0, sizeof (*pred));
	    pred->kind = EXPR_PRED_LIKE;
	    pred->arg1p = EXPR_ARG_ENCODE (c1);
	    pred->arg2p = EXPR_ARG_ENCODE (c2);
	    if (c3 >= 0)
	      {
		pred->arg3p = EXPR_ARG_ENCODE (c3);
	      }
	    return pred;
	  }

	if (pr->pe.m_eval_term.et_type != T_COMP_EVAL_TERM)
	  {
	    return NULL;
	  }
	et = &pr->pe.m_eval_term.et.et_comp;

	if (et->rel_op == R_NULL)
	  {
	    /* IS NULL: the OID special case in eval_pred_comp1 () cannot arise for the
	     * node types the compiler accepts */
	    t1 = expr_node_type (bctx, et->lhs);
	    if (t1 == DB_TYPE_UNKNOWN || t1 == DB_TYPE_OID || t1 == DB_TYPE_OBJECT)
	      {
		return NULL;
	      }
	    c1 = expr_compile_node (bctx, et->lhs, compiled_something);
	    if (c1 < 0)
	      {
		return NULL;
	      }
	    pred = (EXPR_PRED *) shmem_alloc_unlimited (SHMEM_ID_XCACHE_META, sizeof (EXPR_PRED));
	    if (pred == NULL)
	      {
		return NULL;
	      }
	    memset (pred, 0, sizeof (*pred));
	    pred->kind = EXPR_PRED_ISNULL;
	    pred->arg1p = EXPR_ARG_ENCODE (c1);
	    return pred;
	  }

	switch (et->rel_op)
	  {
	  case R_EQ:
	  case R_NE:
	  case R_LT:
	  case R_LE:
	  case R_GT:
	  case R_GE:
	  case R_EQ_TORDER:
	    break;
	  default:
	    /* NULLSAFE/set/list relations keep their interpreted evaluation */
	    return NULL;
	  }

	t1 = expr_node_type (bctx, et->lhs);
	t2 = expr_node_type (bctx, et->rhs);
	if (expr_pred_exact_number (&bctx->env, et, t1, t2))
	  {
	    fast_type = DB_TYPE_UNKNOWN;	/* the term's decided comparison (expr_pred_compare) */
	  }
	else if (t1 != t2 || t1 == DB_TYPE_UNKNOWN)
	  {
	    /* differing sides compare by the values in eval_value_rel_cmp (); left interpreted */
	    return NULL;
	  }
	else if (t1 == DB_TYPE_INTEGER || t1 == DB_TYPE_BIGINT || t1 == DB_TYPE_DOUBLE || t1 == DB_TYPE_DATE)
	  {
	    fast_type = t1;
	  }
	else if (expr_pred_generic_cmp_type (t1))
	  {
	    fast_type = DB_TYPE_UNKNOWN;	/* the term's decided comparison (expr_pred_compare) */
	  }
	else
	  {
	    return NULL;
	  }

	c1 = expr_compile_node (bctx, et->lhs, compiled_something);
	if (c1 < 0)
	  {
	    return NULL;
	  }
	/* the eval_pred () T_COMP_EVAL_TERM arm returns V_UNKNOWN for a NULL left operand
	 * before it fetches the right one, except under R_EQ_TORDER, where NULLs compare and
	 * both sides are always fetched; a right-operand step that can fail would run here
	 * for the rows the interpreted path never evaluates it on (see the header comment) */
	rhs_start = bctx->n_steps;
	c2 = expr_compile_node (bctx, et->rhs, compiled_something);
	if (c2 < 0)
	  {
	    return NULL;
	  }
	if (et->rel_op != R_EQ_TORDER && expr_steps_fallible (bctx, rhs_start))
	  {
	    return NULL;
	  }
	pred = (EXPR_PRED *) shmem_alloc_unlimited (SHMEM_ID_XCACHE_META, sizeof (EXPR_PRED));
	if (pred == NULL)
	  {
	    return NULL;
	  }
	memset (pred, 0, sizeof (*pred));
	pred->kind = (et->rel_op == R_EQ_TORDER) ? EXPR_PRED_COMP_TORDER : EXPR_PRED_COMP;
	pred->arg1p = EXPR_ARG_ENCODE (c1);
	pred->arg2p = EXPR_ARG_ENCODE (c2);
	pred->rel_op = et->rel_op;
	pred->fast_type = fast_type;
	pred->fetch_src = pr;	/* the term: its decided comparison is bound with the program (expr_pred_bind ()) */
	return pred;
      }

    default:
      return NULL;
    }
}

static int expr_compile_node_impl (EXPR_BUILD_CTX * bctx, REGU_VARIABLE * regu, bool * compiled_something);
static int expr_compile_node_arith (EXPR_BUILD_CTX * bctx, REGU_VARIABLE * regu, bool * compiled_something);

/* compile one node; returns the cell index its value is readable from, or -1 to make
 * the CALLER wrap this subtree in a fallback step (never an error) */
static int
expr_compile_node (EXPR_BUILD_CTX * bctx, REGU_VARIABLE * regu, bool * compiled_something)
{
  int cell;

  if (regu == NULL)
    {
      return -1;
    }
  if (regu->type != TYPE_INARITH && regu->type != TYPE_OUTARITH)
    {
      /* a leaf: fetch_peek_dbval () does not count it either */
      return expr_compile_node_impl (bctx, regu, compiled_something);
    }

#if !defined (NDEBUG)
  const int first_step = bctx->n_steps;
#endif
  EXPR_BUILD_MARK mark;

  /* the depth is the interpreter's frame count at this node (expr_step.level); a node too deep is not declined
   * here -- the row checks it where the interpreter would (expr_run_range_checked) */
  bctx->depth++;
  if (bctx->depth > bctx->depth_max)
    {
      bctx->depth_max = bctx->depth;
    }
  expr_build_mark (bctx, &mark);
  if ((bctx->force_nest_depth > 0 && bctx->depth == bctx->force_nest_depth)
      || (bctx->depth == EXPR_NEST_DEPTH && bctx->cur_guard != 0))
    {
      /* this subtree goes behind one step as a program of its own: an operand of an overflowing nested root on its
       * retry (force_nest_depth), or a node at EXPR_NEST_DEPTH compiled under a guard (a right-hand operand or a
       * scan-filter operand -- see EXPR_NEST_DEPTH) */
      cell = expr_compile_nested (bctx, regu, compiled_something);
    }
  else
    {
      cell = expr_compile_node_arith (bctx, regu, compiled_something);
    }
  if (cell < 0 && bctx->full && bctx->depth > 1)
    {
      /* a table ran out under this node: everything it emitted goes, and the subtree becomes a program of its own
       * behind one step (a subtree too big for that nests again inside) */
      expr_build_rewind (bctx, &mark);
      bctx->full = false;
      cell = expr_compile_nested (bctx, regu, compiled_something);
    }
  bctx->depth--;
#if !defined (NDEBUG)
  if (cell >= 0 && regu->domain != NULL && TP_DOMAIN_TYPE (regu->domain) == DB_TYPE_VARIABLE)
    {
      /* a node the compiler left variable is declined (expr_arith_exec_domain ()): no typed kernel of its own */
      for (int j = first_step; j < bctx->n_steps; j++)
	{
	  assert (bctx->steps[j].regu != regu || bctx->steps[j].kernel_id == EXPR_KID_generic
		  || bctx->steps[j].kernel_id == EXPR_KID_nested_prog);
	}
    }
#endif
  return cell;
}

/* a leaf the fetch path evaluates (expr_k_fetch): the step, or -1 when the program is full */
static int
expr_emit_fetch (EXPR_BUILD_CTX * bctx, REGU_VARIABLE * regu, bool * compiled_something)
{
  EXPR_STEP *step;
  int cell;

  step = expr_new_step_with_cell (bctx, EXPR_KID_fetch, &cell);
  if (step == NULL)
    {
      return -1;
    }
  step->regu = regu;
  *compiled_something = true;
  return cell;
}

/* The operand fetch rule of an opcode: which of leftptr (L), rightptr (R) and thirdptr (T) the interpreter fetches
 * before the operator (fetch_peek_arith ()'s fetch switch), in that order, as a string the emitter walks:
 *   L R T   fetched;  l r t   fetched only when the node has the operand (the interpreter tests the pointer)
 *   ?       what follows is fetched only for a non-NULL left operand (a check step jumps over those steps)
 *   !d  !t  a fetch error of a CAST-wrapped operand is replaced by ER_DATE_CONVERSION / ER_TIME_CONVERSION
 *   ^       WIDTH_BUCKET: left, the two bounds out of the PT_BETWEEN right operand (in the step), third as the fourth
 * T_ADD/T_STRCAT and T_CONCAT read oracle_style_empty_string, the former the node's domain too, as the interpreter
 * does on every row; the parameter cannot change inside an execution.  The groups are the fetch switch's label groups
 * (피연산자fetch-패턴-20261013.md). */
static const char *
expr_generic_operand_spec (OPERATOR_TYPE op, const TP_DOMAIN * exec_domain)
{
  switch (op)
    {
      /* left; right, then third when the node has one, only for a non-NULL left (the string functions) */
    case T_SUBSTRING:
    case T_LPAD:
    case T_RPAD:
    case T_REPLACE:
    case T_TRANSLATE:
    case T_TO_CHAR:
    case T_TO_DATE:
    case T_TO_TIME:
    case T_TO_TIMESTAMP:
    case T_TO_DATETIME:
    case T_TO_NUMBER:
    case T_INSTR:
    case T_MID:
    case T_DATE_ADD:
    case T_DATE_SUB:
    case T_NEXT_VALUE:
    case T_INDEX_PREFIX:
    case T_TO_DATETIME_TZ:
    case T_TO_TIMESTAMP_TZ:
      return "L?Rt";

      /* third first (no check), left, then right for a non-NULL left (the format functions) */
    case T_STR_TO_DATE:
    case T_DATE_FORMAT:
    case T_TIME_FORMAT:
    case T_FORMAT:
      return "TL?R";

      /* left, then right for a non-NULL left -- or always, for a string concatenation under oracle_style_empty_string (arithmetic, INCR/DECR, NULLIF, ...) */
    case T_ADD:
    case T_SUB:
    case T_MUL:
    case T_DIV:
    case T_MOD:
    case T_POSITION:
    case T_FINDINSET:
    case T_ADD_MONTHS:
    case T_MONTHS_BETWEEN:
    case T_AES_ENCRYPT:
    case T_AES_DECRYPT:
    case T_SHA_TWO:
    case T_POWER:
    case T_ROUND:
    case T_LOG:
    case T_TRUNC:
    case T_STRCAT:
    case T_NULLIF:
    case T_INCR:
    case T_DECR:
    case T_BIT_AND:
    case T_BIT_OR:
    case T_BIT_XOR:
    case T_BITSHIFT_LEFT:
    case T_BITSHIFT_RIGHT:
    case T_INTDIV:
    case T_INTMOD:
    case T_STRCMP:
    case T_ATAN2:
    case T_ADDDATE:
    case T_SUBDATE:
    case T_DATEDIFF:
    case T_TIMEDIFF:
    case T_CURRENT_VALUE:
    case T_CHR:
      /* a NULL left operand still fetches the right one when the node is really a string concatenation */
      return (prm_get_bool_value (PRM_ID_ORACLE_STYLE_EMPTY_STRING) && (op == T_STRCAT || op == T_ADD)
	      && (exec_domain == NULL || TP_DOMAIN_TYPE (exec_domain) == DB_TYPE_VARIABLE
		  || QSTR_IS_ANY_CHAR_OR_BIT (TP_DOMAIN_TYPE (exec_domain)))) ? "LR" : "L?R";

      /* left, then right when the node has one */
    case T_TRIM:
    case T_LTRIM:
    case T_RTRIM:
      return "Lr";

      /* left, then right and third when the node has them */
    case T_FROM_UNIXTIME:
      return "Lrt";

      /* left, right when the node has one, third */
    case T_SUBSTRING_INDEX:
    case T_CONCAT_WS:
    case T_FIELD:
    case T_INDEX_CARDINALITY:
      return "LrT";

      /* left, right and third */
    case T_CONV:
      return "LRT";

      /* left and right, then third when the node has one */
    case T_LOCATE:
      return "LRt";

      /* left, then right (when the node has one) for a non-NULL left -- or always under oracle_style_empty_string */
    case T_CONCAT:
      return prm_get_bool_value (PRM_ID_ORACLE_STYLE_EMPTY_STRING) ? "Lr" : "L?r";

      /* left and right */
    case T_REPEAT:
    case T_LEAST:
    case T_GREATEST:
    case T_SYS_CONNECT_BY_PATH:
    case T_LEFT:
    case T_RIGHT:
      return "LR";

      /* left and right; a fetch error of a CAST-wrapped operand is a date conversion error */
    case T_MAKEDATE:
    case T_ADDTIME:
    case T_WEEK:
    case T_DEFINE_VARIABLE:
    case T_FROM_TZ:
      return "LR!d";

      /* left, right and third; a fetch error of a CAST-wrapped operand is a time conversion error */
    case T_MAKETIME:
    case T_NEW_TIME:
      return "LRT!t";

      /* nothing to fetch, or a body that fetches its own operands (the CASE family) */
    case T_CASE:
    case T_DECODE:
    case T_IF:
    case T_IFNULL:
    case T_NVL:
    case T_PREDICATE:
    case T_COALESCE:
    case T_NVL2:
      return "";

      /* the right operand */
    case T_LAST_DAY:
    case T_UNMINUS:
    case T_OCTET_LENGTH:
    case T_BIT_LENGTH:
    case T_CHAR_LENGTH:
    case T_LOWER:
    case T_UPPER:
    case T_HEX:
    case T_ASCII:
    case T_SPACE:
    case T_MD5:
    case T_UUID_FORMAT:
    case T_UUID:
    case T_SHA_ONE:
    case T_TO_BASE64:
    case T_FROM_BASE64:
    case T_BIN:
    case T_CAST:
    case T_CAST_NOFAIL:
    case T_CAST_WRAP:
    case T_EXTRACT:
    case T_FLOOR:
    case T_CEIL:
    case T_SIGN:
    case T_ABS:
    case T_EXP:
    case T_SQRT:
    case T_PRIOR:
    case T_BIT_NOT:
    case T_REVERSE:
    case T_DISK_SIZE:
    case T_BIT_COUNT:
    case T_ACOS:
    case T_ASIN:
    case T_SIN:
    case T_COS:
    case T_TAN:
    case T_COT:
    case T_DEGREES:
    case T_RADIANS:
    case T_LN:
    case T_LOG2:
    case T_LOG10:
    case T_ATAN:
    case T_DATE:
    case T_TIME:
    case T_ISNULL:
    case T_TYPEOF:
    case T_EXEC_STATS:
    case T_INET_ATON:
    case T_INET_NTOA:
    case T_CHARSET:
    case T_COLLATION:
    case T_TZ_OFFSET:
    case T_SLEEP:
    case T_CRC32:
    case T_CONV_TZ:
    case T_ESTIMATED_TABLE_ROWS:
    case T_ESTIMATED_AVG_ROW_LENGTH:
    case T_ESTIMATED_DATA_LENGTH:
    case T_ESTIMATED_DATA_FREE:
    case T_CLASS_LAST_ANALYZED_BY_OID:
    case T_CLASS_STATS_STRATEGY_BY_OID:
    case T_SENSITIVITY_LABEL_GRADE_LEVEL:
    case T_COLLECTION_TO_STRING:
      return "R";

      /* the seed, then for a seeded call whether every evaluation reseeds */
    case T_RAND:
    case T_DRAND:
    case T_RANDOM:
    case T_DRANDOM:
      return "Rt";

      /* the right operand; a fetch error of a CAST-wrapped operand is a date conversion error */
    case T_YEAR:
    case T_MONTH:
    case T_DAY:
    case T_QUARTER:
    case T_WEEKDAY:
    case T_DAYOFWEEK:
    case T_DAYOFYEAR:
    case T_TODAYS:
    case T_FROMDAYS:
    case T_EVALUATE_VARIABLE:
      return "R!d";

      /* the right operand; a fetch error of a CAST-wrapped operand is a time conversion error */
    case T_HOUR:
    case T_MINUTE:
    case T_SECOND:
    case T_TIMETOSEC:
    case T_SECTOTIME:
      return "R!t";

      /* the right operand when the node has one */
    case T_UNIX_TIMESTAMP:
    case T_DEFAULT:
      return "r";

      /* left, then right when the node has one */
    case T_TIMESTAMP:
    case T_LIKE_LOWER_BOUND:
    case T_LIKE_UPPER_BOUND:
      return "Lr";

      /* nothing to fetch */
    case T_CONNECT_BY_ROOT:
    case T_QPRIOR:
    case T_SYS_DATE:
    case T_SYS_TIME:
    case T_SYS_TIMESTAMP:
    case T_SYS_DATETIME:
    case T_CURRENT_DATE:
    case T_CURRENT_TIME:
    case T_CURRENT_TIMESTAMP:
    case T_CURRENT_DATETIME:
    case T_UTC_TIME:
    case T_UTC_DATE:
    case T_LOCAL_TRANSACTION_ID:
    case T_PI:
    case T_ROW_COUNT:
    case T_LAST_INSERT_ID:
    case T_LIST_DBS:
    case T_TRACE_STATS:
    case T_DBTIMEZONE:
    case T_SESSIONTIMEZONE:
    case T_SYS_GUID:
    case T_UTC_TIMESTAMP:
      return "";

      /* left, then right (when the node has one) for a non-NULL left (the LOB conversions) */
    case T_BLOB_TO_BIT:
    case T_CLOB_TO_CHAR:
    case T_BFILE_TO_BIT:
    case T_CFILE_TO_CHAR:
      return "L?r";

      /* the left operand */
    case T_BIT_TO_BLOB:
    case T_CHAR_TO_CLOB:
    case T_LOB_LENGTH:
    case T_CURRENT_VALUE_BY_OID:
    case T_BIT_TO_BFILE:
    case T_CHAR_TO_CFILE:
    case T_LOBFILE_LENGTH:
    case T_BFILE_TO_BLOB:
    case T_BLOB_TO_BFILE:
    case T_CFILE_TO_CLOB:
    case T_CLOB_TO_CFILE:
      return "L";

      /* the right operand */
    case T_TO_ENUMERATION_VALUE:
      return "R";

      /* left, the two bounds out of the PT_BETWEEN right operand, third as the fourth */
    case T_WIDTH_BUCKET:
      return "^";
    default:
      return NULL;
    }
}

/* expr_generic_operand_fixed () for one cell; memo[c] keeps the answer of a cell already decided (-1: not yet), so a
 * chain that reads one CSE-shared cell through both operands of every level is walked once per cell, not once per
 * path (2 ^ depth).  An operand cell is always created before the cell of the step that reads it, so the recursion
 * ends. */
static bool
expr_cell_once_value (const EXPR_BUILD_CTX * bctx, int c, signed char *memo)
{
  const EXPR_STEP *step = NULL;
  bool once = false;
  int j;

  if (c < 0 || expr_cells_fixed_class (bctx, c, -1) != EXPR_CELL_ROW)
    {
      return true;
    }
  if (memo[c] >= 0)
    {
      return memo[c] != 0;
    }
  for (j = 0; j < bctx->n_steps; j++)
    {
      /* the check of a lazy NVL publishes the non-NULL left operand into the cell of the NVL step, which it is
       * inserted before: the NVL step owns the cell, and its value is the check's too */
      if ((intptr_t) bctx->steps[j].out_cell == c && bctx->steps[j].alias_of < 0
	  && bctx->steps[j].kernel_id != EXPR_KID_jump_notnull_nvl)
	{
	  step = &bctx->steps[j];
	  break;
	}
    }
  if (step != NULL && step->kernel_id == EXPR_KID_generic)
    {
      once = (step->out != NULL);
    }
  else if (step != NULL)
    {
      switch (step->kernel_id)
	{
	  /* a kernel whose value is a function of its two argument cells and of what the compiler fixed in the step
	   * (domain, converter, node): the same arguments give the same value on every row */
	case EXPR_KID_add_int:
	case EXPR_KID_sub_int:
	case EXPR_KID_mul_int:
	case EXPR_KID_div_int:
	case EXPR_KID_add_bigint:
	case EXPR_KID_sub_bigint:
	case EXPR_KID_mul_bigint:
	case EXPR_KID_div_bigint:
	case EXPR_KID_add_double:
	case EXPR_KID_sub_double:
	case EXPR_KID_mul_double:
	case EXPR_KID_add_numeric_float:
	case EXPR_KID_sub_numeric_float:
	case EXPR_KID_mul_numeric:
	case EXPR_KID_div_numeric_float:
	case EXPR_KID_coerce_numeric:
	case EXPR_KID_nvl:
	case EXPR_KID_cast:
	case EXPR_KID_cast_strict:
	case EXPR_KID_cast_int_varchar:
	case EXPR_KID_cast_bigint_varchar:
	case EXPR_KID_extract_date:
	case EXPR_KID_extract_time:
	case EXPR_KID_extract_datetime:
	case EXPR_KID_extract_timestamp_date:
	case EXPR_KID_extract_timestamp_time:
	case EXPR_KID_nullif:
	case EXPR_KID_relabel:
	  once = (step->arg1p == NULL || expr_cell_once_value (bctx, (int) (intptr_t) step->arg1p - 1, memo))
	    && (step->arg2p == NULL || expr_cell_once_value (bctx, (int) (intptr_t) step->arg2p - 1, memo));
	  break;
	default:
	  /* reads the row (a leaf, a fetch, the interpreter), branches (CASE, a jump that publishes) or runs a
	   * program of its own: a value per row */
	  once = false;
	  break;
	}
    }
  memo[c] = once ? 1 : 0;
  return once;
}

/* Whether an operand cell of a generic step holds one value for the whole execution: no cell, a literal, a host
 * variable or a value computed from those alone (expr_cells_fixed_class ()), the slot of a generic step that
 * computes once per execution itself (the CONCAT under the bounds of "col LIKE CONCAT (?, '%')"), or the value of a
 * kernel that only converts or combines such cells (CBRD-28250: the CAST the parser wraps a function argument in,
 * "col LIKE CONCAT (NULLIF (?, ''), '%')" reaching the CONCAT as CAST (NULLIF (...) AS CHAR)).  The kernel still runs
 * on every row -- it keeps its place and its slot, which the filter may share -- but computes the same value from the
 * same arguments, so the generic step over it may keep its value for the execution as the interpreter keeps the node
 * (FETCH_ALL_CONST).  The producer is the step that owns the cell, not a check that names it (alias_of) or
 * publishes into it ahead of it (the check of a lazy NVL). */
static bool
expr_generic_operand_fixed (const EXPR_BUILD_CTX * bctx, int c)
{
  signed char memo[EXPR_MAX_STEPS];

  memset (memo, -1, sizeof (memo));
  return expr_cell_once_value (bctx, c, memo);
}

/* An arithmetic node the kernel table does not cover: its operands compiled in the interpreter's fetch order, then
 * one generic step running the opcode's body (expr_k_generic).  -1 when an operand declines or the program is full:
 * the node stays interpreted.  No CSE and no hoisting: a body may be non-deterministic (RAND, SYS_*) or have a side
 * effect (INCR, DEFINE_VARIABLE).  It may compute once per execution where the interpreter does (see the end).
 *
 * A '?' rule always gets its check step, fallible right side or not (unlike the arithmetic kernels' lazy region):
 * the body sees the operands the interpreter fetched and no other -- INCR/DECR read the right operand only, and a
 * NULL left one must leave it unfetched, or the node would register an increment the interpreter does not. */
static int
expr_compile_generic (EXPR_BUILD_CTX * bctx, REGU_VARIABLE * regu, TP_DOMAIN * exec_domain, bool * compiled_something)
{
  ARITH_TYPE *arith = regu->value.arithptr;
  const char *spec = expr_generic_operand_spec (arith->opcode, exec_domain);
  int cells[4] = { -1, -1, -1, -1 };
  EXPR_STEP *step;
  int cell, err_code = NO_ERROR, lazy_mask = 0, lazy_start = -1, guard = 0, saved_guard = 0, cse_mark = 0, node_mark =
    0;
  bool width_bucket = false, tried = false;
  const char *p;

  if (spec == NULL)
    {
      return -1;
    }
#if defined (SERVER_MODE) || defined (SA_MODE)
  /* every opcode with an operand rule has an operator body (fetch_arith_op ()), bound with the program */
  assert (fetch_arith_op (arith->opcode) != NULL);
#endif
  if (strchr (spec, '!') != NULL)
    {
      err_code = (strchr (spec, '!')[1] == 'd') ? ER_DATE_CONVERSION : ER_TIME_CONVERSION;
    }
  for (p = spec; *p != '\0' && *p != '!'; p++)
    {
      int which;
      REGU_VARIABLE *operand;
      int try_idx = -1;

      if (*p == '^')
	{
	  /* WIDTH_BUCKET: only the left operand is a step; the step itself fetches the two bounds
	   * (fetch_peek_min_max_value_of_width_bucket_func) and THEN the bucket count, in the interpreter's order
	   * (fetch_peek_dbval's T_WIDTH_BUCKET arm) -- a bucket-count step would run before the bounds and change
	   * which error a row reports and the order a serial in both is consumed (review 2026-10-15) */
	  width_bucket = true;
	  cells[0] = expr_compile_node (bctx, arith->leftptr, compiled_something);
	  if (cells[0] < 0)
	    {
	      return -1;
	    }
	  break;
	}
      if (*p == '?')
	{
	  /* the operands that follow run only for a non-NULL left operand (the check step is inserted below) */
	  assert (cells[0] >= 0);
	  lazy_start = bctx->n_steps;
	  cse_mark = bctx->n_cse;
	  node_mark = bctx->n_node_cells;
	  guard = expr_rhs_begin (bctx, cells[0], EXPR_GUARD_LHS_NOT_NULL, &saved_guard);
	  if (guard < 0)
	    {
	      return -1;
	    }
	  continue;
	}
      which = (*p == 'L' || *p == 'l') ? 0 : (*p == 'R' || *p == 'r') ? 1 : 2;
      operand = (which == 0) ? arith->leftptr : (which == 1) ? arith->rightptr : arith->thirdptr;
      if (operand == NULL)
	{
	  if (*p >= 'a' && *p <= 'z')
	    {
	      continue;		/* an operand the node does not have: the interpreter leaves it NULL too */
	    }
	  return -1;
	}
      if (err_code != NO_ERROR && is_argument_wrapped_with_cast_op (operand))
	{
	  /* the operand's steps run under a try step that replaces their error; no step of theirs is hoisted
	   * out of its range (the branch rule disables hoisting) */
	  try_idx = bctx->n_steps;
	  bctx->in_branch++;
	}
      cells[which] = expr_compile_node (bctx, operand, compiled_something);
      if (try_idx >= 0)
	{
	  bctx->in_branch--;
	}
      if (cells[which] < 0)
	{
	  return -1;
	}
      if (try_idx >= 0)
	{
	  EXPR_STEP *try_step = expr_build_insert_step (bctx, try_idx, EXPR_KID_try_operand, cells[which]);

	  if (try_step == NULL)
	    {
	      return -1;
	    }
	  try_step->regu = operand;
	  try_step->aux = err_code;
	  try_step->jump_to = bctx->n_steps;	/* the boundary after the operand's steps */
	  tried = true;
	}
      if (lazy_start >= 0)
	{
	  lazy_mask |= (which == 1) ? 2 : 4;
	}
    }
  if (lazy_start >= 0)
    {
      expr_rhs_end (bctx, saved_guard, guard, cse_mark, node_mark, lazy_mask != 0);
    }
  step = expr_new_step_with_cell (bctx, EXPR_KID_generic, &cell);
  if (step == NULL)
    {
      return -1;
    }
  step->arg1p = (cells[0] >= 0) ? EXPR_ARG_ENCODE (cells[0]) : NULL;
  step->arg2p = (cells[1] >= 0) ? EXPR_ARG_ENCODE (cells[1]) : NULL;
  step->arg3p = (cells[2] >= 0) ? EXPR_ARG_ENCODE (cells[2]) : NULL;
  step->arg4p = (cells[3] >= 0) ? EXPR_ARG_ENCODE (cells[3]) : NULL;
  step->regu = regu;
  step->domain = exec_domain;	/* for the listing: the step reads the node's domains of the row's execution itself */
  step->fn = NULL;		/* the opcode's body, bound with the program from step->regu */
  step->aux = width_bucket ? EXPR_GENERIC_WIDTH_BUCKET : 0;
  /* a row step: expr_step_hoist () is not called, so its cell keeps the per-row class */
  /* Once per execution where the interpreter keeps the node for the rest of the execution (fetch_peek_arith ()'s
   * FETCH_ALL_CONST): the operator caches (fetch_opcode_caches (), no predicate), the step's cells are every operand
   * the node has, and each holds one value for the execution -- the range bounds that "col LIKE ?" adds are computed
   * for the first row the filter evaluates them on, not for every row.  The step keeps its place, so it runs, and
   * fails, on the first row the interpreter would have computed the node on, under the same guard and recursion
   * check; a '?' check over a left operand of the execution skips the same operands on every row of it.  A body that
   * fetches its own operands (COALESCE, NVL, the CASE family, WIDTH_BUCKET's bounds) or a try step around an operand
   * keeps the step per row.  The step owns the slot it keeps the value in. */
  if (!tried && !width_bucket && arith->pred == NULL && fetch_opcode_caches (arith->opcode)
      && (arith->leftptr == NULL || cells[0] >= 0) && (arith->rightptr == NULL || cells[1] >= 0)
      && (arith->thirdptr == NULL || cells[2] >= 0) && expr_generic_operand_fixed (bctx, cells[0])
      && expr_generic_operand_fixed (bctx, cells[1]) && expr_generic_operand_fixed (bctx, cells[2]))
    {
      step->out = (DB_VALUE *) 1;	/* owned slot; materialized later */
      bctx->n_slots++;
    }
  if (lazy_mask != 0)
    {
      /* a NULL left operand skips the right (and third) operand's steps: the check marks them unfetched on the
       * generic step and lands on it */
      const int node_idx = (int) (step - bctx->steps);
      EXPR_STEP *check = expr_build_insert_step (bctx, lazy_start, EXPR_KID_jump_skip_generic, cell);

      if (check == NULL)
	{
	  return -1;
	}
      check->arg1p = EXPR_ARG_ENCODE (cells[0]);
      check->aux = lazy_mask;
      check->alias_of = node_idx + 1;	/* the generic step moved to node_idx + 1 */
      check->jump_to = node_idx + 1;
    }
  *compiled_something = true;
  return cell;
}

/* a subtree as a program of its own behind one step (expr_k_nested_prog), owned by the enclosing program */
static int
expr_compile_nested (EXPR_BUILD_CTX * bctx, REGU_VARIABLE * regu, bool * compiled_something)
{
  EXPR_PROG *sub = NULL;
  EXPR_STEP *step;
  int cell;

  if (expr_nest_memo_find (bctx->env.nest_memo, regu, &sub))
    {
      /* made (or found not to compile) earlier in this compile, below a node that was rewound since */
      if (sub != NULL)
	{
	  sub->refcount++;
	}
    }
  else
    {
      sub = expr_node_compile (&bctx->env, regu);
      expr_nest_memo_add (bctx->env.nest_memo, regu, sub);
    }
  if (sub == NULL)
    {
      return -1;
    }
  step = expr_new_step_with_cell (bctx, EXPR_KID_nested_prog, &cell);
  if (step == NULL)
    {
      expr_prog_free (sub);
      return -1;
    }
  step->regu = regu;
  step->fn = (void *) sub;
  *compiled_something = true;
  return cell;
}

/* Does the node's evaluation change state another node of the same list can observe?  A serial draw, an
 * INCR/DECR counter, a seeded random sequence, a session variable.  The interpreter evaluates a list's columns
 * left to right, each on its own fetch; a program evaluates the columns it covers first and leaves an uncovered
 * column to the consumer's later fetch, so with such a node on both sides of that line the draws land on other
 * columns (bug_bts_9234: MERGE ... DELETE WHERE t1.c < s.next_value puts the predicate, which the parser rewrites
 * over the assignment copies, before the assignments in the list; the predicate column is not compiled). */
static bool
expr_arith_side_effect (OPERATOR_TYPE opcode)
{
  switch (opcode)
    {
    case T_NEXT_VALUE:
    case T_CURRENT_VALUE:
    case T_CURRENT_VALUE_BY_OID:
    case T_INCR:
    case T_DECR:
    case T_RAND:
    case T_RANDOM:
    case T_DRAND:
    case T_DRANDOM:
    case T_SYS_GUID:
    case T_DEFINE_VARIABLE:
    case T_EVALUATE_VARIABLE:
      return true;
    default:
      return false;
    }
}

/*
 * expr_regu_has_side_effect () - does evaluating regu run a node with a side effect anywhere in its tree: an operator
 *				  expr_arith_side_effect () names or a stored procedure call, under arithmetic, the
 *				  predicate of a CASE/DECODE/IF, function operands and procedure arguments
 *				  (expr_regu_runs ())?
 *   return: true when it does
 *
 * For a caller deciding whether a program that computes SOME of a list's expressions would reorder such nodes
 * against the rest of the list (the projection, expr_prog_compile_roots_impl (); the aggregate operands,
 * expr_agg_roots ()).  It is a property of the tree, not of what a compile reached: a root the compiler gives up on
 * before it meets its serial (a CASE whose condition has no kernel) still draws that serial when the consumer
 * fetches it.
 */
bool
expr_regu_has_side_effect (const REGU_VARIABLE * regu)
{
  const EXPR_RUNS_WHAT what = { EXPR_RUNS_SIDE_EFFECT, NULL };

  return expr_regu_runs (regu, &what);
}

/* an arithmetic node, under the frame count of expr_compile_node () */
static int
expr_compile_node_arith (EXPR_BUILD_CTX * bctx, REGU_VARIABLE * regu, bool * compiled_something)
{
  const int first_step = bctx->n_steps;
  int cell;

  if (regu->value.arithptr->fails != NO_ERROR)
    {
      /* CBRD-27583: a node that raises its rule's error (operand types the operator rejects) has no kernel; the
       * interpreter raises it */
      return -1;
    }
  if (REGU_VARIABLE_IS_FLAGED (regu, REGU_VARIABLE_LIMIT_SUM))
    {
      /* the offset + count of a LIMIT rewrite gives the maximum on an overflow, which only the interpreter does */
      return -1;
    }
  /* the scan's data filter may already compute this very expression for the row */
  if (bctx->share_pred != NULL)
    {
      int share = expr_share_find (bctx, regu);

      if (share >= 0)
	{
	  cell = expr_new_cell (bctx, bctx->share_pred->share[share].slot, EXPR_CSRC_SHARE, NULL, share);
	  if (cell >= 0)
	    {
	      bctx->cell_shared[cell] = true;
	      bctx->n_shared++;
	      *compiled_something = true;
	    }
	  return cell;
	}
    }

  cell = expr_compile_node_impl (bctx, regu, compiled_something);
  if (cell >= 0 && REGU_VARIABLE_IS_FLAGED (regu, REGU_VARIABLE_APPLY_COLLATION))
    {
      /* the COLLATE modifier: the node's value re-labeled with the node's domain, in a slot of its own */
      EXPR_STEP *step;
      int relabel_cell;

      step = expr_new_step_with_cell (bctx, EXPR_KID_relabel, &relabel_cell);
      if (step == NULL)
	{
	  return -1;
	}
      step->arg1p = EXPR_ARG_ENCODE (cell);
      step->regu = regu;
      step->out = (DB_VALUE *) 1;	/* owned slot */
      bctx->n_slots++;
      cell = relabel_cell;
    }
  if (cell >= 0 && bctx->n_node_cells < EXPR_MAX_STEPS)
    {
      bctx->node_cells[bctx->n_node_cells].regu = regu;
      bctx->node_cells[bctx->n_node_cells].cell = cell;
      bctx->node_cells[bctx->n_node_cells].shareable = false;
      bctx->node_cells[bctx->n_node_cells].guard = bctx->cur_guard;
      bctx->node_cells[bctx->n_node_cells].in_branch = (bctx->in_branch > 0);
      bctx->n_node_cells++;
    }
  return cell;
}

static int
expr_compile_node_impl (EXPR_BUILD_CTX * bctx, REGU_VARIABLE * regu, bool * compiled_something)
{
  int cell;

  if (regu == NULL)
    {
      return -1;
    }

  /* A variable domain must not be baked into a program.  An arithmetic node the compiler left variable is declined
   * (expr_arith_exec_domain ()).  Any other node still variable here leaves its type to its value: the fetch path
   * reads it. */
  if (regu->domain != NULL && TP_DOMAIN_TYPE (regu->domain) == DB_TYPE_VARIABLE && regu->type != TYPE_INARITH
      && regu->type != TYPE_OUTARITH)
    {
      return expr_emit_fetch (bctx, regu, compiled_something);
    }

  /* A COLLATE modifier flags the node: the interpreted path then does not cast it but re-labels the value's
   * codeset/collation with the domain's (the epilogue of fetch_peek_dbval_slow ()).  A leaf takes the fetch path,
   * which does that itself; an arithmetic node gets a relabel step after its own (expr_compile_node_arith). */
  if (REGU_VARIABLE_IS_FLAGED (regu, REGU_VARIABLE_APPLY_COLLATION) && regu->type != TYPE_INARITH
      && regu->type != TYPE_OUTARITH)
    {
      return expr_emit_fetch (bctx, regu, compiled_something);
    }

  if (expr_regu_converts (&bctx->env, regu))
    {
      /* CBRD-27583: the fetch path converts a regu's value into the domain its consumer wants, in the regu's holder */
      return expr_emit_fetch (bctx, regu, compiled_something);
    }

  switch (regu->type)
    {
    case TYPE_CONSTANT:
      if (regu->xasl != NULL)
	{
	  /* a linked scalar subquery: the fetch EXECUTES the XASL before reading dbvalptr, so this is not a stable
	   * cell but a step through the fetch path */
	  return expr_emit_fetch (bctx, regu, compiled_something);
	}
      /* stable pointer; zero per-row cost */
      cell = expr_cse_find (bctx, regu->value.dbvalptr, -1, -1, -1, -1);
      if (cell < 0)
	{
	  cell = expr_new_cell (bctx, regu->value.dbvalptr, EXPR_CSRC_VALUE, regu, -1);
	  if (cell >= 0)
	    {
	      expr_cse_add (bctx, regu->value.dbvalptr, -1, -1, -1, -1, cell, 0);
	    }
	}
      return cell;

    case TYPE_DBVAL:
      {
	bool shareable = expr_literal_shareable (&regu->value.dbval);

	cell = expr_cse_find (bctx, &regu->value.dbval, -1, -1, -1, -1);
	if (cell < 0 && shareable)
	  {
	    /* the same value already wired for another occurrence of the literal */
	    cell = expr_cse_find_literal (bctx, &regu->value.dbval);
	  }
	if (cell < 0)
	  {
	    cell = expr_new_cell (bctx, &regu->value.dbval, EXPR_CSRC_LITERAL, regu, -1);
	    if (cell >= 0)
	      {
		bctx->cell_fixed[cell] = EXPR_CELL_LITERAL;
		expr_cse_add (bctx, &regu->value.dbval, -1, -1, -1, -1, cell, 0);
		if (shareable)
		  {
		    expr_cse_add (bctx, &regu->value.dbval, EXPR_CSE_LITERAL, -1, -1, -1, cell, 0);
		  }
	      }
	  }
	return cell;
      }

    case TYPE_POS_VALUE:
      {
	/* host variable: the value array address may differ per request, so publish it
	 * through a tiny step instead of wiring the address */
	EXPR_STEP *step;

	/* the value this execution binds */
	const int vidx = expr_pos_value_index (bctx, regu);

	if (vidx < 0)
	  {
	    return -1;
	  }
	cell = expr_cse_find (bctx, NULL, TYPE_POS_VALUE, vidx, -1, -1);
	if (cell >= 0)
	  {
	    return cell;
	  }
	step = expr_new_step_with_cell (bctx, EXPR_KID_hostvar, &cell);
	if (step == NULL)
	  {
	    return -1;
	  }
	step->aux = vidx;
	step->regu = regu;
	step->domain = NULL;
	step->out = NULL;
	step->arg1p = NULL;
	/* stash the cell index in a parallel array via cse -- only for a publish that runs once per execution.  Inside a
	 * branch (a try operand, which keeps its CSE entries, or a CASE arm) the publish runs only when that range runs,
	 * so it does not reach a use of the same position in another range: a WHERE distributed into
	 * (a = 1 OR YEAR (CAST (? AS DATE)) > c) AND (b = 2 OR YEAR (CAST (? AS DATE)) > c) would read the cell of the
	 * first copy in rows where only the second one runs (CBRD-28748).  Each such range publishes its own. */
	if (bctx->in_branch == 0)
	  {
	    expr_cse_add (bctx, NULL, TYPE_POS_VALUE, vidx, -1, -1, cell, 0);
	  }
	/* the bound value array is fixed for a whole execution: publish once per
	 * execution, not per row */
	bctx->step_exec_prologue[step - bctx->steps] = (bctx->in_branch == 0);
	/* inside a branch the publish is a row step of that branch: a consumer must not be
	 * hoisted above it */
	bctx->cell_fixed[cell] = (bctx->in_branch == 0) ? EXPR_CELL_EXEC : EXPR_CELL_ROW;
	return cell;
      }

    case TYPE_ATTR_ID:
    case TYPE_POSITION:
      {
	/* leaf through the regular fetch path (TODO: compile the leaf fetch itself) */
	EXPR_STEP *step;

	cell = expr_cse_find (bctx, regu, -1, -1, -1, -1);
	if (cell >= 0)
	  {
	    return cell;
	  }
	step = expr_new_step_with_cell (bctx, EXPR_KID_leaf_fetch, &cell);
	if (step == NULL)
	  {
	    return -1;
	  }
	step->regu = regu;
	expr_cse_add (bctx, regu, -1, -1, -1, -1, cell, bctx->cur_guard);
	*compiled_something = true;	/* a shared leaf is already a win */
	return cell;
      }

    case TYPE_INARITH:
    case TYPE_OUTARITH:
      {
	ARITH_TYPE *arith = regu->value.arithptr;
	EXPR_STEP *step;
	int kernel;
	DB_TYPE rtype;
	int c1, c2;

	/* the node's compiled domain; NULL where it leaves its type to the values */
	TP_DOMAIN *const exec_domain = expr_arith_exec_domain (bctx, regu);

	if (arith == NULL)
	  {
	    return -1;
	  }
	if (arith->pred != NULL && arith->opcode != T_CASE && arith->opcode != T_IF && arith->opcode != T_DECODE
	    && arith->opcode != T_PREDICATE)
	  {
	    return -1;
	  }
	if (exec_domain == NULL || TP_DOMAIN_COLLATION_FLAG (exec_domain) != TP_DOMAIN_COLL_NORMAL)
	  {
	    /* a node whose type or collation the values give: no kernel, the generic step's node protocol computes
	     * it on the row as the interpreter does */
	    return expr_compile_generic (bctx, regu, NULL, compiled_something);
	  }

	rtype = TP_DOMAIN_TYPE (exec_domain);

	if (arith->opcode == T_CASE || arith->opcode == T_IF || arith->opcode == T_DECODE
	    || arith->opcode == T_PREDICATE)
	  {
	    EXPR_PRED *cpred;

	    if (arith->pred == NULL)
	      {
		return -1;
	      }
	    cell = expr_cse_find (bctx, regu, -2, -1, -1, -1);
	    if (cell >= 0)
	      {
		return cell;
	      }

	    if (arith->opcode == T_PREDICATE)
	      {
		cpred = expr_compile_pred (bctx, arith->pred, compiled_something);
		if (cpred == NULL)
		  {
		    return -1;
		  }
		/* an INTEGER result needs no trailing auto-cast (verified no-op) */
		step =
		  expr_new_step_with_cell (bctx,
					   (rtype == DB_TYPE_INTEGER) ? EXPR_KID_predicate : EXPR_KID_predicate_cast,
					   &cell);
		if (step == NULL)
		  {
		    expr_pred_free (cpred);
		    return -1;
		  }
		step->level = bctx->pred_level;	/* the predicate's nodes are entered by the step */
		step->pred = cpred;
		step->out = (DB_VALUE *) 1;
		bctx->n_slots++;
		step->domain = (rtype == DB_TYPE_INTEGER) ? NULL : exec_domain;
		step->regu = regu;
		expr_cse_add (bctx, regu, -2, -1, -1, -1, cell, bctx->cur_guard);
		*compiled_something = true;
		return cell;
	      }

	    /* T_CASE / T_IF / T_DECODE compile to a branch test that falls through into the THEN
	     * steps or jumps to the ELSE steps, each branch ending with a publisher of its value
	     * into the node's cell; a CASE nested inside a branch is still rejected (kept from
	     * v1).  The predicate compiles FIRST, outside the branches -- eval_pred () also
	     * evaluates it unconditionally. */
	    {
	      DB_TYPE t1, t2;
	      EXPR_STEP *test, *pub_t, *jmp, *pub_f;
	      int pub_kernel;
	      TP_DOMAIN *pub_domain;
	      bool pub_owns_slot;
	      int c1b, c2b, cse_mark, pub_t_idx;

	      if (bctx->in_branch > 0)
		{
		  return expr_compile_generic (bctx, regu, exec_domain, compiled_something);
		}

	      cpred = expr_compile_pred (bctx, arith->pred, compiled_something);
	      if (cpred == NULL)
		{
		  return -1;
		}

	      t1 = expr_node_type (bctx, arith->leftptr);
	      t2 = expr_node_type (bctx, arith->rightptr);
	      if (t1 == rtype && t2 == rtype
		  && (rtype == DB_TYPE_INTEGER || rtype == DB_TYPE_BIGINT || rtype == DB_TYPE_DOUBLE))
		{
		  /* pure pointer select; the interpreted tp_value_auto_cast () is a
		   * verified no-op for a same-type non-parameterized domain */
		  pub_kernel = EXPR_KID_case_pub_select;
		  pub_domain = NULL;
		  pub_owns_slot = false;
		}
	      else
		{
		  pub_kernel = EXPR_KID_case_pub_cast;
		  pub_domain = exec_domain;
		  pub_owns_slot = true;
		}

	      /* the branch test owns the predicate; on a failure below the root rewind frees it */
	      test = expr_new_step_with_cell (bctx, EXPR_KID_case_branch, &cell);
	      if (test == NULL)
		{
		  expr_pred_free (cpred);
		  return -1;
		}
	      test->level = bctx->pred_level;	/* the predicate's nodes are entered by the test */
	      test->pred = cpred;
	      test->regu = regu;

	      bctx->in_branch++;
	      cse_mark = bctx->n_cse;
	      c1b = expr_compile_node (bctx, arith->leftptr, compiled_something);
	      pub_t = (c1b >= 0) ? expr_new_step (bctx, pub_kernel, cell) : NULL;
	      jmp = (pub_t != NULL) ? expr_new_step (bctx, EXPR_KID_jump, cell) : NULL;
	      bctx->n_cse = cse_mark;
	      if (jmp == NULL)
		{
		  bctx->in_branch--;
		  return -1;
		}
	      pub_t_idx = (int) (pub_t - bctx->steps);
	      pub_t->arg1p = EXPR_ARG_ENCODE (c1b);
	      pub_t->domain = pub_domain;
	      pub_t->regu = regu;
	      if (pub_owns_slot)
		{
		  pub_t->out = (DB_VALUE *) 1;
		  bctx->n_slots++;
		}
	      test->jump_to = bctx->n_steps;	/* the ELSE side starts here */

	      c2b = expr_compile_node (bctx, arith->rightptr, compiled_something);
	      pub_f = (c2b >= 0) ? expr_new_step (bctx, pub_kernel, cell) : NULL;
	      bctx->n_cse = cse_mark;
	      bctx->in_branch--;
	      if (pub_f == NULL)
		{
		  return -1;
		}
	      pub_f->arg1p = EXPR_ARG_ENCODE (c2b);
	      pub_f->domain = pub_domain;
	      pub_f->regu = regu;
	      pub_f->aux = 1;	/* the ELSE operand's converter (EXPR_KID_case_pub_cast) */
	      if (pub_owns_slot)
		{
		  pub_f->alias_of = pub_t_idx;	/* writes the THEN publisher's slot */
		}
	      jmp->jump_to = bctx->n_steps;	/* END: the step after the ELSE publisher */

	      expr_cse_add (bctx, regu, -2, -1, -1, -1, cell, bctx->cur_guard);
	      *compiled_something = true;
	      return cell;
	    }
	  }

	if (arith->opcode == T_NVL || arith->opcode == T_IFNULL || arith->opcode == T_COALESCE)
	  {
	    /* T_NVL / T_IFNULL / T_COALESCE share one interpreted block */
	    DB_TYPE t1, t2;
	    int r_start, r_cse, r_nodes, guard, saved_guard;
	    bool lazy;

	    /* the pointer-select is only transparent when both branches already carry
	     * the result domain's type AND that type is non-parameterized (the
	     * interpreted tp_value_cast () is then a verified no-op); a parameterized
	     * type (NUMERIC precision, CHAR length) could still be transformed */
	    t1 = expr_node_type (bctx, arith->leftptr);
	    t2 = expr_node_type (bctx, arith->rightptr);
	    if (t1 != rtype || t2 != rtype
		|| (rtype != DB_TYPE_INTEGER && rtype != DB_TYPE_BIGINT && rtype != DB_TYPE_DOUBLE))
	      {
		return expr_compile_generic (bctx, regu, exec_domain, compiled_something);
	      }

	    c1 = expr_compile_node (bctx, arith->leftptr, compiled_something);
	    if (c1 < 0)
	      {
		return -1;
	      }
	    /* the interpreted arm fetches the right operand only for a NULL left one: when
	     * its steps can fail they become a region the lazy kernel runs on that condition */
	    r_start = bctx->n_steps;
	    r_cse = bctx->n_cse;
	    r_nodes = bctx->n_node_cells;
	    guard = expr_rhs_begin (bctx, c1, EXPR_GUARD_LHS_NULL, &saved_guard);
	    if (guard < 0)
	      {
		return -1;
	      }
	    c2 = expr_compile_node (bctx, arith->rightptr, compiled_something);
	    lazy = expr_steps_fallible (bctx, r_start);
	    expr_rhs_end (bctx, saved_guard, guard, r_cse, r_nodes, lazy);
	    if (c2 < 0)
	      {
		return -1;
	      }

	    cell = expr_cse_find (bctx, NULL, T_NVL, c1, c2, -1);
	    if (cell >= 0)
	      {
		return cell;
	      }
	    step = expr_new_step_with_cell (bctx, EXPR_KID_nvl, &cell);
	    if (step == NULL)
	      {
		return -1;
	      }
	    step->arg1p = EXPR_ARG_ENCODE (c1);
	    step->arg2p = EXPR_ARG_ENCODE (c2);
	    step->regu = regu;
	    if (lazy)
	      {
		/* a non-NULL left operand IS the result: publish it and jump past the node */
		int node_idx = (int) (step - bctx->steps);
		EXPR_STEP *check = expr_build_insert_step (bctx, r_start, EXPR_KID_jump_notnull_nvl, cell);

		if (check == NULL)
		  {
		    return -1;
		  }
		check->arg1p = EXPR_ARG_ENCODE (c1);
		check->jump_to = node_idx + 2;	/* the node moved to node_idx + 1 */
	      }
	    expr_cse_add (bctx, NULL, T_NVL, c1, c2, -1, cell, bctx->cur_guard);
	    *compiled_something = true;
	    return cell;
	  }

	if (arith->opcode == T_EXTRACT)
	  {
	    /* fixed-type operand with a compile-time field and an INTEGER result;
	     * kernel is picked by the operand type.  TZ/LTZ variants and string
	     * operands keep the interpreted path (tz conversion + parse errors). */
	    int extract_kernel = EXPR_KID_NONE;
	    DB_TYPE opnd_type;
	    MISC_OPERAND f = arith->misc_operand;
	    bool date_field = (f == YEAR || f == MONTH || f == DAY);
	    bool time_field = (f == HOUR || f == MINUTE || f == SECOND);

	    if (rtype != DB_TYPE_INTEGER || arith->rightptr == NULL)
	      {
		return expr_compile_generic (bctx, regu, exec_domain, compiled_something);
	      }
	    opnd_type = expr_node_type (bctx, arith->rightptr);
	    switch (opnd_type)
	      {
	      case DB_TYPE_DATE:
		extract_kernel = date_field ? EXPR_KID_extract_date : EXPR_KID_NONE;
		break;
	      case DB_TYPE_TIME:
		extract_kernel = time_field ? EXPR_KID_extract_time : EXPR_KID_NONE;
		break;
	      case DB_TYPE_DATETIME:
		extract_kernel = (date_field || time_field
				  || f == MILLISECOND) ? EXPR_KID_extract_datetime : EXPR_KID_NONE;
		break;
	      case DB_TYPE_TIMESTAMP:
		/* which half of the session decode the field comes from is fixed here */
		extract_kernel = date_field ? EXPR_KID_extract_timestamp_date
		  : time_field ? EXPR_KID_extract_timestamp_time : EXPR_KID_NONE;
		break;
	      default:
		break;
	      }
	    if (extract_kernel == EXPR_KID_NONE)
	      {
		return expr_compile_generic (bctx, regu, exec_domain, compiled_something);
	      }
	    c1 = expr_compile_node (bctx, arith->rightptr, compiled_something);
	    if (c1 < 0)
	      {
		return -1;
	      }
	    cell = expr_cse_find (bctx, NULL, T_EXTRACT, c1, (int) arith->misc_operand, -1);
	    if (cell >= 0)
	      {
		return cell;
	      }
	    step = expr_new_step_with_cell (bctx, extract_kernel, &cell);
	    if (step == NULL)
	      {
		return -1;
	      }
	    step->arg1p = EXPR_ARG_ENCODE (c1);
	    step->out = (DB_VALUE *) 1;
	    bctx->n_slots++;
	    step->aux = (int) arith->misc_operand;
	    step->regu = regu;
	    expr_step_hoist (bctx, step, cell, c1, -1, false);	/* extract (year from ?) */
	    expr_cse_add (bctx, NULL, T_EXTRACT, c1, (int) arith->misc_operand, -1, cell, bctx->cur_guard);
	    *compiled_something = true;
	    return cell;
	  }

	if (arith->opcode == T_NULLIF)
	  {
	    /* same-type comparable operands and a fixed result domain only; the
	     * interpreted domain-infer arm and cross-type coercion stay interpreted */
	    DB_TYPE t1 = expr_node_type (bctx, arith->leftptr);
	    DB_TYPE t2 = expr_node_type (bctx, arith->rightptr);
	    int r_start, r_cse, r_nodes, guard, saved_guard;
	    bool lazy;

	    if (exec_domain == NULL || t1 != t2 || t1 == DB_TYPE_UNKNOWN
		|| !(t1 == DB_TYPE_INTEGER || t1 == DB_TYPE_BIGINT || t1 == DB_TYPE_DOUBLE
		     || expr_pred_generic_cmp_type (t1)))
	      {
		return expr_compile_generic (bctx, regu, exec_domain, compiled_something);
	      }
	    c1 = expr_compile_node (bctx, arith->leftptr, compiled_something);
	    if (c1 < 0)
	      {
		return -1;
	      }
	    /* T_NULLIF shares the arithmetic fetch arm: the right operand is fetched only
	     * for a non-NULL left one (lazy region when its steps can fail) */
	    r_start = bctx->n_steps;
	    r_cse = bctx->n_cse;
	    r_nodes = bctx->n_node_cells;
	    guard = expr_rhs_begin (bctx, c1, EXPR_GUARD_LHS_NOT_NULL, &saved_guard);
	    if (guard < 0)
	      {
		return -1;
	      }
	    c2 = expr_compile_node (bctx, arith->rightptr, compiled_something);
	    lazy = expr_steps_fallible (bctx, r_start);
	    expr_rhs_end (bctx, saved_guard, guard, r_cse, r_nodes, lazy);
	    if (c2 < 0)
	      {
		return -1;
	      }
	    cell = expr_cse_find (bctx, expr_stream_domain (&bctx->env, exec_domain), T_NULLIF, c1, c2, -1);
	    if (cell >= 0)
	      {
		return cell;
	      }
	    step = expr_new_step_with_cell (bctx, EXPR_KID_nullif, &cell);
	    if (step == NULL)
	      {
		return -1;
	      }
	    step->arg1p = EXPR_ARG_ENCODE (c1);
	    step->arg2p = EXPR_ARG_ENCODE (c2);
	    step->out = (DB_VALUE *) 1;
	    bctx->n_slots++;
	    step->domain = exec_domain;
	    step->regu = regu;
	    if (lazy)
	      {
		/* a NULL left operand makes the node NULL: the check clears the node's slot
		 * (alias_of) and jumps past the node */
		int node_idx = (int) (step - bctx->steps);
		EXPR_STEP *check = expr_build_insert_step (bctx, r_start, EXPR_KID_jump_null_nullif, cell);

		if (check == NULL)
		  {
		    return -1;
		  }
		check->arg1p = EXPR_ARG_ENCODE (c1);
		check->alias_of = node_idx + 1;
		check->jump_to = node_idx + 2;
	      }
	    expr_cse_add (bctx, expr_stream_domain (&bctx->env, exec_domain), T_NULLIF, c1, c2, -1, cell,
			  bctx->cur_guard);
	    *compiled_something = true;
	    return cell;
	  }

	if (arith->opcode == T_CAST || arith->opcode == T_CAST_WRAP)
	  {
	    /* T_CAST_WRAP is the cast the parser wraps an operand in -- a CASE arm typed by the
	     * CASE ("CASE WHEN c THEN a + 1 ELSE ? END" is DOUBLE when the parser cannot type the
	     * other arm, so the arm is CAST_WRAP (a + 1 AS DOUBLE)), an operand widened to its
	     * operator's type.  The interpreted path coerces it exactly as the explicit CAST, with
	     * the forced cast, unless the node is STRICT_TYPE_CAST-flagged: then the plain cast
	     * (fetch_cast_operand's force argument).  The two kernels are those two casts; the
	     * CSE key tells them apart, a forced wrap shares the explicit CAST's. */
	    const bool force = !REGU_VARIABLE_IS_FLAGED (regu, REGU_VARIABLE_STRICT_TYPE_CAST)
	      || arith->opcode != T_CAST_WRAP;
	    const int cse_op = force ? T_CAST : T_CAST_WRAP;

	    c1 = expr_compile_node (bctx, arith->rightptr, compiled_something);
	    if (c1 < 0)
	      {
		return -1;
	      }
	    cell = expr_cse_find (bctx, expr_stream_domain (&bctx->env, exec_domain), cse_op, c1, -1, -1);
	    if (cell >= 0)
	      {
		return cell;
	      }
	    const DB_TYPE src_type = expr_node_type (bctx, arith->rightptr);
	    int kernel = force ? EXPR_KID_cast : EXPR_KID_cast_strict;
	    if (exec_domain != NULL && expr_cast_is_integer_varchar (src_type, exec_domain))
	      {
		kernel = src_type == DB_TYPE_INTEGER ? EXPR_KID_cast_int_varchar : EXPR_KID_cast_bigint_varchar;
	      }
	    step = expr_new_step_with_cell (bctx, kernel, &cell);
	    if (step == NULL)
	      {
		return -1;
	      }
	    step->arg1p = EXPR_ARG_ENCODE (c1);
	    step->domain = exec_domain;
	    step->regu = regu;
	    step->out = (DB_VALUE *) 1;	/* needs an owned slot; materialized later */
	    bctx->n_slots++;
	    expr_step_hoist (bctx, step, cell, c1, -1, true);	/* cast (? as int), cast ('1' as int) */
	    expr_cse_add (bctx, expr_stream_domain (&bctx->env, exec_domain), cse_op, c1, -1, -1, cell,
			  bctx->cur_guard);
	    *compiled_something = true;
	    return cell;
	  }

	/* The operand coercion the node found at unpack: the kernels below are the direct number
	 * operator.  A pair the rule converts (a division of two integers under
	 * oracle_compat_number_behavior) has its operands converted at their regus by generation;
	 * the ARITH rule converts neither of two numbers of a NUMERIC mix (domain_arith_rule), and the
	 * number operator coerces the integer side itself (qdata_number_numeric) -- which is what
	 * expr_k_coerce_numeric mirrors below. */
	DOMAIN_ARITH number_plan;

	if (!expr_arith_number_plan (bctx, arith, &number_plan))
	  {
	    return expr_compile_generic (bctx, regu, exec_domain, compiled_something);
	  }
	const DOMAIN_ARITH *const plan = &number_plan;

	/* The kernel is the typed operator of the plan's number type: the type qdata_number_operator
	 * reads both operands as and computes in.  The interpreted path computes in that type and
	 * coerces the value to the node's domain afterwards (qdata_arith_dbval's tail,
	 * qdata_coerce_result_to_domain); the kernel's epilogue is that coercion, and it is kept
	 * whenever the domain is not what the kernel already produces -- a NUMERIC's precision and
	 * scale, or a domain wider than the operation's type.  Today the parser gives a fixed node
	 * the operation's own type (a wider consumer gets a T_CAST_WRAP around the node, compiled
	 * above) and a variable node is declined (expr_arith_exec_domain), so the second case is
	 * the mirror kept for a plan that names a
	 * narrower type than the node's domain, not a path a statement reaches today.  A domain
	 * that is not a number is declined: the arithmetic kernels' slots never own heap memory
	 * (they skip the per-row clear), which a coercion into a string domain would break.  A node
	 * without a converter (its value needs none) is declined too: the epilogue only converts. */
	const DB_TYPE ktype = plan->type;
	const bool coerce_result = (ktype == DB_TYPE_NUMERIC || ktype != rtype);
	TP_DOMAIN *const result_domain = coerce_result ? exec_domain : NULL;

	if (coerce_result && (!TP_IS_NUMERIC_TYPE (rtype)
			      || tp_value_find_converter (ktype, exec_domain, DOMAIN_CONVERT_IMPLICIT) == NULL))
	  {
	    return expr_compile_generic (bctx, regu, exec_domain, compiled_something);
	  }

	/* reject an unsupported (opcode, kernel type) pair before compiling the operands */
	if (expr_arith_kernel (arith->opcode, ktype) == EXPR_KID_NONE)
	  {
	    return expr_compile_generic (bctx, regu, exec_domain, compiled_something);
	  }

	/* T_ADD over a char/bit result domain is really a string concatenation when
	 * oracle_style_empty_string is on -- captured once here instead of per row */
	if (arith->opcode == T_ADD && prm_get_bool_value (PRM_ID_ORACLE_STYLE_EMPTY_STRING)
	    && QSTR_IS_ANY_CHAR_OR_BIT (rtype))
	  {
	    return expr_compile_generic (bctx, regu, exec_domain, compiled_something);
	  }

	/* Operands whose compile-time type differs from the kernel type get a per-row
	 * coercion step (mirror of the qdata tmp coercion) -- NUMERIC only; other mixes are
	 * left to the interpreted path.  Only a SHORT/INTEGER/BIGINT side may mix with
	 * NUMERIC (float/double operands take the double path in the interpreted helpers).
	 * Every operator coerces the integer side (qdata_number_numeric ()), decided here,
	 * before any step is emitted. */
	{
	  DB_TYPE t1 = expr_node_type (bctx, arith->leftptr);
	  DB_TYPE t2 = expr_node_type (bctx, arith->rightptr);
	  bool lazy;
	  int r_start, r_cse, r_nodes, guard, saved_guard;

	  if (ktype == DB_TYPE_NUMERIC)
	    {
	      if ((t1 != DB_TYPE_NUMERIC && t1 != DB_TYPE_SHORT && t1 != DB_TYPE_INTEGER && t1 != DB_TYPE_BIGINT)
		  || (t2 != DB_TYPE_NUMERIC && t2 != DB_TYPE_SHORT && t2 != DB_TYPE_INTEGER && t2 != DB_TYPE_BIGINT))
		{
		  return expr_compile_generic (bctx, regu, exec_domain, compiled_something);
		}
	    }
	  else if (t1 != ktype || t2 != ktype)
	    {
	      /* non-NUMERIC kernels require both operands to already be of the kernel
	       * type; the interpreted path would otherwise coerce per row */
	      return expr_compile_generic (bctx, regu, exec_domain, compiled_something);
	    }

	  c1 = expr_compile_node (bctx, arith->leftptr, compiled_something);
	  if (c1 < 0)
	    {
	      return -1;
	    }
	  if (ktype == DB_TYPE_NUMERIC && t1 != DB_TYPE_NUMERIC)
	    {
	      step = expr_new_step_with_cell (bctx, EXPR_KID_coerce_numeric, &cell);
	      if (step == NULL)
		{
		  return -1;
		}
	      step->arg1p = EXPR_ARG_ENCODE (c1);
	      step->out = (DB_VALUE *) 1;
	      bctx->n_slots++;
	      /* coercing cannot fail: run it once when the operand is fixed (a literal, a
	       * host variable, or anything computed from those alone) */
	      expr_step_hoist (bctx, step, cell, c1, -1, false);
	      c1 = cell;
	    }

	  /* fetch_peek_arith () fetches the right operand only when the left one is not NULL,
	   * so a right side that can fail is compiled into a region the lazy kernel runs on
	   * that condition; a right side that cannot fail stays in the main loop */
	  r_start = bctx->n_steps;
	  r_cse = bctx->n_cse;
	  r_nodes = bctx->n_node_cells;
	  guard = expr_rhs_begin (bctx, c1, EXPR_GUARD_LHS_NOT_NULL, &saved_guard);
	  if (guard < 0)
	    {
	      return -1;
	    }
	  c2 = expr_compile_node (bctx, arith->rightptr, compiled_something);
	  if (c2 >= 0 && ktype == DB_TYPE_NUMERIC && t2 != DB_TYPE_NUMERIC)
	    {
	      step = expr_new_step_with_cell (bctx, EXPR_KID_coerce_numeric, &cell);
	      if (step == NULL)
		{
		  c2 = -1;
		}
	      else
		{
		  step->arg1p = EXPR_ARG_ENCODE (c2);
		  step->out = (DB_VALUE *) 1;
		  bctx->n_slots++;
		  expr_step_hoist (bctx, step, cell, c2, -1, false);
		  c2 = cell;
		}
	    }
	  lazy = expr_steps_fallible (bctx, r_start);
	  expr_rhs_end (bctx, saved_guard, guard, r_cse, r_nodes, lazy);
	  if (c2 < 0)
	    {
	      return -1;
	    }

	  cell = expr_cse_find (bctx, NULL, arith->opcode, c1, c2, (int) rtype);
	  if (cell >= 0)
	    {
	      return cell;
	    }
	  if (!lazy && expr_arith_commutative (arith->opcode))
	    {
	      /* the operand-swapped twin, when both nodes evaluate both operands on every row */
	      cell = expr_cse_find_commuted (bctx, arith->opcode, c1, c2, (int) rtype);
	      if (cell >= 0
		  && (result_domain == NULL
		      || tp_domain_match (expr_cell_step_domain (bctx, cell), result_domain, TP_EXACT_MATCH)))
		{
		  return cell;
		}
	      cell = -1;
	    }
	  kernel = expr_arith_kernel (arith->opcode, ktype);
	  step = expr_new_step_with_cell (bctx, kernel, &cell);
	  if (step == NULL)
	    {
	      return -1;
	    }
	  step->arg1p = EXPR_ARG_ENCODE (c1);
	  step->arg2p = EXPR_ARG_ENCODE (c2);
	  /* the trailing coercion is a verified no-op for a non-parameterized result domain
	   * whose type the kernel already produces (tp_value_cast_internal returns straight
	   * away when desired_type == original_type, !is_parameterized and src == dest), so
	   * skip the call; a wider domain and the parameterized NUMERIC (precision/scale) keep it */
	  step->domain = result_domain;
	  step->regu = regu;
	  /* CBRD-27583: the node's converter of its value into its domain, for the domain the step coerces into */
	  step->result_conv = NULL;
	  if (result_domain != NULL)
	    {
	      /* CBRD-27583: a step coerces into its node's domain type, by the node's converter (bound with the
	       * program from step->regu) */
	      assert (TP_DOMAIN_TYPE (result_domain) == TP_DOMAIN_TYPE (arith->domain));
	      step->node_conv = true;
	    }
	  step->out = (DB_VALUE *) 1;	/* owned slot */
	  bctx->n_slots++;
	  if (!lazy)
	    {
	      /* both operands fixed -> the node is: "? * 2", "1 - 0.05".  A lazy node stays in
	       * the row loop: its NULL check is a row step aliased to this slot, and the right
	       * side it skips must not be computed unconditionally. */
	      expr_step_hoist (bctx, step, cell, c1, c2, true);
	    }
	  if (lazy)
	    {
	      /* fetch_peek_arith () fetches the right operand only for a non-NULL left one: the
	       * check before the right operand's steps makes the node NULL (through the node's
	       * slot, alias_of) and jumps past it when the left one is NULL */
	      int node_idx = (int) (step - bctx->steps);
	      EXPR_STEP *check = expr_build_insert_step (bctx, r_start, EXPR_KID_jump_null_arith, cell);

	      if (check == NULL)
		{
		  return -1;
		}
	      check->arg1p = EXPR_ARG_ENCODE (c1);
	      check->alias_of = node_idx + 1;	/* the node moved to node_idx + 1 */
	      check->jump_to = node_idx + 2;
	    }
	  expr_cse_add (bctx, NULL, arith->opcode, c1, c2, (int) rtype, cell, bctx->cur_guard);
	  if (!lazy && expr_arith_commutative (arith->opcode) && bctx->n_cse > 0
	      && bctx->cse[bctx->n_cse - 1].cell == cell)
	    {
	      bctx->cse[bctx->n_cse - 1].commutable = true;
	    }
	  *compiled_something = true;
	  return cell;
	}
      }

    default:
      /* a function, a list position, an OID, ORDERBY_NUM, ...: the fetch path evaluates it */
      return expr_emit_fetch (bctx, regu, compiled_something);
    }
}

/* free predicate trees still owned by the build context (compilation abandoned before
 * the steps were handed over to a program) */
static void
expr_build_free_preds (EXPR_BUILD_CTX * bctx)
{
  int i;

  for (i = 0; i < bctx->n_steps; i++)
    {
      expr_pred_free ((EXPR_PRED *) bctx->steps[i].pred);
      bctx->steps[i].pred = NULL;
      /* a nested-program step holds a reference of its own, apart from the nest memo's (expr_compile_nested ()):
       * give it back as expr_build_rewind () does, or the program leaks on every abandoned compile (CBRD-28748) */
      if (bctx->steps[i].kernel_id == EXPR_KID_nested_prog)
	{
	  expr_prog_free ((EXPR_PROG *) bctx->steps[i].fn);
	  bctx->steps[i].fn = NULL;
	}
    }
}

/* The tree's pointers into this process, which the compiler does not keep -- it records the leaf's type and
 * operator and the term it compiled: a comparison leaf's (type, operator) kernel, bound so the row makes one indirect
 * call instead of testing the type and then the operator, and the term's decided comparison; a fetched side's
 * holder; a pinned right side.  Runs on every compiled tree, with or without an operand program. */
static void
expr_pred_bind (EXPR_PRED * pred)
{
  int i;

  if (pred == NULL)
    {
      return;
    }
  expr_pred_bind (pred->lhs);
  expr_pred_bind (pred->rhs);
  for (i = 0; pred->kids != NULL && i < pred->n_kids; i++)
    {
      expr_pred_bind (pred->kids[i]);
    }
#if defined (SERVER_MODE) || defined (SA_MODE)
  if (pred->kind == EXPR_PRED_COMP || pred->kind == EXPR_PRED_COMP_TORDER || pred->kind == EXPR_PRED_COMP_FETCH)
    {
      const PRED_EXPR *term = (const PRED_EXPR *) pred->fetch_src;

      pred->eval = expr_pred_cmp_leaf (pred->fast_type, pred->rel_op);
      pred->compare = (term != NULL) ? term->pe.m_eval_term.et.et_comp.compare : NULL;
    }
#endif
  if (pred->kind == EXPR_PRED_COMP_FETCH)
    {
      /* a side not compiled is fetched per row into its holder (expr_scan_side_fetch) */
      if (!pred->lhs_compiled)
	{
	  pred->arg1p = &pred->fetched1;
	}
      if (!pred->rhs_compiled)
	{
	  pred->arg2p = &pred->fetched2;
	}
      if (pred->rhs_pinned)
	{
	  pred->fetched2 = &pred->pinned_rhs;
	}
    }
}

/* the build-order step indexes of a scan-filter leaf's operand regions, translated into the program's layout (remap) */
static void
expr_pred_layout (EXPR_PRED * pred, const int *remap)
{
  int i;

  if (pred == NULL)
    {
      return;
    }
  expr_pred_layout (pred->lhs, remap);
  expr_pred_layout (pred->rhs, remap);
  for (i = 0; pred->kids != NULL && i < pred->n_kids; i++)
    {
      expr_pred_layout (pred->kids[i], remap);
    }
  if (pred->kind == EXPR_PRED_COMP_FETCH)
    {
      if (pred->lhs_compiled && pred->lhs_n > 0)
	{
	  pred->lhs_start = remap[pred->lhs_start];
	}
      if (pred->rhs_compiled && pred->rhs_n > 0)
	{
	  pred->rhs_start = remap[pred->rhs_start];
	}
    }
}

/* decode the 1-based argument-cell indexes recorded during predicate compilation into the program's cells */
static void
expr_pred_materialize (EXPR_PRED * pred, EXPR_PROG * prog)
{
  int i;

  if (pred == NULL)
    {
      return;
    }
  expr_pred_materialize (pred->lhs, prog);
  expr_pred_materialize (pred->rhs, prog);
  for (i = 0; pred->kids != NULL && i < pred->n_kids; i++)
    {
      expr_pred_materialize (pred->kids[i], prog);
    }
  if (pred->kind == EXPR_PRED_COMP_FETCH)
    {
      /* a fetched side keeps its holder address; only a compiled side carries an index */
      if (pred->lhs_compiled)
	{
	  pred->arg1p = &prog->cells[(intptr_t) pred->arg1p - 1];
	}
      if (pred->rhs_compiled)
	{
	  pred->arg2p = &prog->cells[(intptr_t) pred->arg2p - 1];
	}
      return;
    }
  if (pred->arg1p != NULL)
    {
      pred->arg1p = &prog->cells[(intptr_t) pred->arg1p - 1];
    }
  if (pred->arg2p != NULL)
    {
      pred->arg2p = &prog->cells[(intptr_t) pred->arg2p - 1];
    }
  if (pred->arg3p != NULL)
    {
      pred->arg3p = &prog->cells[(intptr_t) pred->arg3p - 1];
    }
}

/* wrap an uncompilable root in a fallback step so the list program stays complete */
static int
expr_emit_fallback (EXPR_BUILD_CTX * bctx, REGU_VARIABLE * regu)
{
  EXPR_STEP *step;
  int cell;

  step = expr_new_step_with_cell (bctx, EXPR_KID_fallback, &cell);
  if (step == NULL)
    {
      return -1;
    }
  step->regu = regu;
  return cell;
}

EXPR_PROG *
expr_prog_compile (cubthread::entry * thread_p, regu_variable_list_node * list, val_descr * vd)
{
  REGU_VARIABLE *roots[EXPR_MAX_STEPS];
  regu_variable_list_node *node;
  int n = 0;

  for (node = list; node != NULL; node = node->next)
    {
      if (n >= EXPR_MAX_STEPS)
	{
	  return NULL;
	}
      roots[n++] = &node->value;
    }
  return expr_prog_compile_roots (thread_p, roots, n, vd, true, false, false, NULL, NULL);
}

/* the address cell i reads, bound from the source the compiler recorded; NULL for a cell a step publishes.
 * share_pred: the scan's compiled data filter whose result slots EXPR_CSRC_SHARE cells read */
static DB_VALUE *
expr_cell_source_addr (const EXPR_PROG * prog, int i, const EXPR_PRED * share_pred)
{
  switch (prog->cell_src[i])
    {
    case EXPR_CSRC_LITERAL:
      return &prog->cell_regu[i]->value.dbval;
    case EXPR_CSRC_VALUE:
      return prog->cell_regu[i]->value.dbvalptr;
    case EXPR_CSRC_SHARE:
      assert (share_pred != NULL && prog->cell_share[i] >= 0 && prog->cell_share[i] < share_pred->n_share);
      return (share_pred != NULL && prog->cell_share[i] < share_pred->n_share)
	? share_pred->share[prog->cell_share[i]].slot : NULL;
    default:
      return NULL;
    }
}

/* memory of a program or a predicate tree: the clone's when there is an arena */
static void *
expr_mem_alloc (struct shmem_arena *arena, size_t size)
{
#if defined (SERVER_MODE)
  if (arena != NULL)
    {
      return shmem_arena_extend (arena, size);
    }
#endif /* SERVER_MODE */
  assert (arena == NULL);
  return shmem_alloc_unlimited (SHMEM_ID_XCACHE_META, size);
}

/* A program's arrays for n_steps steps, n_cells cells, n_slots owned slots and n_roots roots: the steps zeroed, the
 * slots NULL.  NULL on allocation failure. */
static EXPR_PROG *
expr_prog_alloc (int n_steps, int n_cells, int n_slots, int n_roots, struct shmem_arena *arena)
{
  EXPR_PROG *prog;
  int i;

  prog = (EXPR_PROG *) expr_mem_alloc (arena, sizeof (EXPR_PROG));
  if (prog == NULL)
    {
      return NULL;
    }
  memset (prog, 0, sizeof (*prog));
  prog->refcount = 1;
  prog->in_clone = (arena != NULL);

  prog->n_steps = n_steps;
  prog->n_cells = n_cells;
  prog->n_slots = n_slots;
  prog->n_roots = n_roots;

  prog->steps = (EXPR_STEP *) expr_mem_alloc (arena, sizeof (EXPR_STEP) * MAX (1, prog->n_steps));
  prog->cells = (DB_VALUE **) expr_mem_alloc (arena, sizeof (DB_VALUE *) * MAX (1, prog->n_cells));
  prog->root_cells = (int *) expr_mem_alloc (arena, sizeof (int) * MAX (1, prog->n_roots));
  prog->cell_src = (unsigned char *) expr_mem_alloc (arena, sizeof (unsigned char) * MAX (1, prog->n_cells));
  prog->cell_regu = (REGU_VARIABLE **) expr_mem_alloc (arena, sizeof (REGU_VARIABLE *) * MAX (1, prog->n_cells));
  prog->cell_share = (short *) expr_mem_alloc (arena, sizeof (short) * MAX (1, prog->n_cells));

  /* A slot is exactly one cache line wide (asserted below) and every row writes both its
   * head (the domain word) and its tail (the need_clear byte), so a slot that straddles a
   * line boundary costs two lines per write.  malloc only guarantees 16-byte alignment, which leaves
   * three of every four placements straddling; align the array so each slot occupies one
   * line.  This also keeps a small slot array from sharing a line with another worker's
   * (each px worker compiles its own program).  cub_aligned_alloc () is the wrapper's aligned
   * allocation: like the malloc () calls around it, it carries the memory monitor's file/line
   * metadata in SERVER_MODE, so the slots show up in "cubrid memmon" with everything else the
   * program owns.  free () accepts the result, so the teardown path is unchanged. */
  static_assert (sizeof (DB_VALUE) == EXPR_CACHE_LINE, "slot alignment assumes one DB_VALUE per cache line");
  if (arena == NULL)
    {
      prog->slots =
#if defined (SERVER_MODE)
	(DB_VALUE *) shmem_heap_alloc_aligned_unlimited (SHMEM_ID_XCACHE_META, EXPR_CACHE_LINE,
							 sizeof (DB_VALUE) * MAX (1, prog->n_slots));
#else
	(DB_VALUE *) cub_aligned_alloc (EXPR_CACHE_LINE, sizeof (DB_VALUE) * MAX (1, prog->n_slots), __FILE__,
					__LINE__);
#endif
    }
  else
    {
      char *area = (char *) expr_mem_alloc (arena, sizeof (DB_VALUE) * MAX (1, prog->n_slots) + EXPR_CACHE_LINE);
      prog->slots = (area != NULL) ? (DB_VALUE *) PTR_ALIGN (area, EXPR_CACHE_LINE) : NULL;
    }
  if (prog->steps == NULL || prog->cells == NULL || prog->slots == NULL || prog->root_cells == NULL
      || prog->cell_src == NULL || prog->cell_regu == NULL || prog->cell_share == NULL)
    {
      /* neither array is initialized yet: the steps hold no valid pred pointers and the
       * slots are not DB_VALUEs, so expr_prog_free () must not walk either of them */
      prog->n_steps = 0;
      prog->n_slots = 0;
      expr_prog_free (prog);
      return NULL;
    }
  memset (prog->steps, 0, sizeof (EXPR_STEP) * MAX (1, prog->n_steps));
  for (i = 0; i < prog->n_slots; i++)
    {
      db_make_null (&prog->slots[i]);
    }
  return prog;
}

/* Bind a laid-out program to this process: kernel ids to their functions, a generic step's operator body and an
 * arithmetic step's node converter from its regu, the cells of literals, value-list slots and the scan filter's
 * result slots (share_pred) to their values, cell indexes to cell addresses, owned-slot markers to slots, and a
 * CASE's predicate trees likewise.  The program is laid out by expr_prog_finish () or read from an image
 * (expr_prog_image_unpack ()); nothing here decides. */
static void
expr_prog_materialize (EXPR_PROG * prog, const EXPR_PRED * share_pred)
{
  int i, slot_next = 0;

  /* stable addresses, bound from their sources; step-published cells start NULL */
  for (i = 0; i < prog->n_cells; i++)
    {
      prog->cells[i] = expr_cell_source_addr (prog, i, share_pred);
    }

  for (i = 0; i < prog->n_steps; i++)
    {
      EXPR_STEP *step = &prog->steps[i];

      assert (step->kernel_id > EXPR_KID_NONE && step->kernel_id < EXPR_KID_COUNT);
#if defined (SERVER_MODE) || defined (SA_MODE)
      step->kernel = expr_Kernels[step->kernel_id];
      if (step->kernel_id == EXPR_KID_generic)
	{
	  /* the opcode's body (fetch_arith_ops.c) */
	  step->fn = (void *) fetch_arith_op (step->regu->value.arithptr->opcode);
	}
      else if (step->node_conv)
	{
	  step->result_conv = step->regu->value.arithptr->result_conv;
	}
#endif

      /* argument cells were encoded 1-based (EXPR_ARG_ENCODE); NULL means unused */
      if (step->arg1p != NULL)
	{
	  step->arg1p = &prog->cells[(intptr_t) step->arg1p - 1];
	}
      if (step->arg2p != NULL)
	{
	  step->arg2p = &prog->cells[(intptr_t) step->arg2p - 1];
	}
      if (step->arg3p != NULL)
	{
	  step->arg3p = &prog->cells[(intptr_t) step->arg3p - 1];
	}
      if (step->arg4p != NULL)
	{
	  step->arg4p = &prog->cells[(intptr_t) step->arg4p - 1];
	}
      step->out_cell = &prog->cells[(intptr_t) step->out_cell];
      if (step->out != NULL)
	{
	  assert (slot_next < prog->n_slots);
	  step->out = &prog->slots[slot_next++];
	  /* a slot-owning step publishes the SAME address on every row -- CSE guarantees one
	   * producer per cell -- so the cell is wired here instead of in the kernel.  Only the
	   * pointer-select kernels (NVL, CASE without a cast, leaf fetch, host variable) keep a
	   * per-row publish, because the address they publish changes with the data. */
	  *step->out_cell = step->out;
	}
      if (step->pred != NULL)
	{
	  expr_pred_materialize ((EXPR_PRED *) step->pred, prog);
	  expr_pred_bind ((EXPR_PRED *) step->pred);
	}
    }
  /* a step that writes another step's slot (a lazy NULL check, a CASE's ELSE publisher)
   * takes that slot's address now that slots are assigned */
  for (i = 0; i < prog->n_steps; i++)
    {
      if (prog->steps[i].alias_of >= 0)
	{
	  prog->steps[i].out = prog->steps[prog->steps[i].alias_of].out;
	}
    }
}

/* Turn the build context into a program: allocate the arrays, lay the steps out as
 * [literal prologue][host-variable prologue][row steps], then bind it (expr_prog_materialize ()).  root_cells
 * lists the cell of each list element (n_roots may be 0 for a program that only serves
 * regions, e.g. a scan filter's operands); extra_pred is a caller-owned predicate tree
 * (NULL when none) whose cells and regions are resolved against this program as well.
 * NULL on allocation failure; the build context's predicate trees are then already freed. */
static EXPR_PROG *
expr_prog_finish (EXPR_BUILD_CTX * bctx, const int *root_cells, int n_roots, EXPR_PRED * extra_pred)
{
  EXPR_PROG *prog;
  int i, slot_next = 0;
  int remap[EXPR_MAX_STEPS];
  int remap_boundary[EXPR_MAX_STEPS];

  prog = expr_prog_alloc (bctx->n_steps, bctx->n_cells, bctx->n_slots, n_roots, NULL);
  if (prog == NULL)
    {
      expr_build_free_preds (bctx);
      return NULL;
    }
  prog->n_shared = bctx->n_shared;
  prog->share_gen = bctx->share_gen;

  for (i = 0; i < prog->n_cells; i++)
    {
      prog->cell_src[i] = bctx->cell_src[i];
      prog->cell_regu[i] = bctx->cell_regu[i];
      prog->cell_share[i] = bctx->cell_share[i];
    }
  if (prog->n_roots > 0)
    {
      memcpy (prog->root_cells, root_cells, sizeof (int) * prog->n_roots);
    }

  /* prologue steps first (literal-only inputs), then exec-prologue steps (host-variable
   * inputs, once per execution), then per-row steps -- hoisting cannot reorder a
   * dependency and every class keeps its relative order; remap records where every
   * build-time index landed so branch regions can be fixed up below */
  {

    prog->n_prologue = 0;
    prog->prologue_done = false;
    prog->n_exec_prologue = 0;
    prog->exec_stamp_valid = false;
    for (i = 0; i < bctx->n_steps; i++)
      {
	if (bctx->step_prologue[i])
	  {
	    remap[i] = prog->n_prologue;
	    prog->steps[prog->n_prologue++] = bctx->steps[i];
	  }
      }
    slot_next = prog->n_prologue;
    for (i = 0; i < bctx->n_steps; i++)
      {
	if (!bctx->step_prologue[i] && bctx->step_exec_prologue[i])
	  {
	    remap[i] = slot_next;
	    prog->steps[slot_next++] = bctx->steps[i];
	    prog->n_exec_prologue++;
	  }
      }
    for (i = 0; i < bctx->n_steps; i++)
      {
	if (!bctx->step_prologue[i] && !bctx->step_exec_prologue[i])
	  {
	    remap[i] = slot_next;
	    prog->steps[slot_next++] = bctx->steps[i];
	  }
      }

    /* Jump targets and slot aliases were build-order indexes.  An alias names a step and
     * follows it wherever the layout put it.  A jump target is a BOUNDARY of the row loop --
     * "continue before the step that was here" -- so when the step that was there has been
     * hoisted into a prologue, the row continues at the first step at or after that position
     * that is still in the row loop (or at the end): the remapped index of the hoisted step
     * itself lies before row_start, and jumping there would run the prologue again and loop
     * for ever ("a + (? + 1), (? - 1) * n": the lazy node's check jumps to the next root's
     * first step, the host-variable publish, which is an exec-prologue step). */
    {
      int next_row = prog->n_steps;

      for (i = bctx->n_steps - 1; i >= 0; i--)
	{
	  if (!bctx->step_prologue[i] && !bctx->step_exec_prologue[i])
	    {
	      next_row = remap[i];
	    }
	  remap_boundary[i] = next_row;
	}
    }
    prog->n_compute = 0;
    prog->max_level = 0;
    for (i = 0; i < prog->n_steps; i++)
      {
	EXPR_STEP *step = &prog->steps[i];

	prog->max_level = MAX (prog->max_level, step->level);

	if (step->jump_to >= 0)
	  {
	    step->jump_to = (step->jump_to >= bctx->n_steps) ? prog->n_steps : remap_boundary[step->jump_to];
	  }
	if (step->alias_of >= 0)
	  {
	    step->alias_of = remap[step->alias_of];
	  }
	if (step->kernel_id != EXPR_KID_leaf_fetch && step->kernel_id != EXPR_KID_hostvar
	    && step->kernel_id != EXPR_KID_fallback && step->kernel_id != EXPR_KID_jump
	    && step->kernel_id != EXPR_KID_jump_null_arith && step->kernel_id != EXPR_KID_jump_null_nullif
	    && step->kernel_id != EXPR_KID_jump_notnull_nvl && step->kernel_id != EXPR_KID_jump_skip_generic
	    && step->kernel_id != EXPR_KID_try_operand && step->kernel_id != EXPR_KID_fetch)
	  {
	    prog->n_compute++;
	  }
      }
  }
  /* the operand regions of a caller-owned predicate tree (a compiled scan filter) follow their steps */
  expr_pred_layout (extra_pred, remap);

  expr_prog_materialize (prog, bctx->share_pred);
#if !defined (NDEBUG)
  {
    int n_share_cells = 0;

    for (i = 0; i < prog->n_cells; i++)
      {
	/* bound from the recorded source: the address the compiler wired */
	assert (prog->cell_src[i] == EXPR_CSRC_STEP || prog->cells[i] == bctx->cells[i]);
	if (prog->cell_src[i] == EXPR_CSRC_SHARE)
	  {
	    n_share_cells++;
	  }
      }
    /* the image carries n_shared and its reader bounds it by the cells (expr_image_get_prog ()): one per cell that
     * reads a filter slot, whatever the build rewound on the way (expr_build_rewind ()) */
    assert (prog->n_shared == n_share_cells);
  }
#endif

  /* a predicate tree the caller owns (a compiled scan filter) resolves its cells against the same program */
  expr_pred_materialize (extra_pred, prog);

  return prog;
}

static EXPR_PROG *
expr_prog_compile_roots_impl (EXPR_BUILD_CTX * bctx, const EXPR_COMPILE_ENV * env, REGU_VARIABLE ** roots,
			      int in_roots, bool allow_fallback_roots, bool allow_wired_only, bool only_compute_roots,
			      int *root_idx_out, const void *share_spec, int force_nest_depth)
{
  EXPR_PROG *prog = NULL;
  bool compiled_something = false;
  bool side_effect_covered = false, side_effect_uncovered = false;
  int n_roots = 0, i;
  int root_cells[EXPR_MAX_STEPS];

  /* before any return: the caller ends the context (expr_build_ctx_end ()) whatever comes back */
  expr_build_ctx_begin (bctx, env);
  if (roots == NULL || in_roots <= 0 || in_roots > EXPR_MAX_STEPS)
    {
      return NULL;
    }

  bctx->force_nest_depth = force_nest_depth;
  expr_share_attach (bctx, share_spec);

  for (i = 0; i < in_roots; i++)
    {
      EXPR_BUILD_MARK mark;
      int cell;

      expr_build_mark (bctx, &mark);
      cell = expr_compile_node (bctx, roots[i], &compiled_something);
      if (cell < 0 && bctx->full && bctx->env.nest_memo == &bctx->own_memo
	  && roots[i] != NULL && (roots[i]->type == TYPE_INARITH || roots[i]->type == TYPE_OUTARITH))
	{
	  /* a table ran out at the root itself, where expr_compile_node () nests nothing (the root of a nested
	   * program must not nest itself again: that would be the same compile).  The root of a list is not that
	   * case, so an arithmetic root goes behind one step as a program of its own like any node below it (a
	   * leaf that finds the tables full has nothing to move out of them).  A chain deep on the
	   * left whose length is a multiple of the 64 levels a table takes ("(((a + 1) + 2) + ... + 64)") filled the
	   * table exactly at its root and was left to the interpreter, while 63 and 65 levels compiled. */
	  expr_build_rewind (bctx, &mark);
	  bctx->full = false;
	  /* the step takes the depth of the node it stands for (expr_step.level), and the row adds level - 1 frames
	   * around the nested program, which counts its own root as one (expr_k_nested_prog ()): the root is at depth
	   * 1, where expr_compile_node () compiled it, not at the 0 it has come back to */
	  assert (bctx->depth == 0);
	  bctx->depth = 1;
	  cell = expr_compile_nested (bctx, roots[i], &compiled_something);
	  bctx->depth = 0;
	}
      bctx->full = false;	/* a root the nesting could not save falls back below */

      if (cell >= 0 && only_compute_roots)
	{
	  /* Does a computing step publish this root's cell?  Looked up over the whole program,
	   * not just the steps this root emitted: a root that CSE resolved entirely to an
	   * earlier root's chain ("(a+1)*b" after "(a+1)*b+1") emits nothing of its own, yet
	   * its value is computed and sitting in a cell -- sending it back to the interpreter
	   * would recompute per row what the program already has. */
	  bool has_compute = false;
	  int j;

	  for (j = 0; j < bctx->n_steps; j++)
	    {
	      if ((intptr_t) bctx->steps[j].out_cell == cell && bctx->steps[j].kernel_id != EXPR_KID_leaf_fetch
		  && bctx->steps[j].kernel_id != EXPR_KID_hostvar)
		{
		  has_compute = true;
		  break;
		}
	    }
	  if (bctx->cell_shared[cell])
	    {
	      /* computed by the scan's data filter, read here through a wired cell */
	      has_compute = true;
	    }
	  if (!has_compute)
	    {
	      /* nothing computed: discard this root's steps and keep the consumer's
	       * interpreted per-root path (its CSE entries go too, so a later root
	       * cannot reference a cell no step publishes) */
	      cell = -1;
	    }
	}

      if (cell < 0)
	{
	  /* a rejected root leaves nothing behind: the steps its subtrees emitted before
	   * the rejection would otherwise be materialized against a cell no one reserved
	   * (the fallback below covers the whole root through the interpreter) */
	  expr_build_rewind (bctx, &mark);
	}

      if (cell < 0 && allow_fallback_roots)
	{
	  cell = expr_emit_fallback (bctx, roots[i]);
	  if (cell < 0)
	    {
	      expr_build_free_preds (bctx);
	      return NULL;	/* out of room; keep the interpreted path */
	    }
	}
      if (cell < 0)
	{
	  /* the consumer fetches this column itself, after every column the program computes */
	  side_effect_uncovered |= expr_regu_has_side_effect (roots[i]);
	  if (root_idx_out != NULL)
	    {
	      root_idx_out[i] = -1;
	    }
	  continue;
	}
      side_effect_covered |= expr_regu_has_side_effect (roots[i]);
      if (root_idx_out != NULL)
	{
	  root_idx_out[i] = n_roots;
	}
      root_cells[n_roots++] = cell;
    }

  if (n_roots == 0 || (!compiled_something && !allow_wired_only))
    {
      /* everything fell back or was excluded: the program would only add indirection */
      expr_build_free_preds (bctx);
      return NULL;
    }

  if (side_effect_covered && side_effect_uncovered)
    {
      /* a serial, a counter or a session variable on both sides of the line between the columns the
       * program computes and the one the consumer fetches afterwards: whatever their positions, the
       * interpreter's left-to-right order is the observable one, so the whole list keeps it
       * (expr_arith_side_effect ()).  A fallback step is in place and counts as covered. */
      expr_build_free_preds (bctx);
      return NULL;
    }

  return expr_prog_finish (bctx, root_cells, n_roots, NULL);
}

static EXPR_PROG *
expr_prog_compile_roots_ex (const EXPR_COMPILE_ENV * env, REGU_VARIABLE ** roots, int in_roots,
			    bool allow_fallback_roots, bool allow_wired_only, bool only_compute_roots,
			    int *root_idx_out, const void *share_spec, int force_nest_depth)
{
  /* the build context is a page-plus of scratch arrays: too big for a server worker's
   * stack, and compilation happens once per execution, so it lives on the heap */
  EXPR_BUILD_CTX *bctx = (EXPR_BUILD_CTX *) db_private_alloc (NULL, sizeof (EXPR_BUILD_CTX));
  EXPR_PROG *prog;

  if (bctx == NULL)
    {
      return NULL;
    }
  prog = expr_prog_compile_roots_impl (bctx, env, roots, in_roots, allow_fallback_roots, allow_wired_only,
				       only_compute_roots, root_idx_out, share_spec, force_nest_depth);
  expr_build_ctx_end (bctx);
  db_private_free_and_init (NULL, bctx);
  return prog;
}

/* One node as a program: the root cell is the node's value (a wired cell is enough); NULL when it cannot compile.
 * A subtree that overflows a table of its own fails at its root (a node whose own steps find the table full is nested
 * only below the root: nesting the root again would be this same compile); the retry nests the root's operands
 * outright, so the root's steps always fit, and an operand too big for a program nests again inside. */
static EXPR_PROG *
expr_node_compile (const EXPR_COMPILE_ENV * env, REGU_VARIABLE * regu)
{
  EXPR_PROG *prog = expr_prog_compile_roots_ex (env, &regu, 1, false, true, false, NULL, NULL, 0);

  if (prog == NULL)
    {
      prog = expr_prog_compile_roots_ex (env, &regu, 1, false, true, false, NULL, NULL, 2);
    }
  return prog;
}

EXPR_PROG *
expr_prog_compile_roots (cubthread::entry * thread_p, REGU_VARIABLE ** roots, int in_roots, val_descr * vd,
			 bool allow_fallback_roots, bool allow_wired_only, bool only_compute_roots, int *root_idx_out,
			 const void *share_spec)
{
  const EXPR_COMPILE_ENV env = expr_server_env (thread_p, vd);

  return expr_prog_compile_roots_ex (&env, roots, in_roots, allow_fallback_roots, allow_wired_only,
				     only_compute_roots, root_idx_out, share_spec, 0);
}

/* The roots of a value pointer list's projection program, one per column (CBRD-27361: the server and XASL generation
 * take the same ones).  NULL for a column that keeps its per-column interpreted fetch: a hidden column (the consumers
 * never evaluate it), and the columns whose fetch semantics depend on runtime regu flags -- the strict casts of an
 * INSERT/UPDATE value list, an analytic window.  -1 when the list has more columns than a program takes. */
static int
expr_valptr_roots (const valptr_list_node * list, REGU_VARIABLE ** roots)
{
  const int runtime_flags = REGU_VARIABLE_HIDDEN_COLUMN | REGU_VARIABLE_UPD_INS_LIST | REGU_VARIABLE_ANALYTIC_WINDOW;
  REGU_VARIABLE_LIST r;
  int n = 0;

  if (list->valptr_cnt <= 0 || list->valptr_cnt > EXPR_MAX_STEPS)
    {
      return -1;
    }
  for (r = list->valptrp; r != NULL; r = r->next)
    {
      const bool excluded = (r->value.flags & runtime_flags) != 0;

      if (n >= list->valptr_cnt)
	{
	  return -1;
	}
      roots[n++] = excluded ? NULL : &r->value;
    }
  return (n == list->valptr_cnt) ? n : -1;
}

/* A projection program is kept when it computes something -- a program that only repeats leaf fetches gives the
 * per-column interpreted path its own work back through an indirection (a column served from the data filter's slot
 * is a computed value, though no step of this program computes it) -- and covers a column; else it is freed */
static EXPR_PROG *
expr_valptr_prog_keep (EXPR_PROG * prog, const int *idx, int n)
{
  int k;

  if (prog == NULL)
    {
      return NULL;
    }
  if (prog->n_compute == 0 && prog->n_shared == 0)
    {
      expr_prog_free (prog);
      return NULL;
    }
  for (k = 0; k < n && idx[k] < 0; k++)
    {
      ;
    }
  if (k == n)
    {
      expr_prog_free (prog);
      return NULL;
    }
  return prog;
}

/* CBRD-27361: at XASL generation, the image of a value pointer list's projection program: compiled over the client's
 * tree as the server compiles it on the list's first evaluation (expr_valptr_prog_settle ()).  share_spec is the
 * list's node's single heap scan whose data filter may serve values (qexec_set_expr_share_spec ()), its filter
 * compiled here as the scan's will be.  1: *image_out is the image; 0: the list keeps its interpreted fetch; -1: no
 * image can be written (the server compiles the list itself). */
int
expr_valptr_prog_image_at_generation (valptr_list_node * list, const void *share_spec, char **image_out, int *size_out)
{
  REGU_VARIABLE *roots[EXPR_MAX_STEPS];
  int idx[EXPR_MAX_STEPS];
  const ACCESS_SPEC_TYPE *spec = (const ACCESS_SPEC_TYPE *) share_spec;
  EXPR_COMPILE_ENV env;
  EXPR_PROG *prog;
  void *share_pred = NULL;
  const int n = expr_valptr_roots (list, roots);

  *image_out = NULL;
  *size_out = 0;
  if (n < 0)
    {
      return 0;
    }
  if (spec != NULL && spec->where_pred != NULL)
    {
      share_pred = expr_scan_pred_compile_at_generation (spec->where_pred);
    }
  env.thread_p = NULL;
  env.vd = NULL;
  env.n_hostvars = 0;
  env.at_generation = true;
  env.share_pred = share_pred;
  env.nest_memo = NULL;
  prog = expr_valptr_prog_keep (expr_prog_compile_roots_ex (&env, roots, n, false, false, true, idx, share_spec, 0),
				idx, n);
  if (prog != NULL)
    {
      *image_out = expr_prog_image_pack (prog, roots, n, idx, size_out);
      expr_prog_free (prog);
    }
  expr_scan_pred_free (share_pred);
  if (prog == NULL)
    {
      return 0;
    }
  return (*image_out != NULL) ? 1 : -1;
}

/* The arithmetic tree the aggregate accumulate loop fuses (CBRD-27178): a mirror of fetch_is_agg_expr_shape ()
 * (fetch.c) that reads a regu's conversion on either side of the stream (CBRD-27361), so XASL generation takes the
 * same aggregate operands the server's unpack marks REGU_VARIABLE_AGG_OPERAND (stx_mark_aggregate_operands ()).
 * A debug server asserts the two agree (expr_agg_roots ()). */
enum expr_agg_group
{ EXPR_AGG_NONE, EXPR_AGG_NUMERIC, EXPR_AGG_INT, EXPR_AGG_DOUBLE };

static int
expr_agg_group (const EXPR_COMPILE_ENV * env, const REGU_VARIABLE * regu)
{
  const TP_DOMAIN *domain = expr_regu_produced_domain (env, regu);

  if (domain == NULL)
    {
      return EXPR_AGG_NONE;
    }
  switch (TP_DOMAIN_TYPE (domain))
    {
    case DB_TYPE_NUMERIC:
      return EXPR_AGG_NUMERIC;
    case DB_TYPE_SHORT:
    case DB_TYPE_INTEGER:
    case DB_TYPE_BIGINT:
      return EXPR_AGG_INT;
    case DB_TYPE_DOUBLE:
      return EXPR_AGG_DOUBLE;
    default:
      return EXPR_AGG_NONE;
    }
}

/* FETCH_IS_AGG_EXPR_OP: {+, -, *, /}, and no NUMERIC division */
static bool
expr_agg_op (OPERATOR_TYPE op, int group)
{
  return op == T_ADD || op == T_SUB || op == T_MUL || (op == T_DIV && group != EXPR_AGG_NUMERIC);
}

static bool
expr_agg_int_source (const REGU_VARIABLE * regu)
{
  if (regu->domain == NULL)
    {
      return false;
    }
  switch (TP_DOMAIN_TYPE (regu->domain))
    {
    case DB_TYPE_SHORT:
    case DB_TYPE_INTEGER:
    case DB_TYPE_BIGINT:
      return true;
    default:
      return false;
    }
}

static bool
expr_agg_wrap_leaf (const EXPR_COMPILE_ENV * env, const REGU_VARIABLE * regu, int group)
{
  const ARITH_TYPE *arithptr = regu->value.arithptr;

  if (arithptr->rightptr == NULL)
    {
      return false;
    }
  if (group == EXPR_AGG_NUMERIC)
    {
      const TP_DOMAIN *domain = expr_regu_produced_domain (env, regu);

      return (domain != NULL && TP_DOMAIN_TYPE (domain) == DB_TYPE_NUMERIC
	      && domain->precision == DB_DEFAULT_NUMERIC_PRECISION && domain->scale == DB_DEFAULT_NUMERIC_SCALE
	      && expr_agg_int_source (arithptr->rightptr));
    }
  if (expr_agg_group (env, regu) != group)
    {
      return false;
    }
  if (expr_agg_int_source (arithptr->rightptr))
    {
      return true;
    }
  return (group == EXPR_AGG_DOUBLE && arithptr->rightptr->domain != NULL
	  && (TP_DOMAIN_TYPE (arithptr->rightptr->domain) == DB_TYPE_FLOAT
	      || TP_DOMAIN_TYPE (arithptr->rightptr->domain) == DB_TYPE_NUMERIC));
}

static bool
expr_agg_node (const EXPR_COMPILE_ENV * env, const REGU_VARIABLE * regu, int group, int budget)
{
  const ARITH_TYPE *arithptr;

  if (budget <= 0)
    {
      return false;
    }
  switch (regu->type)
    {
    case TYPE_CONSTANT:
    case TYPE_DBVAL:
    case TYPE_POSITION:
    case TYPE_ATTR_ID:
      return true;

    case TYPE_INARITH:
      if (expr_regu_converts (env, regu))
	{
	  return false;
	}
      break;

    default:
      return false;
    }
  arithptr = regu->value.arithptr;
  if (arithptr == NULL)
    {
      return false;
    }
  if (arithptr->opcode == T_CAST_WRAP)
    {
      return expr_agg_wrap_leaf (env, regu, group);
    }
  if (group != EXPR_AGG_NUMERIC && expr_agg_group (env, regu) != group)
    {
      return false;
    }
  if (arithptr->leftptr == NULL || arithptr->rightptr == NULL || !expr_agg_op (arithptr->opcode, group))
    {
      return false;
    }
  return (expr_agg_node (env, arithptr->leftptr, group, budget - 1)
	  && expr_agg_node (env, arithptr->rightptr, group, budget - 1));
}

static bool
expr_agg_expr_shape (const EXPR_COMPILE_ENV * env, const REGU_VARIABLE * regu, int budget)
{
  int group;

  if (regu->type != TYPE_INARITH || regu->value.arithptr == NULL)
    {
      return false;
    }
  group = expr_agg_group (env, regu);
  if (group == EXPR_AGG_NONE || !expr_agg_op (regu->value.arithptr->opcode, group))
    {
      return false;
    }
  return expr_agg_node (env, regu, group, budget);
}

/* does the arithmetic tree under regu contain a division?  (the one fused-path shape whose result can
 * differ from the program's: the DOUBLE zero test, see expr_agg_roots ()) */
static bool
expr_agg_has_div (const REGU_VARIABLE * regu)
{
  if (regu == NULL || regu->type != TYPE_INARITH || regu->value.arithptr == NULL)
    {
      return false;
    }
  if (regu->value.arithptr->opcode == T_DIV)
    {
      return true;
    }
  return expr_agg_has_div (regu->value.arithptr->leftptr) || expr_agg_has_div (regu->value.arithptr->rightptr);
}

/*
 * The roots of an aggregate list's operand program (qdata_agg_operand_prog_compile (); CBRD-27361: the server and
 * XASL generation take the same ones).
 *
 * Only plain accumulating functions participate; the operands of any aggregate the
 * per-row loop may skip (COUNT_STAR, GROUPBY_NUM, optimized or special-cased ones, and
 * the index-boundary MIN/MAX whose operand the loop stops fetching once it is_ended) are
 * left out so the unconditional per-row program evaluation cannot change behavior.
 *
 * bases[k] receives the k-th aggregate's first root, or -1 for one that does not participate.  buildvalue: the list
 * is a BUILDVALUE's, whose plain SUM / AVG operand trees the server's unpack marks REGU_VARIABLE_AGG_OPERAND -- read
 * from the flag on the server, decided here at generation.  Returns the root count, -1 when the whole list stays
 * interpreted.
 */
static int
expr_agg_roots (const EXPR_COMPILE_ENV * env, const cubxasl::aggregate_list_node * agg_list, bool buildvalue,
		REGU_VARIABLE ** roots, int *bases)
{
  const int depth_budget = prm_get_integer_value (PRM_ID_MAX_RECURSION_SQL_DEPTH);
  bool side_effect_covered = false, side_effect_uncovered = false;
  const cubxasl::aggregate_list_node * agg_p;
  int n = 0, k = 0;

  for (agg_p = agg_list; agg_p != NULL; agg_p = agg_p->next, k++)
    {
      bool participates;

      switch (agg_p->function)
	{
	case PT_SUM:
	case PT_AVG:
	case PT_MIN:
	case PT_MAX:
	case PT_COUNT:
	  /* an index-boundary MIN/MAX (min_max_optimized) is_ended after its first row and
	   * the per-row loop skips it -- operand fetch included -- from then on; keep it on
	   * the interpreted path so the program never evaluates an operand the interpreter
	   * would not.  Nothing is lost: such a list is MIN/MAX-only
	   * (pt_set_access_spec_for_aggregation ()) over a scan the executor stops after one
	   * or two rows, where compiling would only cost.
	   * An aggregate the plan answers before the scan (agg_optimized) stays interpreted too, also in an
	   * execution that gives that up and reads the rows (CBRD-29073): this depends on the plan alone, so XASL
	   * generation and every execution of the plan take the same roots. */
	  participates = !agg_p->flag.agg_optimized && !agg_p->flag.min_max_optimized;
	  break;
	default:
	  participates = false;
	  break;
	}

      bases[k] = -1;
      if (!participates)
	{
	  /* an operand the program will not evaluate (GROUP_CONCAT's, say) keeps its place in the
	   * interpreter's order: see the side-effect rule below the loop */
	  for (REGU_VARIABLE_LIST operand = agg_p->operands; operand != NULL; operand = operand->next)
	    {
	      side_effect_uncovered |= expr_regu_has_side_effect (&operand->value);
	    }
	  continue;
	}

      bases[k] = n;
      for (REGU_VARIABLE_LIST operand = agg_p->operands; operand != NULL; operand = operand->next)
	{
	  const bool sum_avg = (agg_p->function == PT_SUM || agg_p->function == PT_AVG) && agg_p->option != Q_DISTINCT;
	  /* REGU_VARIABLE_AGG_OPERAND: a BUILDVALUE's plain SUM / AVG operand tree (stx_mark_aggregate_operands ()) */
	  const bool agg_operand = env->at_generation
	    ? (buildvalue && sum_avg && operand == agg_p->operands && operand->value.type == TYPE_INARITH
	       && expr_agg_expr_shape (env, &operand->value, depth_budget))
	    : REGU_VARIABLE_IS_FLAGED (&operand->value, REGU_VARIABLE_AGG_OPERAND);
	  bool word_operand;

	  if (n >= EXPR_MAX_STEPS)
	    {
	      return -1;
	    }
	  /* A plain SUM/AVG over a NUMERIC {+,-,*} tree of plain leaves is the shape the accumulate
	   * loop below already evaluates in CBRD-27178's word domain and adds to SUM_ACC without a
	   * DB_VALUE (qdata_agg_expr_eval_numeric () -> numeric_sum_acc_add_expr_val ()); develop
	   * applies the same test when it marks REGU_VARIABLE_AGG_OPERAND.  Compiling it instead
	   * would pack a DB_VALUE per arithmetic step, coerce it to the result domain per row and
	   * unpack it again at the accumulator, which made exactly this aggregate slower than
	   * develop (review 2026-09-23); a word root inside the program was measured slower than
	   * the loop's own branch as well (the program's dispatch on top of the same walk).  So the
	   * operand stays out of the program (root -1) and the loop's word branch takes it.  The
	   * other operands of the list keep the program, its leaf sharing and the filter values. */
	  word_operand = (sum_avg && operand->next == NULL && operand->value.type == TYPE_INARITH
			  && operand->value.domain != NULL && TP_DOMAIN_TYPE (operand->value.domain) == DB_TYPE_NUMERIC
			  && expr_agg_expr_shape (env, &operand->value, depth_budget));
	  /* The same for an operand that is only the cast the parser wraps a SUM/AVG argument in
	   * (SUM (int_col) is a BIGINT, so the argument comes as CAST_WRAP (int_col AS BIGINT)):
	   * develop marks it REGU_VARIABLE_AGG_OPERAND and its fused register path reads the
	   * integer straight through the wrap (fetch.c).  The compiler used to decline such a
	   * root, leaving it there; now that the wrap compiles, keep it there on purpose -- a cast
	   * kernel would cost a DB_VALUE slot and a forced cast per row where the loop reads a
	   * word, and that shape has not been measured against the loop. */
	  if (!word_operand && operand->value.type == TYPE_INARITH
	      && operand->value.value.arithptr->opcode == T_CAST_WRAP && agg_operand)
	    {
	      word_operand = true;
	    }
	  /* And for a DOUBLE tree with a division that develop's fused register path takes
	   * (fetch_peek_arith (), REGU_VARIABLE_AGG_OPERAND): that path divides doubles with its
	   * own zero test (right == 0.0, fetch_agg_expr_eval_dbl ()) while the program has no
	   * DOUBLE division kernel and its generic step goes through qdata_arith_dbval ()'s
	   * DBL_EPSILON test, so SUM (d / x) over x = 1e-20 raised "divide by zero" where develop
	   * returns a value (review 2026-10-15).  Only this shape differs: the INT trees and the
	   * DOUBLE {+,-,*} trees compute the same in the fused registers, the kernels and the
	   * interpreter, and keep the program (its leaf sharing and shared accumulators). */
	  if (!word_operand && operand->value.type == TYPE_INARITH && agg_operand
	      && operand->value.domain != NULL && TP_DOMAIN_TYPE (operand->value.domain) == DB_TYPE_DOUBLE
	      && expr_agg_expr_shape (env, &operand->value, depth_budget) && expr_agg_has_div (&operand->value))
	    {
	      word_operand = true;
	    }
	  if (word_operand)
	    {
	      side_effect_uncovered |= expr_regu_has_side_effect (&operand->value);
	    }
	  else
	    {
	      side_effect_covered |= expr_regu_has_side_effect (&operand->value);
	    }
	  roots[n++] = word_operand ? NULL : &operand->value;
	}
    }

  if (side_effect_covered && side_effect_uncovered)
    {
      /* The program evaluates its operands before the loop, so a serial or a session variable in
       * a compiled operand would be consumed before one in an operand the loop still fetches in
       * list order: MAX (s.NEXT_VALUE * 1), GROUP_CONCAT (s.NEXT_VALUE) gave 5 / '2,4,6' where
       * the interpreter gives 6 / '1,3,5' (review 2026-10-15).  The same rule as the projection
       * list's (expr_prog_compile_roots_impl ()): when side effects would end up on both sides
       * of the program, the whole list stays interpreted. */
      return -1;
    }
  return n;
}

/* an aggregate operand program is kept when it covers an operand (an aggregate whose every operand was excluded keeps
 * its base but reads -1 entries) */
static EXPR_PROG *
expr_agg_prog_keep (EXPR_PROG * prog, const int *idx, int n)
{
  int k;

  if (prog == NULL)
    {
      return NULL;
    }
  for (k = 0; k < n && idx[k] < 0; k++)
    {
      ;
    }
  if (k == n)
    {
      expr_prog_free (prog);
      return NULL;
    }
  return prog;
}

/* the aggregates of a list */
static int
expr_agg_count (const cubxasl::aggregate_list_node * agg_list)
{
  int n = 0;

  for (; agg_list != NULL; agg_list = agg_list->next)
    {
      n++;
    }
  return n;
}

/* CBRD-27361: at XASL generation, the image of an aggregate list's operand program: compiled over the client's tree
 * as the server compiles it on the list's first evaluation (expr_agg_prog_settle ()).  buildvalue: the list is a
 * BUILDVALUE's; share_spec is its node's single heap scan whose data filter may serve values
 * (qexec_set_expr_share_spec ()).  1: *image_out is the image; 0: the list's operands keep their interpreted fetch;
 * -1: no image can be written (the server compiles the list itself). */
int
expr_agg_prog_image_at_generation (const cubxasl::aggregate_list_node * agg_list, bool buildvalue,
				   const void *share_spec, char **image_out, int *size_out)
{
  REGU_VARIABLE *roots[EXPR_MAX_STEPS];
  int idx[EXPR_MAX_STEPS];
  const ACCESS_SPEC_TYPE *spec = (const ACCESS_SPEC_TYPE *) share_spec;
  EXPR_COMPILE_ENV env;
  EXPR_PROG *prog = NULL;
  void *share_pred = NULL;
  int *bases, n;

  *image_out = NULL;
  *size_out = 0;
  if (agg_list == NULL)
    {
      return 0;
    }
  bases = (int *) db_private_alloc (NULL, sizeof (int) * expr_agg_count (agg_list));
  if (bases == NULL)
    {
      return -1;
    }
  env.thread_p = NULL;
  env.vd = NULL;
  env.n_hostvars = 0;
  env.at_generation = true;
  env.share_pred = NULL;
  env.nest_memo = NULL;
  n = expr_agg_roots (&env, agg_list, buildvalue, roots, bases);
  db_private_free_and_init (NULL, bases);
  if (n <= 0)
    {
      return 0;
    }
  if (spec != NULL && spec->where_pred != NULL)
    {
      share_pred = expr_scan_pred_compile_at_generation (spec->where_pred);
      env.share_pred = share_pred;
    }
  /* wired-only programs are wanted (see expr_agg_prog_settle ()) */
  prog = expr_agg_prog_keep (expr_prog_compile_roots_ex (&env, roots, n, false, true, false, idx, share_spec, 0),
			     idx, n);
  if (prog != NULL)
    {
      *image_out = expr_prog_image_pack (prog, roots, n, idx, size_out);
      expr_prog_free (prog);
    }
  expr_scan_pred_free (share_pred);
  if (prog == NULL)
    {
      return 0;
    }
  return (*image_out != NULL) ? 1 : -1;
}

#if defined (SERVER_MODE) || defined (SA_MODE)
/* Cold half of expr_prog_eval (): decide which prologue steps this row must still run and
 * record the answer for the rest of the execution.  Runs on the first row of a program and
 * on the first row after the executing query changes. */
static int
expr_prog_enter_execution (EXPR_PROG * prog, val_descr * vd)
{
  unsigned long long stamp = (vd != NULL && vd->xasl_state != NULL) ? (unsigned long long) vd->xasl_state->query_id : 0;
  int start;

  if (!prog->prologue_done)
    {
      /* literal prologue has never run: start from step 0 and never again */
      prog->prologue_done = true;
      start = 0;
    }
  else
    {
      /* a new execution rebinds the host variables, so their steps run once more */
      start = prog->n_prologue;
    }

  /* after this row the exec-prologue is settled for the whole execution -- unless the
   * value descriptor carries no execution identity, in which case stay pessimistic */
  prog->row_start = prog->n_prologue + prog->n_exec_prologue;
  prog->n_executions++;
  prog->exec_stamp = stamp;
  prog->exec_stamp_valid = (stamp != 0);
  return start;
}

/* Settle the prologues for this row: which step a row starts at is decided once per
 * execution (the literal prologue after the first row ever, the host-variable prologue
 * after the first row of each execution) and kept in row_start, so a row costs one
 * comparison instead of the whole chain.  On the row that changes it, the prologue steps
 * that became due run here. */
static int
expr_prog_prepare (EXPR_PROG * prog, EXPR_EVAL_CTX * ctx)
{
  int i, error;

  if (likely (prog->exec_stamp_valid
	      && prog->exec_stamp == (unsigned long long) (ctx->vd != NULL
							   && ctx->vd->xasl_state !=
							   NULL ? ctx->vd->xasl_state->query_id : 0)))
    {
      return NO_ERROR;
    }
  for (i = expr_prog_enter_execution (prog, ctx->vd); i < prog->row_start; i++)
    {
      error = prog->steps[i].kernel (&prog->steps[i], ctx);
      if (unlikely (error != NO_ERROR))
	{
	  return error;
	}
    }
  return NO_ERROR;
}

/* The row loop of a row the recursion limit can reach: before each step, the interpreter's check at the node the step
 * belongs to -- the thread's frames above the program (outer) plus the nodes above the step's node -- so the row fails
 * with ER_MAX_RECURSION_SQL_DEPTH where the interpreter fails, and not for a node a lazy region or a branch skips. */
static int
expr_run_range_checked (EXPR_PROG * prog, int start, int end, EXPR_EVAL_CTX * ctx)
{
  const int outer = ctx->check_outer, limit = ctx->check_limit;
  int i = start, rc;

  while (i < end)
    {
      if (unlikely (outer + prog->steps[i].level - 1 > limit))
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_MAX_RECURSION_SQL_DEPTH, 1, limit);
	  return ER_MAX_RECURSION_SQL_DEPTH;
	}
      rc = prog->steps[i].kernel (&prog->steps[i], ctx);
      if (unlikely (rc != NO_ERROR))
	{
	  if (rc == EXPR_JUMPED)
	    {
	      i = ctx->jump;
	      continue;
	    }
	  return rc;
	}
      i++;
    }
  return NO_ERROR;
}

/* ---- views for the page batch (expr_compile.h) ---------------------------------------- */

static int
expr_prog_cell_index (const EXPR_PROG * prog, DB_VALUE ** cellp)
{
  if (cellp == NULL || cellp < prog->cells || cellp >= prog->cells + prog->n_cells)
    {
      return -1;
    }
  return (int) (cellp - prog->cells);
}

void
expr_prog_step_info (const EXPR_PROG * prog, int step_idx, EXPR_STEP_INFO * out)
{
  const EXPR_STEP *step = &prog->steps[step_idx];
  int k = step->kernel_id;

  memset (out, 0, sizeof (*out));
  out->cls = EXPR_STEP_OTHER;
  out->type = DB_TYPE_UNKNOWN;
  out->arg1_cell = expr_prog_cell_index (prog, step->arg1p);
  out->arg2_cell = expr_prog_cell_index (prog, step->arg2p);
  out->out_cell = expr_prog_cell_index (prog, step->out_cell);
  out->jump_to = step->jump_to;
  out->in_prologue = (step_idx < prog->n_prologue + prog->n_exec_prologue);
  out->regu = step->regu;
  out->coerces = (step->domain != NULL);
  out->domain = step->domain;

  if (k == EXPR_KID_leaf_fetch)
    {
      out->cls = EXPR_STEP_LEAF_FETCH;
    }
  else if (k == EXPR_KID_hostvar)
    {
      out->cls = EXPR_STEP_HOSTVAR;
    }
  else if (k == EXPR_KID_jump_null_arith)
    {
      out->cls = EXPR_STEP_JUMP_NULL_ARITH;
    }
  else if (k == EXPR_KID_cast || k == EXPR_KID_cast_strict || k == EXPR_KID_cast_int_varchar
	   || k == EXPR_KID_cast_bigint_varchar)
    {
      out->cls = EXPR_STEP_CAST;
    }
  else if (k == EXPR_KID_add_int || k == EXPR_KID_sub_int || k == EXPR_KID_mul_int)
    {
      out->cls = (k == EXPR_KID_add_int) ? EXPR_STEP_ADD : (k == EXPR_KID_sub_int) ? EXPR_STEP_SUB : EXPR_STEP_MUL;
      out->type = DB_TYPE_INTEGER;
    }
  else if (k == EXPR_KID_add_bigint || k == EXPR_KID_sub_bigint || k == EXPR_KID_mul_bigint)
    {
      out->cls =
	(k == EXPR_KID_add_bigint) ? EXPR_STEP_ADD : (k == EXPR_KID_sub_bigint) ? EXPR_STEP_SUB : EXPR_STEP_MUL;
      out->type = DB_TYPE_BIGINT;
    }
  else if (k == EXPR_KID_add_double || k == EXPR_KID_sub_double || k == EXPR_KID_mul_double)
    {
      out->cls =
	(k == EXPR_KID_add_double) ? EXPR_STEP_ADD : (k == EXPR_KID_sub_double) ? EXPR_STEP_SUB : EXPR_STEP_MUL;
      out->type = DB_TYPE_DOUBLE;
    }
  else if (k == EXPR_KID_add_numeric_float || k == EXPR_KID_sub_numeric_float || k == EXPR_KID_mul_numeric)
    {
      /* the float family only: the plain family (a coerced integer side) rounds differently */
      out->cls =
	(k == EXPR_KID_add_numeric_float) ? EXPR_STEP_ADD : (k ==
							     EXPR_KID_sub_numeric_float) ? EXPR_STEP_SUB :
	EXPR_STEP_MUL;
      out->type = DB_TYPE_NUMERIC;
      out->numeric_pure = true;
    }
}

int
expr_prog_cell_publisher (const EXPR_PROG * prog, int cell)
{
  int i;

  if (cell < 0 || cell >= prog->n_cells)
    {
      return -1;
    }
  for (i = 0; i < prog->n_steps; i++)
    {
      if (prog->steps[i].out_cell == &prog->cells[cell])
	{
	  return i;
	}
    }
  return -1;
}

int
expr_prog_prepare_execution (EXPR_PROG * prog, cubthread::entry * thread_p, val_descr * vd)
{
  EXPR_EVAL_CTX ctx;

  ctx.thread_p = thread_p;
  ctx.vd = vd;
  ctx.obj_oid = NULL;
  ctx.tpl = NULL;
  ctx.prog = prog;
  expr_ctx_arm_depth (&ctx, prog);
  return expr_prog_prepare (prog, &ctx);
}

int
expr_prog_eval (EXPR_PROG * prog, cubthread::entry * thread_p, val_descr * vd, OID * obj_oid, QFILE_TUPLE_RECORD * tpl)
{
  EXPR_EVAL_CTX ctx;
  int error;

  ctx.thread_p = thread_p;
  ctx.vd = vd;
  ctx.obj_oid = obj_oid;
  ctx.tpl = tpl;
  ctx.prog = prog;
  expr_ctx_arm_depth (&ctx, prog);

  error = expr_prog_prepare (prog, &ctx);
  if (unlikely (error != NO_ERROR))
    {
      return error;
    }
  return expr_run_range (prog, prog->row_start, prog->n_steps, &ctx);
}

/* the kernel's display name for program listings */
static const char *
expr_kernel_name (int kernel)
{
  static const struct
  {
    int fn;
    const char *name;
  } names[] =
  {
    {
    EXPR_KID_add_int, "add_int"},
    {
    EXPR_KID_sub_int, "sub_int"},
    {
    EXPR_KID_mul_int, "mul_int"},
    {
    EXPR_KID_div_int, "div_int"},
    {
    EXPR_KID_add_bigint, "add_bigint"},
    {
    EXPR_KID_sub_bigint, "sub_bigint"},
    {
    EXPR_KID_mul_bigint, "mul_bigint"},
    {
    EXPR_KID_div_bigint, "div_bigint"},
    {
    EXPR_KID_add_double, "add_double"},
    {
    EXPR_KID_sub_double, "sub_double"},
    {
    EXPR_KID_mul_double, "mul_double"},
    {
    EXPR_KID_add_numeric_float, "add_numeric"},
    {
    EXPR_KID_sub_numeric_float, "sub_numeric"},
    {
    EXPR_KID_mul_numeric, "mul_numeric"},
    {
    EXPR_KID_jump_null_arith, "jump_null"},
    {
    EXPR_KID_jump_null_nullif, "jump_null_nullif"},
    {
    EXPR_KID_jump_notnull_nvl, "jump_notnull"},
    {
    EXPR_KID_div_numeric_float, "div_numeric"},
    {
    EXPR_KID_coerce_numeric, "coerce_numeric"},
    {
    EXPR_KID_nvl, "nvl_select"},
    {
    EXPR_KID_nullif, "nullif"},
    {
    EXPR_KID_cast, "cast"},
    {
    EXPR_KID_cast_strict, "cast_strict"},
    {
    EXPR_KID_cast_int_varchar, "cast_int_varchar"},
    {
    EXPR_KID_cast_bigint_varchar, "cast_bigint_varchar"},
    {
    EXPR_KID_case_branch, "case_branch"},
    {
    EXPR_KID_case_pub_cast, "case_pub_cast"},
    {
    EXPR_KID_case_pub_select, "case_pub"},
    {
    EXPR_KID_jump, "jump"},
    {
    EXPR_KID_predicate, "predicate"},
    {
    EXPR_KID_predicate_cast, "predicate_cast"},
    {
    EXPR_KID_leaf_fetch, "leaf_fetch"},
    {
    EXPR_KID_extract_date, "extract_date"},
    {
    EXPR_KID_extract_time, "extract_time"},
    {
    EXPR_KID_extract_datetime, "extract_datetime"},
    {
    EXPR_KID_extract_timestamp_date, "extract_timestamp"},
    {
    EXPR_KID_extract_timestamp_time, "extract_timestamp"},
    {
    EXPR_KID_hostvar, "hostvar"},
    {
    EXPR_KID_fallback, "fallback"},
    {
    EXPR_KID_generic, "generic"},
    {
    EXPR_KID_jump_skip_generic, "jump_skip"},
    {
    EXPR_KID_try_operand, "try_operand"},
    {
    EXPR_KID_fetch, "fetch"},
    {
    EXPR_KID_relabel, "relabel"},
    {
  EXPR_KID_nested_prog, "nested_prog"},};
  size_t i;

  for (i = 0; i < sizeof (names) / sizeof (names[0]); i++)
    {
      if (names[i].fn == kernel)
	{
	  return names[i].name;
	}
    }
  return "?";
}

/* compact one-line predicate summary, e.g. "(c0 GT c3 AND NOT (c1 ISNULL))" */
static void
expr_pred_dump (FILE * fp, const EXPR_PRED * pred, const EXPR_PROG * prog)
{
  if (pred == NULL)
    {
      return;
    }
  switch (pred->kind)
    {
    case EXPR_PRED_COMP:
      /* the '*' marks a typed direct compare (no tp_value_compare dispatch) */
      fprintf (fp, "(c%d %s%s c%d)", (int) (pred->arg1p - prog->cells),
	       (pred->rel_op == R_EQ) ? "EQ" : (pred->rel_op == R_NE) ? "NE" : (pred->rel_op == R_LT) ? "LT"
	       : (pred->rel_op == R_LE) ? "LE" : (pred->rel_op == R_GT) ? "GT" : (pred->rel_op == R_GE) ? "GE" : "?",
	       (pred->fast_type != DB_TYPE_UNKNOWN) ? "*" : "", (int) (pred->arg2p - prog->cells));
      break;
    case EXPR_PRED_COMP_TORDER:
      /* DECODE total-order equality: NULLs compare (NULL EQT NULL is TRUE) */
      fprintf (fp, "(c%d EQT%s c%d)", (int) (pred->arg1p - prog->cells),
	       (pred->fast_type != DB_TYPE_UNKNOWN) ? "*" : "", (int) (pred->arg2p - prog->cells));
      break;
    case EXPR_PRED_ISNULL:
      fprintf (fp, "(c%d ISNULL)", (int) (pred->arg1p - prog->cells));
      break;
    case EXPR_PRED_LIKE:
      fprintf (fp, "(c%d LIKE c%d)", (int) (pred->arg1p - prog->cells), (int) (pred->arg2p - prog->cells));
      break;
    case EXPR_PRED_AND:
    case EXPR_PRED_OR:
      fprintf (fp, "(");
      expr_pred_dump (fp, pred->lhs, prog);
      fprintf (fp, " %s ", (pred->kind == EXPR_PRED_AND) ? "AND" : "OR");
      expr_pred_dump (fp, pred->rhs, prog);
      fprintf (fp, ")");
      break;
    case EXPR_PRED_AND_N:
    case EXPR_PRED_OR_N:
      {
	int i;

	fprintf (fp, "(");
	for (i = 0; i < pred->n_kids; i++)
	  {
	    if (i > 0)
	      {
		fprintf (fp, " %s ", (pred->kind == EXPR_PRED_AND_N) ? "AND" : "OR");
	      }
	    expr_pred_dump (fp, pred->kids[i], prog);
	  }
	fprintf (fp, ")");
      }
      break;
    case EXPR_PRED_NOT:
      fprintf (fp, "NOT ");
      expr_pred_dump (fp, pred->lhs, prog);
      break;
    default:
      break;
    }
}

void
expr_prog_dump (FILE * fp, const EXPR_PROG * prog, int indent)
{
  int i;

  if (prog == NULL)
    {
      return;
    }

  fprintf (fp,
	   "%*csteps: %d (prologue: %d, exec-prologue: %d, compute: %d), cells: %d, slots: %d, roots: %d",
	   indent, ' ', prog->n_steps, prog->n_prologue, prog->n_exec_prologue, prog->n_compute, prog->n_cells,
	   prog->n_slots, prog->n_roots);
  if (prog->n_shared > 0)
    {
      fprintf (fp, ", shared from data filter: %d", prog->n_shared);
    }
  /* the shape only: the listing is in the trace's plan section, and n_executions is a runtime count */
  fprintf (fp, "\n");

  for (i = 0; i < prog->n_steps; i++)
    {
      const EXPR_STEP *step = &prog->steps[i];

      fprintf (fp, "%*c[%c%2d] %-14s", indent, ' ',
	       (i < prog->n_prologue) ? 'P' : (i < prog->n_prologue + prog->n_exec_prologue) ? 'E' : ' ', i,
	       expr_kernel_name (step->kernel_id));
      {
	/* the operand cells in order; a generic step's unfetched operand (a rule's missing optional one) is "-" */
	DB_VALUE **const args[4] = { step->arg1p, step->arg2p, step->arg3p, step->arg4p };
	int last = 3, k;

	while (last >= 0 && args[last] == NULL)
	  {
	    last--;
	  }
	for (k = 0; k <= last; k++)
	  {
	    if (args[k] != NULL)
	      {
		fprintf (fp, "%sc%d", (k == 0) ? " " : ", ", (int) (args[k] - prog->cells));
	      }
	    else
	      {
		fprintf (fp, "%s-", (k == 0) ? " " : ", ");
	      }
	  }
      }
      if (step->kernel_id == EXPR_KID_generic)
	{
	  fprintf (fp, " op=%s", qdump_arith_opcode_name (step->regu->value.arithptr->opcode));
	}
      if (step->kernel_id == EXPR_KID_jump_skip_generic)
	{
	  fprintf (fp, " skip=%d", step->aux);
	}
      if (step->kernel_id == EXPR_KID_try_operand)
	{
	  fprintf (fp, " err=%d", step->aux);
	}
      if (step->level > 1)
	{
	  fprintf (fp, " L%d", step->level);
	}
      if (step->kernel_id == EXPR_KID_hostvar)
	{
	  fprintf (fp, " vd[%d]", step->aux);
	}
      fprintf (fp, " -> c%d", (int) (step->out_cell - prog->cells));
      if (step->out != NULL)
	{
	  /* a generic step owns a slot only to compute once per execution (expr_compile_generic ()) */
	  fprintf (fp, (step->kernel_id == EXPR_KID_generic) ? " (slot, once per execution)" : " (slot)");
	}
      if (step->domain != NULL)
	{
	  fprintf (fp, " dom=%s", pr_type_name (TP_DOMAIN_TYPE (step->domain)));
	  if (TP_DOMAIN_TYPE (step->domain) == DB_TYPE_NUMERIC)
	    {
	      fprintf (fp, "(%d,%d)", step->domain->precision, step->domain->scale);
	    }
	}
      if (step->alias_of >= 0)
	{
	  fprintf (fp, " (slot of [%d])", step->alias_of);
	}
      if (step->jump_to >= 0)
	{
	  fprintf (fp, " %s[%d]", (step->kernel_id == EXPR_KID_jump) ? "-> " : "else -> ", step->jump_to);
	}
      if (step->kernel_id == EXPR_KID_case_branch)
	{
	  fprintf (fp, " pred=");
	  expr_pred_dump (fp, (const EXPR_PRED *) step->pred, prog);
	}
      else if (step->kernel_id == EXPR_KID_predicate || step->kernel_id == EXPR_KID_predicate_cast)
	{
	  fprintf (fp, " pred=");
	  expr_pred_dump (fp, (const EXPR_PRED *) step->pred, prog);
	}
      else if (step->kernel_id == EXPR_KID_add_numeric_float || step->kernel_id == EXPR_KID_sub_numeric_float
	       || step->kernel_id == EXPR_KID_mul_numeric || step->kernel_id == EXPR_KID_div_numeric_float)
	{
	  /* the float family: both operands were already NUMERIC (no coercion step) */
	  fprintf (fp, " pure");
	}
      fprintf (fp, "\n");
      if (step->kernel_id == EXPR_KID_nested_prog)
	{
	  expr_prog_dump (fp, (const EXPR_PROG *) step->fn, indent + 4);
	}
    }

  fprintf (fp, "%*croots:", indent, ' ');
  for (i = 0; i < prog->n_roots; i++)
    {
      fprintf (fp, " [%d]=c%d", i, prog->root_cells[i]);
    }
  fprintf (fp, "\n");
}

void
expr_prog_reset (EXPR_PROG * prog)
{
  int i;

  if (prog == NULL)
    {
      return;
    }
  /* the slot values may own memory of the executing thread's private heap: release them in
   * the request that allocated them.  The literal prologue's outputs are slots too, so it
   * runs again on the next execution (prologue_done). */
  for (i = 0; i < prog->n_slots; i++)
    {
      pr_clear_value (&prog->slots[i]);
    }
  for (i = 0; i < prog->n_steps; i++)
    {
      if (prog->steps[i].kernel_id == EXPR_KID_nested_prog)
	{
	  expr_prog_reset ((EXPR_PROG *) prog->steps[i].fn);
	}
    }
  prog->prologue_done = false;
  prog->exec_stamp_valid = false;
}

bool
expr_prog_share_current (const EXPR_PROG * prog, const void *share_spec)
{
  const ACCESS_SPEC_TYPE *spec = (const ACCESS_SPEC_TYPE *) share_spec;

  if (prog == NULL || prog->n_shared == 0)
    {
      return true;
    }
  return spec != NULL && spec->where_pred != NULL && spec->where_pred->scan_prog_state == 1
    && spec->where_pred->scan_prog != NULL && spec->where_pred->scan_prog_gen == prog->share_gen;
}

#endif /* SERVER_MODE || SA_MODE */

void
expr_prog_free (EXPR_PROG * prog)
{
  int i;

  if (prog == NULL)
    {
      return;
    }
  if (--prog->refcount > 0)
    {
      /* another step, or the table of the compile that made it, still holds the program */
      return;
    }
  if (prog->slots != NULL)
    {
      for (i = 0; i < prog->n_slots; i++)
	{
	  pr_clear_value (&prog->slots[i]);
	}
    }
  if (prog->steps != NULL)
    {
      for (i = 0; i < prog->n_steps; i++)
	{
	  expr_pred_free ((EXPR_PRED *) prog->steps[i].pred);
	  if (prog->steps[i].kernel_id == EXPR_KID_nested_prog)
	    {
	      expr_prog_free ((EXPR_PROG *) prog->steps[i].fn);
	    }
	}
    }
  if (prog->in_clone)
    {
      return;
    }
  if (prog->slots != NULL)
    {
      shmem_free_and_init (prog->slots);
    }
  if (prog->steps != NULL)
    {
      shmem_free_and_init (prog->steps);
    }
  if (prog->cells != NULL)
    {
      shmem_free_and_init (prog->cells);
    }
  if (prog->root_cells != NULL)
    {
      shmem_free_and_init (prog->root_cells);
    }
  if (prog->cell_src != NULL)
    {
      shmem_free_and_init (prog->cell_src);
    }
  if (prog->cell_regu != NULL)
    {
      shmem_free_and_init (prog->cell_regu);
    }
  if (prog->cell_share != NULL)
    {
      shmem_free_and_init (prog->cell_share);
    }
  shmem_free_and_init (prog);
}

/******************************************************************************
 * program images (CBRD-27361: the lowering moves to XASL generation)
 *
 * A compiled program written so that another process holding the same XASL tree rebuilds it: what the compiler
 * decided, and no address of this process.  A node of the tree the program reads is named by its position in a
 * pre-order walk of the program's roots (EXPR_NODE_TABLE) -- the tree unpacked from the same stream walks to the
 * same nodes in the same order -- with a tag of the node's kind the reader checks; cells, slots and steps by their
 * indexes, a kernel by its id, a domain and a pinned literal as the stream packs them.  expr_prog_image_pack ()
 * writes a program, expr_prog_image_unpack () lays its image out over the roots of the tree it is read with and
 * binds it as a program compiled there is bound (expr_prog_materialize ()); a compiled scan filter likewise.
 * XASL generation writes the images (XASL_TO_STREAM), the server binds them; a debug server compiles each program as
 * well and asserts the image is that program (expr_*_settle ()).  A domain is packed as the stream packs the XASL's
 * own, so the image's unpacks to the domain the server's tree holds: packing a domain the stream already unpacked
 * need not give it back (an ENUMERATION's codeset and collation move), so the server does not repack its own.
 ******************************************************************************/

#define EXPR_IMAGE_VERSION 1
#define EXPR_IMAGE_MAX_NODES 65536	/* a larger tree is not imaged */

/* the nodes of a program's tree in pre-order: REGU_VARIABLE (arithmetic operands and predicate, function
 * operands) and PRED_EXPR (connective operands, a term's operands) */
typedef struct expr_node_ord EXPR_NODE_ORD;
struct expr_node_ord
{
  const void *node;
  int ord;
};

typedef struct expr_node_table EXPR_NODE_TABLE;
struct expr_node_table
{
  const void **node;
  unsigned char *is_pred;	/* node[i] is a PRED_EXPR, else a REGU_VARIABLE */
  int n;
  int cap;
  EXPR_NODE_ORD *by_addr;	/* the nodes sorted by address, built by the first lookup */
  bool failed;			/* out of memory, or more than EXPR_IMAGE_MAX_NODES nodes */
};

static void expr_node_walk_pred (EXPR_NODE_TABLE * t, const PRED_EXPR * pr);

static void
expr_node_table_add (EXPR_NODE_TABLE * t, const void *node, bool is_pred)
{
  if (t->failed)
    {
      return;
    }
  if (t->n == t->cap)
    {
      int cap = MAX (64, t->cap * 2);
      const void **nodes;
      unsigned char *is_pred_arr;

      if (t->n >= EXPR_IMAGE_MAX_NODES)
	{
	  t->failed = true;
	  return;
	}
      nodes = (const void **) db_private_realloc (NULL, t->node, sizeof (void *) * cap);
      if (nodes == NULL)
	{
	  t->failed = true;
	  return;
	}
      t->node = nodes;
      is_pred_arr = (unsigned char *) db_private_realloc (NULL, t->is_pred, cap);
      if (is_pred_arr == NULL)
	{
	  t->failed = true;
	  return;
	}
      t->is_pred = is_pred_arr;
      t->cap = cap;
    }
  t->node[t->n] = node;
  t->is_pred[t->n] = is_pred ? 1 : 0;
  t->n++;
}

static void
expr_node_walk_regu (EXPR_NODE_TABLE * t, const REGU_VARIABLE * regu)
{
  if (regu == NULL || t->failed)
    {
      return;
    }
  expr_node_table_add (t, regu, false);
  switch (regu->type)
    {
    case TYPE_INARITH:
    case TYPE_OUTARITH:
      if (regu->value.arithptr != NULL)
	{
	  expr_node_walk_regu (t, regu->value.arithptr->leftptr);
	  expr_node_walk_regu (t, regu->value.arithptr->rightptr);
	  expr_node_walk_regu (t, regu->value.arithptr->thirdptr);
	  expr_node_walk_pred (t, regu->value.arithptr->pred);
	}
      break;
    case TYPE_FUNC:
      if (regu->value.funcp != NULL)
	{
	  REGU_VARIABLE_LIST op;

	  for (op = regu->value.funcp->operand; op != NULL; op = op->next)
	    {
	      expr_node_walk_regu (t, &op->value);
	    }
	}
      break;
    default:
      break;
    }
}

static void
expr_node_walk_pred (EXPR_NODE_TABLE * t, const PRED_EXPR * pr)
{
  if (pr == NULL || t->failed)
    {
      return;
    }
  expr_node_table_add (t, pr, true);
  switch (pr->type)
    {
    case T_PRED:
      expr_node_walk_pred (t, pr->pe.m_pred.lhs);
      expr_node_walk_pred (t, pr->pe.m_pred.rhs);
      break;
    case T_NOT_TERM:
      expr_node_walk_pred (t, pr->pe.m_not_term);
      break;
    case T_EVAL_TERM:
      switch (pr->pe.m_eval_term.et_type)
	{
	case T_COMP_EVAL_TERM:
	  expr_node_walk_regu (t, pr->pe.m_eval_term.et.et_comp.lhs);
	  expr_node_walk_regu (t, pr->pe.m_eval_term.et.et_comp.rhs);
	  break;
	case T_ALSM_EVAL_TERM:
	  expr_node_walk_regu (t, pr->pe.m_eval_term.et.et_alsm.elem);
	  expr_node_walk_regu (t, pr->pe.m_eval_term.et.et_alsm.elemset);
	  break;
	case T_LIKE_EVAL_TERM:
	  expr_node_walk_regu (t, pr->pe.m_eval_term.et.et_like.src);
	  expr_node_walk_regu (t, pr->pe.m_eval_term.et.et_like.pattern);
	  expr_node_walk_regu (t, pr->pe.m_eval_term.et.et_like.esc_char);
	  break;
	case T_RLIKE_EVAL_TERM:
	  expr_node_walk_regu (t, pr->pe.m_eval_term.et.et_rlike.src);
	  expr_node_walk_regu (t, pr->pe.m_eval_term.et.et_rlike.pattern);
	  expr_node_walk_regu (t, pr->pe.m_eval_term.et.et_rlike.case_sensitive);
	  break;
	default:
	  break;
	}
      break;
    default:
      break;
    }
}

/* the table of a program's roots (NULL entries are columns it does not cover) or of a filter's tree */
static void
expr_node_table_build (EXPR_NODE_TABLE * t, REGU_VARIABLE * const *roots, int n_roots, const PRED_EXPR * pr)
{
  int i;

  memset (t, 0, sizeof (*t));
  for (i = 0; roots != NULL && i < n_roots; i++)
    {
      expr_node_walk_regu (t, roots[i]);
    }
  expr_node_walk_pred (t, pr);
}

static void
expr_node_table_free (EXPR_NODE_TABLE * t)
{
  db_private_free_and_init (NULL, t->node);
  db_private_free_and_init (NULL, t->is_pred);
  db_private_free_and_init (NULL, t->by_addr);
}

static int
expr_node_ord_cmp (const void *a, const void *b)
{
  const EXPR_NODE_ORD *x = (const EXPR_NODE_ORD *) a, *y = (const EXPR_NODE_ORD *) b;

  if (x->node != y->node)
    {
      return ((uintptr_t) x->node < (uintptr_t) y->node) ? -1 : 1;
    }
  return x->ord - y->ord;
}

/* a node's position in the walk (a node the tree shares is named by any of its positions: they all walk to it), or
 * -1 */
static int
expr_node_table_find (EXPR_NODE_TABLE * t, const void *node)
{
  int lo, hi;

  if (t->by_addr == NULL)
    {
      int i;

      t->by_addr = (EXPR_NODE_ORD *) db_private_alloc (NULL, sizeof (EXPR_NODE_ORD) * MAX (1, t->n));
      if (t->by_addr == NULL)
	{
	  return -1;
	}
      for (i = 0; i < t->n; i++)
	{
	  t->by_addr[i].node = t->node[i];
	  t->by_addr[i].ord = i;
	}
      qsort (t->by_addr, t->n, sizeof (EXPR_NODE_ORD), expr_node_ord_cmp);
    }
  lo = 0;
  hi = t->n - 1;
  while (lo <= hi)
    {
      int mid = (lo + hi) / 2;

      if (t->by_addr[mid].node == node)
	{
	  return t->by_addr[mid].ord;
	}
      if ((uintptr_t) t->by_addr[mid].node < (uintptr_t) node)
	{
	  lo = mid + 1;
	}
      else
	{
	  hi = mid - 1;
	}
    }
  return -1;
}

/* what a reader checks the node at a position against: its kind, type and operator */
static int
expr_node_tag (const void *node, bool is_pred)
{
  if (is_pred)
    {
      const PRED_EXPR *pr = (const PRED_EXPR *) node;
      int sub = 0;

      if (pr->type == T_PRED)
	{
	  sub = pr->pe.m_pred.bool_op;
	}
      else if (pr->type == T_EVAL_TERM)
	{
	  sub = (pr->pe.m_eval_term.et_type << 8)
	    | (pr->pe.m_eval_term.et_type == T_COMP_EVAL_TERM ? (pr->pe.m_eval_term.et.et_comp.rel_op & 0xFF) : 0);
	}
      return (2 << 24) | ((pr->type & 0xFF) << 16) | (sub & 0xFFFF);
    }
  else
    {
      const REGU_VARIABLE *regu = (const REGU_VARIABLE *) node;
      int sub = 0;

      if ((regu->type == TYPE_INARITH || regu->type == TYPE_OUTARITH) && regu->value.arithptr != NULL)
	{
	  sub = regu->value.arithptr->opcode;
	}
      return (1 << 24) | ((regu->type & 0xFF) << 16) | (sub & 0xFFFF);
    }
}

/* writes an image, or (buf NULL) counts its bytes; offsets follow an aligned start */
typedef struct expr_image_writer EXPR_IMAGE_WRITER;
struct expr_image_writer
{
  char *buf;
  char *ptr;
  int size;
  EXPR_NODE_TABLE *nodes;
  bool failed;			/* the program reads something an image cannot name */
};

static void
expr_image_put_int (EXPR_IMAGE_WRITER * w, int v)
{
  if (w->buf != NULL)
    {
      w->ptr = or_pack_int (w->ptr, v);
    }
  w->size += OR_INT_SIZE;
}

static void
expr_image_put_node (EXPR_IMAGE_WRITER * w, const void *node, bool is_pred)
{
  int ord = -1;

  if (node != NULL)
    {
      ord = expr_node_table_find (w->nodes, node);
      if (ord < 0 || w->nodes->is_pred[ord] != (is_pred ? 1 : 0))
	{
	  w->failed = true;
	  ord = -1;
	}
    }
  expr_image_put_int (w, ord);
  expr_image_put_int (w, ord >= 0 ? expr_node_tag (node, is_pred) : 0);
}

static void
expr_image_put_domain (EXPR_IMAGE_WRITER * w, TP_DOMAIN * domain)
{
  expr_image_put_int (w, domain != NULL ? 1 : 0);
  if (domain == NULL)
    {
      return;
    }
  /* an OBJECT's values are OIDs on the server, as the stream packs the domain (OR_PACK_DOMAIN_OBJECT_TO_OID) */
  domain = CONST_CAST (TP_DOMAIN *, domain_key_value_domain (domain));
  if (w->buf != NULL)
    {
      w->ptr = or_pack_domain (w->ptr, domain, 0, 0);
      w->ptr = PTR_ALIGN (w->ptr, INT_ALIGNMENT);
    }
  w->size = DB_ALIGN (w->size + or_packed_domain_size (domain, 0), INT_ALIGNMENT);
}

static void
expr_image_put_value (EXPR_IMAGE_WRITER * w, DB_VALUE * value)
{
  /* or_pack_value () starts at a MAX_ALIGNMENT boundary */
  w->size = DB_ALIGN (w->size, MAX_ALIGNMENT);
  if (w->buf != NULL)
    {
      w->ptr = or_pack_value (w->ptr, value);
      w->ptr = PTR_ALIGN (w->ptr, INT_ALIGNMENT);
    }
  w->size = DB_ALIGN (w->size + or_packed_value_size (value, 0, 1, 1), INT_ALIGNMENT);
}

/* a cell a step or a leaf reads: its index + 1, 0 for none */
static int
expr_image_cell (EXPR_IMAGE_WRITER * w, const EXPR_PROG * prog, DB_VALUE * const *cellp)
{
  if (cellp == NULL)
    {
      return 0;
    }
  if (prog == NULL || cellp < prog->cells || cellp >= prog->cells + prog->n_cells)
    {
      w->failed = true;
      return 0;
    }
  return (int) (cellp - prog->cells) + 1;
}

static void expr_image_put_prog (EXPR_IMAGE_WRITER * w, const EXPR_PROG * prog);

/* a predicate tree whose cells are prog's (the tree's structure; a scan filter's program and share registry are
 * the image's, expr_scan_pred_image_pack ()) */
static void
expr_image_put_pred (EXPR_IMAGE_WRITER * w, const EXPR_PRED * pred, const EXPR_PROG * prog)
{
  const bool fetch = pred->kind == EXPR_PRED_COMP_FETCH;
  int i;

  expr_image_put_int (w, pred->kind);
  expr_image_put_int (w, pred->rel_op);
  expr_image_put_int (w, pred->fast_type);
  /* a fetched side of a scan-filter leaf reads its holder (expr_pred_bind ()), not a cell */
  expr_image_put_int (w, (fetch && !pred->lhs_compiled) ? 0 : expr_image_cell (w, prog, pred->arg1p));
  expr_image_put_int (w, (fetch && !pred->rhs_compiled) ? 0 : expr_image_cell (w, prog, pred->arg2p));
  expr_image_put_int (w, fetch ? 0 : expr_image_cell (w, prog, pred->arg3p));
  expr_image_put_node (w, pred->fetch_lhs, false);
  expr_image_put_node (w, pred->fetch_rhs, false);
  expr_image_put_node (w, pred->fetch_src, true);
  /* 1: a side compiled into a region of steps; 2: a region that runs once per execution */
  expr_image_put_int (w, !pred->lhs_compiled ? 0 : pred->lhs_once ? 2 : 1);
  expr_image_put_int (w, !pred->rhs_compiled ? 0 : pred->rhs_once ? 2 : 1);
  expr_image_put_int (w, pred->lhs_start);
  expr_image_put_int (w, pred->lhs_n);
  expr_image_put_int (w, pred->rhs_start);
  expr_image_put_int (w, pred->rhs_n);
  /* 1: a pinned literal and its coerced value; 2: a pinned host variable, whose value the execution brings */
  expr_image_put_int (w, !pred->rhs_pinned ? 0 : pred->rhs_pin_hostvar ? 2 : 1);
  if (pred->rhs_pinned && !pred->rhs_pin_hostvar)
    {
      expr_image_put_value (w, CONST_CAST (DB_VALUE *, &pred->pinned_rhs));
    }
  expr_image_put_int (w, pred->lhs != NULL ? 1 : 0);
  if (pred->lhs != NULL)
    {
      expr_image_put_pred (w, pred->lhs, prog);
    }
  expr_image_put_int (w, pred->rhs != NULL ? 1 : 0);
  if (pred->rhs != NULL)
    {
      expr_image_put_pred (w, pred->rhs, prog);
    }
  expr_image_put_int (w, pred->kids != NULL ? pred->n_kids : -1);
  for (i = 0; pred->kids != NULL && i < pred->n_kids; i++)
    {
      expr_image_put_pred (w, pred->kids[i], prog);
    }
}

static void
expr_image_put_prog (EXPR_IMAGE_WRITER * w, const EXPR_PROG * prog)
{
  int i, slot_next = 0;

  expr_image_put_int (w, prog->n_steps);
  expr_image_put_int (w, prog->n_cells);
  expr_image_put_int (w, prog->n_slots);
  expr_image_put_int (w, prog->n_roots);
  expr_image_put_int (w, prog->n_prologue);
  expr_image_put_int (w, prog->n_exec_prologue);
  expr_image_put_int (w, prog->n_compute);
  expr_image_put_int (w, prog->max_level);
  expr_image_put_int (w, prog->n_shared);
  expr_image_put_int (w, (int) prog->share_gen);
  for (i = 0; i < prog->n_cells; i++)
    {
      const int src = prog->cell_src[i];

      expr_image_put_int (w, src);
      expr_image_put_node (w, (src == EXPR_CSRC_LITERAL || src == EXPR_CSRC_VALUE) ? prog->cell_regu[i] : NULL, false);
      expr_image_put_int (w, (src == EXPR_CSRC_SHARE) ? prog->cell_share[i] : -1);
    }
  for (i = 0; i < prog->n_roots; i++)
    {
      expr_image_put_int (w, prog->root_cells[i]);
    }
  for (i = 0; i < prog->n_steps; i++)
    {
      const EXPR_STEP *step = &prog->steps[i];
      const bool owns_slot = step->out != NULL && step->alias_of < 0;

      if (owns_slot && step->out != &prog->slots[slot_next++])
	{
	  /* slots are the owning steps' in step order (expr_prog_materialize ()) */
	  w->failed = true;
	}
      expr_image_put_int (w, step->kernel_id);
      expr_image_put_int (w, expr_image_cell (w, prog, step->arg1p));
      expr_image_put_int (w, expr_image_cell (w, prog, step->arg2p));
      expr_image_put_int (w, expr_image_cell (w, prog, step->arg3p));
      expr_image_put_int (w, expr_image_cell (w, prog, step->arg4p));
      expr_image_put_int (w, expr_image_cell (w, prog, step->out_cell) - 1);
      expr_image_put_int (w, owns_slot ? 1 : 0);
      expr_image_put_int (w, step->alias_of);
      expr_image_put_int (w, step->jump_to);
      expr_image_put_int (w, step->level);
      expr_image_put_int (w, step->aux);
      expr_image_put_int (w, step->node_conv ? 1 : 0);
      expr_image_put_node (w, step->regu, false);
      expr_image_put_domain (w, step->domain);
      expr_image_put_int (w, step->pred != NULL ? 1 : 0);
      if (step->pred != NULL)
	{
	  expr_image_put_pred (w, (const EXPR_PRED *) step->pred, prog);
	}
      if (step->kernel_id == EXPR_KID_nested_prog)
	{
	  /* the subtree's own program: its nodes are in this tree */
	  expr_image_put_prog (w, (const EXPR_PROG *) step->fn);
	}
    }
  if (slot_next != prog->n_slots)
    {
      w->failed = true;
    }
}

/* the bytes of an image: a counting pass, then the writing one */
static char *
expr_image_write (EXPR_NODE_TABLE * nodes, void (*body) (EXPR_IMAGE_WRITER *, const void *, const void *),
		  const void *arg1, const void *arg2, int *size_out)
{
  EXPR_IMAGE_WRITER w;
  char *buf;

  *size_out = 0;
  if (nodes->failed)
    {
      return NULL;
    }
  memset (&w, 0, sizeof (w));
  w.nodes = nodes;
  body (&w, arg1, arg2);
  if (w.failed)
    {
      *size_out = -1;
      return NULL;
    }
  buf = (char *) shmem_alloc_unlimited (SHMEM_ID_XCACHE_META, MAX (1, w.size));
  if (buf == NULL)
    {
      return NULL;
    }
  w.buf = w.ptr = buf;
  w.size = 0;
  body (&w, arg1, arg2);
  if (w.failed || w.ptr != buf + w.size)
    {
      assert (w.failed);
      shmem_free_and_init (buf);
      return NULL;
    }
  *size_out = w.size;
  return buf;
}

typedef struct expr_image_prog_arg EXPR_IMAGE_PROG_ARG;
struct expr_image_prog_arg
{
  int n_roots;
  const int *root_idx;
};

static void
expr_image_body_prog (EXPR_IMAGE_WRITER * w, const void *prog, const void *arg)
{
  const EXPR_IMAGE_PROG_ARG *a = (const EXPR_IMAGE_PROG_ARG *) arg;
  int i;

  expr_image_put_int (w, EXPR_IMAGE_VERSION);
  /* which root of the tree each program root is */
  expr_image_put_int (w, a->root_idx != NULL ? a->n_roots : -1);
  for (i = 0; a->root_idx != NULL && i < a->n_roots; i++)
    {
      expr_image_put_int (w, a->root_idx[i]);
    }
  expr_image_put_prog (w, (const EXPR_PROG *) prog);
}

static void
expr_image_body_scan_pred (EXPR_IMAGE_WRITER * w, const void *compiled, const void *unused)
{
  const EXPR_PRED *root = (const EXPR_PRED *) compiled;
  int i;

  expr_image_put_int (w, EXPR_IMAGE_VERSION);
  expr_image_put_int (w, root->prog != NULL ? 1 : 0);
  if (root->prog != NULL)
    {
      expr_image_put_prog (w, root->prog);
    }
  expr_image_put_pred (w, root, root->prog);
  /* the registry of the slots the scan's other consumers read */
  expr_image_put_int (w, root->n_share);
  for (i = 0; i < root->n_share; i++)
    {
      expr_image_put_node (w, root->share[i].regu, false);
      expr_image_put_int (w, root->share[i].cell);
    }
}

char *
expr_prog_image_pack (const EXPR_PROG * prog, REGU_VARIABLE ** roots, int n_roots, const int *root_idx, int *size_out)
{
  EXPR_NODE_TABLE nodes;
  EXPR_IMAGE_PROG_ARG arg;
  char *image;

  arg.n_roots = n_roots;
  arg.root_idx = root_idx;
  expr_node_table_build (&nodes, roots, n_roots, NULL);
  image = expr_image_write (&nodes, expr_image_body_prog, prog, &arg, size_out);
  expr_node_table_free (&nodes);
  return image;
}

char *
expr_scan_pred_image_pack (const void *compiled, const PRED_EXPR * pr, int *size_out)
{
  EXPR_NODE_TABLE nodes;
  char *image;

  expr_node_table_build (&nodes, NULL, 0, pr);
  image = expr_image_write (&nodes, expr_image_body_scan_pred, compiled, NULL, size_out);
  expr_node_table_free (&nodes);
  return image;
}

/* reads an image; any value out of range fails the read */
typedef struct expr_image_reader EXPR_IMAGE_READER;
struct expr_image_reader
{
  const char *ptr;
  const char *end;
  EXPR_NODE_TABLE *nodes;
  struct shmem_arena *arena;	/* memory for what is read; NULL: malloc () */
  bool failed;
};

/* the arena in front of the image, for the first who asks */
static struct shmem_arena *
expr_image_take_arena (const char *image)
{
  EXPR_IMAGE_HEAD *head = (EXPR_IMAGE_HEAD *) CONST_CAST (char *, image) - 1;

  return ATOMIC_TAS_ADDR (&head->arena, (struct shmem_arena *) NULL);
}

static int
expr_image_get_int (EXPR_IMAGE_READER * r)
{
  int v = 0;

  if (r->failed || r->ptr + OR_INT_SIZE > r->end)
    {
      r->failed = true;
      return 0;
    }
  r->ptr = or_unpack_int (CONST_CAST (char *, r->ptr), &v);
  return v;
}

/* an int in [lo, hi] */
static int
expr_image_get_range (EXPR_IMAGE_READER * r, int lo, int hi)
{
  int v = expr_image_get_int (r);

  if (v < lo || v > hi)
    {
      r->failed = true;
      return lo;
    }
  return v;
}

static const void *
expr_image_get_node (EXPR_IMAGE_READER * r, bool is_pred)
{
  int ord = expr_image_get_int (r);
  int tag = expr_image_get_int (r);

  if (r->failed || ord == -1)
    {
      return NULL;
    }
  if (ord < 0 || ord >= r->nodes->n || r->nodes->is_pred[ord] != (is_pred ? 1 : 0)
      || expr_node_tag (r->nodes->node[ord], is_pred) != tag)
    {
      /* not the tree the image was written over */
      r->failed = true;
      return NULL;
    }
  return r->nodes->node[ord];
}

static TP_DOMAIN *
expr_image_get_domain (EXPR_IMAGE_READER * r)
{
  TP_DOMAIN *domain = NULL;
  int is_null = 0;

  if (expr_image_get_range (r, 0, 1) == 0 || r->failed)
    {
      return NULL;
    }
  r->ptr = or_unpack_domain (CONST_CAST (char *, r->ptr), &domain, &is_null);
  r->ptr = PTR_ALIGN (r->ptr, INT_ALIGNMENT);
  if (domain == NULL || r->ptr > r->end)
    {
      r->failed = true;
    }
  return domain;
}

/* a cell index + 1 as the compiler encodes it (EXPR_ARG_ENCODE), 0 for none */
static DB_VALUE **
expr_image_get_cell (EXPR_IMAGE_READER * r, int n_cells)
{
  int c = expr_image_get_range (r, 0, n_cells);

  return (c == 0) ? NULL : EXPR_ARG_ENCODE (c - 1);
}

static EXPR_PROG *expr_image_get_prog (EXPR_IMAGE_READER * r);

/* a predicate tree as the compiler leaves it before its program is bound: cells encoded, regions laid out */
static EXPR_PRED *
expr_image_get_pred (EXPR_IMAGE_READER * r, int n_cells, int n_steps, int depth)
{
  EXPR_PRED *pred;
  int n_kids, i, side;

  if (r->failed || depth > EXPR_IMAGE_MAX_NODES)
    {
      r->failed = true;
      return NULL;
    }
  pred = (EXPR_PRED *) expr_mem_alloc (r->arena, sizeof (EXPR_PRED));
  if (pred == NULL)
    {
      r->failed = true;
      return NULL;
    }
  memset (pred, 0, sizeof (*pred));
  pred->in_clone = (r->arena != NULL);
  pred->kind = (enum expr_pred_kind) expr_image_get_range (r, EXPR_PRED_COMP, EXPR_PRED_INTERP_COMP0);
  pred->rel_op = (REL_OP) expr_image_get_int (r);
  pred->fast_type = (DB_TYPE) expr_image_get_int (r);
  pred->arg1p = expr_image_get_cell (r, n_cells);
  pred->arg2p = expr_image_get_cell (r, n_cells);
  pred->arg3p = expr_image_get_cell (r, n_cells);
  pred->fetch_lhs = (REGU_VARIABLE *) expr_image_get_node (r, false);
  pred->fetch_rhs = (REGU_VARIABLE *) expr_image_get_node (r, false);
  pred->fetch_src = expr_image_get_node (r, true);
  side = expr_image_get_range (r, 0, 2);
  pred->lhs_compiled = side != 0;
  pred->lhs_once = side == 2;
  side = expr_image_get_range (r, 0, 2);
  pred->rhs_compiled = side != 0;
  pred->rhs_once = side == 2;
  pred->lhs_start = expr_image_get_int (r);
  pred->lhs_n = expr_image_get_range (r, 0, n_steps);
  pred->rhs_start = expr_image_get_int (r);
  pred->rhs_n = expr_image_get_range (r, 0, n_steps);
  if ((pred->lhs_n > 0 && (pred->lhs_start < 0 || pred->lhs_start + pred->lhs_n > n_steps))
      || (pred->rhs_n > 0 && (pred->rhs_start < 0 || pred->rhs_start + pred->rhs_n > n_steps))
      || ((pred->lhs_compiled || pred->rhs_compiled) && pred->kind != EXPR_PRED_COMP_FETCH)
      || (pred->lhs_compiled && pred->arg1p == NULL) || (pred->rhs_compiled && pred->arg2p == NULL)
      || (pred->lhs_once && pred->lhs_n == 0) || (pred->rhs_once && pred->rhs_n == 0))
    {
      r->failed = true;
    }
  switch (expr_image_get_range (r, 0, 2))
    {
    case 1:
      if (!r->failed)
	{
	  const char *next = or_unpack_value (PTR_ALIGN (r->ptr, MAX_ALIGNMENT), &pred->pinned_rhs);
	  pred->rhs_pinned = true;
	  if (next == NULL || PTR_ALIGN (next, INT_ALIGNMENT) > r->end)
	    {
	      r->failed = true;
	    }
	  else
	    {
	      r->ptr = PTR_ALIGN (next, INT_ALIGNMENT);
	    }
	}
      break;
    case 2:
      /* a pinned host variable: no value until an execution binds one (expr_pred_pin_hostvar ()) */
      db_make_null (&pred->pinned_rhs);
      pred->rhs_pinned = true;
      pred->rhs_pin_hostvar = true;
      if (pred->kind != EXPR_PRED_COMP_FETCH || pred->fetch_rhs == NULL || pred->fetch_rhs->type != TYPE_POS_VALUE
	  || pred->rhs_compiled)
	{
	  r->failed = true;
	}
      break;
    default:
      break;
    }
  if (expr_image_get_range (r, 0, 1) == 1)
    {
      pred->lhs = expr_image_get_pred (r, n_cells, n_steps, depth + 1);
    }
  if (expr_image_get_range (r, 0, 1) == 1)
    {
      pred->rhs = expr_image_get_pred (r, n_cells, n_steps, depth + 1);
    }
  n_kids = expr_image_get_range (r, -1, EXPR_MAX_STEPS);
  if (n_kids >= 0 && !r->failed)
    {
      pred->kids = (EXPR_PRED **) expr_mem_alloc (r->arena, sizeof (EXPR_PRED *) * MAX (1, n_kids));
      if (pred->kids == NULL)
	{
	  r->failed = true;
	}
      else
	{
	  memset (pred->kids, 0, sizeof (EXPR_PRED *) * MAX (1, n_kids));
	  pred->n_kids = n_kids;
	  for (i = 0; i < n_kids && !r->failed; i++)
	    {
	      pred->kids[i] = expr_image_get_pred (r, n_cells, n_steps, depth + 1);
	    }
	}
    }
  return pred;
}

/* a program as expr_prog_finish () lays it out, then bound (nested programs bind as they are read; the caller binds
 * this one, whose scan filter it knows) */
static EXPR_PROG *
expr_image_get_prog (EXPR_IMAGE_READER * r)
{
  EXPR_PROG *prog;
  int n_steps, n_cells, n_slots, n_roots, i, n_owned = 0;

  n_steps = expr_image_get_range (r, 0, EXPR_MAX_STEPS);
  n_cells = expr_image_get_range (r, 0, EXPR_MAX_STEPS);
  n_slots = expr_image_get_range (r, 0, EXPR_MAX_STEPS);
  n_roots = expr_image_get_range (r, 0, EXPR_MAX_STEPS);
  if (r->failed)
    {
      return NULL;
    }
  prog = expr_prog_alloc (n_steps, n_cells, n_slots, n_roots, r->arena);
  if (prog == NULL)
    {
      r->failed = true;
      return NULL;
    }
  prog->n_prologue = expr_image_get_range (r, 0, n_steps);
  prog->n_exec_prologue = expr_image_get_range (r, 0, n_steps - prog->n_prologue);
  prog->n_compute = expr_image_get_range (r, 0, n_steps);
  prog->max_level = expr_image_get_int (r);
  prog->n_shared = expr_image_get_range (r, 0, n_cells);
  prog->share_gen = (unsigned int) expr_image_get_int (r);
  for (i = 0; i < n_cells; i++)
    {
      int src = expr_image_get_range (r, EXPR_CSRC_STEP, EXPR_CSRC_SHARE);
      REGU_VARIABLE *regu = (REGU_VARIABLE *) expr_image_get_node (r, false);
      int share = expr_image_get_range (r, -1, EXPR_MAX_STEPS);

      prog->cell_src[i] = (unsigned char) src;
      prog->cell_regu[i] = regu;
      prog->cell_share[i] = (short) share;
      if ((src == EXPR_CSRC_LITERAL && (regu == NULL || regu->type != TYPE_DBVAL))
	  || (src == EXPR_CSRC_VALUE && (regu == NULL || regu->type != TYPE_CONSTANT))
	  || (src == EXPR_CSRC_SHARE && share < 0))
	{
	  r->failed = true;
	}
    }
  for (i = 0; i < n_roots; i++)
    {
      prog->root_cells[i] = expr_image_get_range (r, 0, MAX (0, n_cells - 1));
    }
  /* the steps as the compiler leaves them: cells encoded, an owned slot marked, jumps and aliases laid out */
  for (i = 0; i < n_steps && !r->failed; i++)
    {
      EXPR_STEP *step = &prog->steps[i];
      int out_cell;

      step->kernel_id = (unsigned char) expr_image_get_range (r, EXPR_KID_NONE + 1, EXPR_KID_COUNT - 1);
      step->arg1p = expr_image_get_cell (r, n_cells);
      step->arg2p = expr_image_get_cell (r, n_cells);
      step->arg3p = expr_image_get_cell (r, n_cells);
      step->arg4p = expr_image_get_cell (r, n_cells);
      out_cell = expr_image_get_range (r, 0, MAX (0, n_cells - 1));
      step->out_cell = (DB_VALUE **) (intptr_t) out_cell;
      if (expr_image_get_range (r, 0, 1) == 1)
	{
	  step->out = (DB_VALUE *) 1;
	  n_owned++;
	}
      step->alias_of = expr_image_get_range (r, -1, n_steps - 1);
      step->jump_to = expr_image_get_range (r, -1, n_steps);
      step->level = expr_image_get_int (r);
      step->aux = expr_image_get_int (r);
      step->node_conv = expr_image_get_range (r, 0, 1) != 0;
      step->regu = (REGU_VARIABLE *) expr_image_get_node (r, false);
      step->domain = expr_image_get_domain (r);
      if (expr_image_get_range (r, 0, 1) == 1)
	{
	  step->pred = expr_image_get_pred (r, n_cells, n_steps, 0);
	}
      if (step->kernel_id == EXPR_KID_nested_prog)
	{
	  EXPR_PROG *sub = expr_image_get_prog (r);

	  step->fn = (void *) sub;
	  if (sub != NULL)
	    {
	      /* a subtree's program reads no scan filter (expr_node_compile ()) */
	      expr_prog_materialize (sub, NULL);
	    }
	}
      if ((step->kernel_id == EXPR_KID_generic || step->node_conv)
	  && (step->regu == NULL || (step->regu->type != TYPE_INARITH && step->regu->type != TYPE_OUTARITH)
	      || step->regu->value.arithptr == NULL))
	{
	  /* bound from the node (expr_prog_materialize ()) */
	  r->failed = true;
	}
      if (step->kernel_id == EXPR_KID_nested_prog && step->fn == NULL)
	{
	  r->failed = true;
	}
    }
  for (i = 0; i < n_steps && !r->failed; i++)
    {
      if (prog->steps[i].alias_of >= 0 && prog->steps[i].out != NULL)
	{
	  /* a step that writes another step's slot owns none (a lazy check aliases a generic step, which owns a slot
	   * only when it computes once per execution -- expr_compile_generic ()) */
	  r->failed = true;
	}
    }
  if (!r->failed && n_owned != n_slots)
    {
      r->failed = true;
    }
  if (r->failed)
    {
      expr_prog_free (prog);
      return NULL;
    }
  return prog;
}

/* the scan filter whose result slots a program compiled with share_spec reads (expr_share_attach ()) */
static const EXPR_PRED *
expr_share_pred_of (const void *share_spec)
{
  const ACCESS_SPEC_TYPE *spec = (const ACCESS_SPEC_TYPE *) share_spec;

  if (spec == NULL || spec->type != TARGET_CLASS || spec->where_pred == NULL
      || spec->where_pred->scan_prog_state != 1 || spec->where_pred->scan_prog == NULL)
    {
      return NULL;
    }
  return (const EXPR_PRED *) spec->where_pred->scan_prog;
}

EXPR_PROG *
expr_prog_image_unpack (const char *image, int size, REGU_VARIABLE ** roots, int n_roots, int *root_idx_out,
			const void *share_spec)
{
  EXPR_NODE_TABLE nodes;
  EXPR_IMAGE_READER r;
  EXPR_PROG *prog = NULL;
  const EXPR_PRED *share_pred = expr_share_pred_of (share_spec);
  int n_map, i;

  expr_node_table_build (&nodes, roots, n_roots, NULL);
  memset (&r, 0, sizeof (r));
  r.ptr = image;
  r.end = image + size;
  r.nodes = &nodes;
  r.arena = expr_image_take_arena (image);
  r.failed = nodes.failed;
  (void) expr_image_get_range (&r, EXPR_IMAGE_VERSION, EXPR_IMAGE_VERSION);
  n_map = expr_image_get_range (&r, -1, n_roots);
  if (n_map >= 0 && n_map != n_roots)
    {
      r.failed = true;
    }
  for (i = 0; i < n_map && !r.failed; i++)
    {
      int idx = expr_image_get_range (&r, -1, EXPR_MAX_STEPS - 1);

      if (root_idx_out != NULL)
	{
	  root_idx_out[i] = idx;
	}
    }
  if (!r.failed)
    {
      prog = expr_image_get_prog (&r);
    }
  if (prog != NULL)
    {
      for (i = 0; i < prog->n_cells; i++)
	{
	  if (prog->cell_src[i] == EXPR_CSRC_SHARE
	      && (share_pred == NULL || prog->cell_share[i] >= share_pred->n_share))
	    {
	      /* the scan's filter does not hold the slot the image reads */
	      r.failed = true;
	    }
	}
      if (r.failed || r.ptr != r.end)
	{
	  expr_prog_free (prog);
	  prog = NULL;
	}
      else
	{
	  expr_prog_materialize (prog, share_pred);
	  if (prog->n_shared > 0)
	    {
	      /* the filter's slots it was bound to: their generation, as a program compiled here records it */
	      prog->share_gen = ((const ACCESS_SPEC_TYPE *) share_spec)->where_pred->scan_prog_gen;
	    }
	}
    }
  expr_node_table_free (&nodes);
  return prog;
}

void *
expr_scan_pred_image_unpack (const char *image, int size, const PRED_EXPR * pr)
{
  EXPR_NODE_TABLE nodes;
  EXPR_IMAGE_READER r;
  EXPR_PROG *prog = NULL;
  EXPR_PRED *root = NULL;
  int n_share, i;

  expr_node_table_build (&nodes, NULL, 0, pr);
  memset (&r, 0, sizeof (r));
  r.ptr = image;
  r.end = image + size;
  r.nodes = &nodes;
  r.arena = expr_image_take_arena (image);
  r.failed = nodes.failed;
  (void) expr_image_get_range (&r, EXPR_IMAGE_VERSION, EXPR_IMAGE_VERSION);
  if (expr_image_get_range (&r, 0, 1) == 1)
    {
      prog = expr_image_get_prog (&r);
      if (prog == NULL)
	{
	  r.failed = true;
	}
    }
  if (!r.failed)
    {
      root = expr_image_get_pred (&r, prog != NULL ? prog->n_cells : 0, prog != NULL ? prog->n_steps : 0, 0);
    }
  /* the registry has an entry per shareable node (expr_scan_pred_share_build ()), and two nodes of one expression that
   * the build gave one cell (CSE: the operand and the WHEN of CASE x WHEN x ...) are two entries of that cell, so the
   * count may exceed the program's cells; the writer bounds it by the nodes it registers (CBRD-28049) */
  n_share = expr_image_get_range (&r, 0, prog != NULL ? EXPR_MAX_STEPS : 0);
  if (root != NULL && n_share > 0 && !r.failed)
    {
      root->share = (struct expr_share *) expr_mem_alloc (r.arena, sizeof (struct expr_share) * n_share);
      if (root->share == NULL)
	{
	  r.failed = true;
	}
      for (i = 0; i < n_share && !r.failed; i++)
	{
	  root->share[i].regu = (const REGU_VARIABLE *) expr_image_get_node (&r, false);
	  root->share[i].cell = expr_image_get_range (&r, 0, prog->n_cells - 1);
	  root->share[i].slot = NULL;
	  root->n_share = i + 1;
	  if (root->share[i].regu == NULL)
	    {
	      r.failed = true;
	    }
	}
    }
  if (root == NULL)
    {
      expr_prog_free (prog);
      expr_node_table_free (&nodes);
      return NULL;
    }
  root->prog = prog;
  if (r.failed || r.ptr != r.end)
    {
      expr_scan_pred_free (root);
      expr_node_table_free (&nodes);
      return NULL;
    }
  /* bound as expr_scan_pred_compile () binds the tree it compiled */
  if (prog != NULL)
    {
      expr_prog_materialize (prog, NULL);
      expr_pred_materialize (root, prog);
      for (i = 0; i < root->n_share; i++)
	{
	  root->share[i].slot = prog->cells[root->share[i].cell];
	}
    }
  expr_pred_bind (root);
  expr_node_table_free (&nodes);
  return root;
}

#if !defined (NDEBUG)
/* debug: the program an image binds is the program this server compiles -- the same steps, cells, slots and
 * predicates, the same nodes and process addresses where a program holds one (kernels, literals, value slots, a
 * filter's slots) */
static bool
expr_image_same_cellp (const EXPR_PROG * a, DB_VALUE * const *pa, const EXPR_PROG * b, DB_VALUE * const *pb)
{
  if (pa == NULL || pb == NULL || a == NULL || b == NULL)
    {
      return pa == NULL && pb == NULL;
    }
  return (pa - a->cells) == (pb - b->cells);
}

/* the same slot of each program, or the same address outside them */
static bool
expr_image_same_valp (const EXPR_PROG * a, const DB_VALUE * va, const EXPR_PROG * b, const DB_VALUE * vb)
{
  const bool in_a = a != NULL && va != NULL && va >= a->slots && va < a->slots + a->n_slots;
  const bool in_b = b != NULL && vb != NULL && vb >= b->slots && vb < b->slots + b->n_slots;

  if (in_a || in_b)
    {
      return in_a && in_b && (va - a->slots) == (vb - b->slots);
    }
  return va == vb;
}

static bool expr_image_same_prog (const EXPR_PROG * a, const EXPR_PROG * b);

static bool
expr_image_same_pred (const EXPR_PRED * x, const EXPR_PROG * pa, const EXPR_PRED * y, const EXPR_PROG * pb)
{
  int i;

  if (x == NULL || y == NULL)
    {
      return x == y;
    }
  if (x->kind != y->kind || x->eval != y->eval || x->rel_op != y->rel_op || x->fast_type != y->fast_type
      || x->compare != y->compare || x->fetch_lhs != y->fetch_lhs || x->fetch_rhs != y->fetch_rhs
      || x->fetch_src != y->fetch_src || x->lhs_compiled != y->lhs_compiled || x->rhs_compiled != y->rhs_compiled
      || x->lhs_once != y->lhs_once || x->rhs_once != y->rhs_once || x->lhs_n != y->lhs_n || x->rhs_n != y->rhs_n
      || x->lhs_start != y->lhs_start || x->rhs_start != y->rhs_start || x->rhs_pinned != y->rhs_pinned
      || x->rhs_pin_hostvar != y->rhs_pin_hostvar || x->n_kids != y->n_kids || (x->kids == NULL) != (y->kids == NULL))
    {
      return false;
    }
  if (x->kind == EXPR_PRED_COMP_FETCH)
    {
      /* a fetched side reads the leaf's own holder, a pinned right side the leaf's own value */
      if ((x->arg1p == &x->fetched1) != (y->arg1p == &y->fetched1)
	  || (x->arg2p == &x->fetched2) != (y->arg2p == &y->fetched2)
	  || (x->fetched2 == &x->pinned_rhs) != (y->fetched2 == &y->pinned_rhs)
	  || (x->lhs_compiled && !expr_image_same_cellp (pa, x->arg1p, pb, y->arg1p))
	  || (x->rhs_compiled && !expr_image_same_cellp (pa, x->arg2p, pb, y->arg2p)))
	{
	  return false;
	}
    }
  else if (!expr_image_same_cellp (pa, x->arg1p, pb, y->arg1p) || !expr_image_same_cellp (pa, x->arg2p, pb, y->arg2p)
	   || !expr_image_same_cellp (pa, x->arg3p, pb, y->arg3p))
    {
      return false;
    }
  /* a pinned host variable has no value before an execution binds one */
  if (x->rhs_pinned && !x->rhs_pin_hostvar
      && (DB_VALUE_DOMAIN_TYPE (&x->pinned_rhs) != DB_VALUE_DOMAIN_TYPE (&y->pinned_rhs)
	  || tp_value_compare (CONST_CAST (DB_VALUE *, &x->pinned_rhs), CONST_CAST (DB_VALUE *, &y->pinned_rhs), 1,
			       1) != DB_EQ))
    {
      return false;
    }
  for (i = 0; x->kids != NULL && i < x->n_kids; i++)
    {
      if (!expr_image_same_pred (x->kids[i], pa, y->kids[i], pb))
	{
	  return false;
	}
    }
  return expr_image_same_pred (x->lhs, pa, y->lhs, pb) && expr_image_same_pred (x->rhs, pa, y->rhs, pb);
}

static bool
expr_image_same_prog (const EXPR_PROG * a, const EXPR_PROG * b)
{
  int i;

  if (a == NULL || b == NULL)
    {
      return a == b;
    }
  if (a->n_steps != b->n_steps || a->n_cells != b->n_cells || a->n_slots != b->n_slots || a->n_roots != b->n_roots
      || a->n_prologue != b->n_prologue || a->n_exec_prologue != b->n_exec_prologue || a->n_compute != b->n_compute
      || a->max_level != b->max_level || a->n_shared != b->n_shared
      || (a->n_shared > 0 && a->share_gen != b->share_gen))
    {
      /* the filter generation matters only to a program that reads the filter's slots (expr_prog_share_current ()) */
      return false;
    }
  for (i = 0; i < a->n_cells; i++)
    {
      const int src = a->cell_src[i];

      if (src != b->cell_src[i] || !expr_image_same_valp (a, a->cells[i], b, b->cells[i])
	  || ((src == EXPR_CSRC_LITERAL || src == EXPR_CSRC_VALUE) && a->cell_regu[i] != b->cell_regu[i])
	  || (src == EXPR_CSRC_SHARE && a->cell_share[i] != b->cell_share[i]))
	{
	  return false;
	}
    }
  for (i = 0; i < a->n_roots; i++)
    {
      if (a->root_cells[i] != b->root_cells[i])
	{
	  return false;
	}
    }
  for (i = 0; i < a->n_steps; i++)
    {
      const EXPR_STEP *x = &a->steps[i], *y = &b->steps[i];

      if (x->kernel != y->kernel || x->kernel_id != y->kernel_id || x->regu != y->regu || x->aux != y->aux
	  || x->node_conv != y->node_conv || x->level != y->level || x->skip != y->skip || x->jump_to != y->jump_to
	  || x->alias_of != y->alias_of
	  || !(x->domain == y->domain
	       || (x->domain != NULL && y->domain != NULL && tp_domain_match (x->domain, y->domain, TP_EXACT_MATCH)))
	  || !expr_image_same_cellp (a, x->arg1p, b, y->arg1p) || !expr_image_same_cellp (a, x->arg2p, b, y->arg2p)
	  || !expr_image_same_cellp (a, x->arg3p, b, y->arg3p) || !expr_image_same_cellp (a, x->arg4p, b, y->arg4p)
	  || !expr_image_same_cellp (a, x->out_cell, b, y->out_cell) || !expr_image_same_valp (a, x->out, b, y->out)
	  || !expr_image_same_pred ((const EXPR_PRED *) x->pred, a, (const EXPR_PRED *) y->pred, b))
	{
	  return false;
	}
      if (x->kernel_id == EXPR_KID_nested_prog)
	{
	  if (!expr_image_same_prog ((const EXPR_PROG *) x->fn, (const EXPR_PROG *) y->fn))
	    {
	      return false;
	    }
	}
      else if (x->node_conv ? x->result_conv != y->result_conv : x->fn != y->fn)
	{
	  /* a generic step's operator body, an arithmetic step's node converter */
	  return false;
	}
    }
  return true;
}

#endif /* !NDEBUG */

#if !defined (NDEBUG)
/* two compiled scan filters over one tree are one: the tree, its operand program and its share registry */
static bool
expr_image_same_scan_pred (const EXPR_PRED * a, const EXPR_PRED * b)
{
  int i;

  if (a == NULL || b == NULL)
    {
      return a == b;
    }
  if (!expr_image_same_prog (a->prog, b->prog) || !expr_image_same_pred (a, a->prog, b, b->prog)
      || a->n_share != b->n_share)
    {
      return false;
    }
  for (i = 0; i < a->n_share; i++)
    {
      if (a->share[i].regu != b->share[i].regu || a->share[i].cell != b->share[i].cell
	  || !expr_image_same_valp (a->prog, a->share[i].slot, b->prog, b->share[i].slot))
	{
	  return false;
	}
    }
  return true;
}
#endif /* !NDEBUG */

#if defined (SERVER_MODE) || defined (SA_MODE)
/* CBRD-27361: a data filter's compiled form on its first evaluation: bound from the image XASL generation wrote
 * (PRED_EXPR.scan_prog_image).  NULL: the filter stays interpreted -- the client declined it (an image of size 0), or
 * the stream carries none.  The server compiles no filter itself; a debug build compiles here to assert the client
 * compiled the program this server would have, and wrote one wherever this server would compile one. */
void *
expr_scan_pred_settle (cubthread::entry * thread_p, const PRED_EXPR * pr, val_descr * vd)
{
  void *compiled = NULL;

  if (pr->scan_prog_image != NULL && pr->scan_prog_image_size > 0)
    {
      compiled = expr_scan_pred_image_unpack (pr->scan_prog_image, pr->scan_prog_image_size, pr);
    }
#if !defined (NDEBUG)
  {
    EXPR_PRED *here = (EXPR_PRED *) expr_scan_pred_compile (thread_p, pr, vd);

    /* an image binds over the tree it was written for, both sides decide alike, and no filter the server would
     * compile goes without one */
    if (er_errid () != ER_OUT_OF_VIRTUAL_MEMORY)
      {
	assert (pr->scan_prog_image_size == 0 || compiled != NULL);
	assert (pr->scan_prog_image != NULL || here == NULL);
	assert (expr_image_same_scan_pred ((const EXPR_PRED *) compiled, here));
      }
    expr_scan_pred_free (here);
  }
#endif
  return compiled;
}
#endif /* SERVER_MODE || SA_MODE */

#if defined (SERVER_MODE) || defined (SA_MODE)
/* CBRD-27361: a value pointer list's projection program on its first evaluation (qdata_valptr_prog_compile ()):
 * bound from the image XASL generation wrote (valptr_list_node.eval_prog_image).  NULL: the list keeps its
 * interpreted fetch -- the client declined it, or the stream carries none.  idx (valptr_cnt entries) receives each
 * column's program root, or -1 for a column the program does not cover.  The server compiles no list itself; a debug
 * build compiles here to assert the client compiled the program this server would have, and wrote one wherever this
 * server would compile one. */
EXPR_PROG *
expr_valptr_prog_settle (cubthread::entry * thread_p, valptr_list_node * list, val_descr * vd, int *idx)
{
  REGU_VARIABLE *roots[EXPR_MAX_STEPS];
  EXPR_PROG *prog = NULL;
  const int n = expr_valptr_roots (list, roots);

  if (n < 0)
    {
      return NULL;
    }
  if (list->eval_prog_image != NULL && list->eval_prog_image_size > 0)
    {
      prog = expr_prog_image_unpack (list->eval_prog_image, list->eval_prog_image_size, roots, n, idx,
				     list->eval_prog_share_spec);
    }
#if !defined (NDEBUG)
  {
    int idx_here[EXPR_MAX_STEPS];
    EXPR_PROG *here = expr_prog_compile_roots (thread_p, roots, n, vd, false, false, true, idx_here,
					       list->eval_prog_share_spec);
    int k;

    here = expr_valptr_prog_keep (here, idx_here, n);
    /* an image binds over the tree it was written for, both sides decide alike, and no list the server would
     * compile goes without one */
    const bool same = er_errid () != ER_OUT_OF_VIRTUAL_MEMORY;	/* a program that found no memory is dropped */
    assert (!same || list->eval_prog_image_size == 0 || prog != NULL);
    assert (!same || list->eval_prog_image != NULL || here == NULL);
    assert (!same || expr_image_same_prog (prog, here));
    for (k = 0; same && prog != NULL && here != NULL && k < n; k++)
      {
	assert (idx[k] == idx_here[k]);
      }
    expr_prog_free (here);
  }
#endif
  return prog;
}
#endif /* SERVER_MODE || SA_MODE */

#if defined (SERVER_MODE) || defined (SA_MODE)
/* CBRD-27361: an aggregate list's operand program on its first evaluation (qdata_agg_operand_prog_compile ()): bound
 * from the image XASL generation wrote (the list head's operand_prog_image).  NULL: the operands keep their
 * interpreted fetch -- the client declined the list, or the stream carries no image.  *idx_out (malloc'd) receives
 * each root's program root, bases[k] the k-th aggregate's first root or -1.  The server compiles no list itself; a
 * debug build compiles here -- wired-only programs are wanted: even when every operand is a plain TYPE_CONSTANT cell
 * (buildlist aggregates, the expressions moved into the scan), the accumulate kernels still skip the per-row operand
 * vector, its deep copy and the accumulate dispatch -- to assert the client compiled the program this server would
 * have, and wrote one wherever this server would compile one. */
EXPR_PROG *
expr_agg_prog_settle (cubthread::entry * thread_p, cubxasl::aggregate_list_node * agg_list, val_descr * vd,
		      int **idx_out, int *bases)
{
  REGU_VARIABLE *roots[EXPR_MAX_STEPS];
  const EXPR_COMPILE_ENV env = expr_server_env (thread_p, vd);
  EXPR_PROG *prog = NULL;
  int *idx;
  int n;

  *idx_out = NULL;
  n = expr_agg_roots (&env, agg_list, false, roots, bases);
#if !defined (NDEBUG)
  {
    /* the mirror decides the unpack's REGU_VARIABLE_AGG_OPERAND: a generation compile takes the same roots */
    const int budget = prm_get_integer_value (PRM_ID_MAX_RECURSION_SQL_DEPTH);
    const cubxasl::aggregate_list_node * agg_p;
    REGU_VARIABLE_LIST operand;

    for (agg_p = agg_list; agg_p != NULL; agg_p = agg_p->next)
      {
	for (operand = agg_p->operands; operand != NULL; operand = operand->next)
	  {
	    assert (expr_agg_expr_shape (&env, &operand->value, budget)
		    == fetch_is_agg_expr_shape (&operand->value, budget));
	  }
      }
  }
#endif
  if (n <= 0)
    {
      assert (agg_list->operand_prog_image == NULL || agg_list->operand_prog_image_size == 0);
      return NULL;
    }
  idx = (int *) shmem_alloc_unlimited (SHMEM_ID_XCACHE_META, sizeof (int) * n);
  if (idx == NULL)
    {
      return NULL;
    }
  if (agg_list->operand_prog_image != NULL && agg_list->operand_prog_image_size > 0)
    {
      prog = expr_prog_image_unpack (agg_list->operand_prog_image, agg_list->operand_prog_image_size, roots, n, idx,
				     agg_list->operand_prog_share_spec);
    }
#if !defined (NDEBUG)
  {
    int idx_here[EXPR_MAX_STEPS];
    EXPR_PROG *here = expr_prog_compile_roots (thread_p, roots, n, vd, false, true, false, idx_here,
					       agg_list->operand_prog_share_spec);
    int k;

    here = expr_agg_prog_keep (here, idx_here, n);
    /* an image binds over the tree it was written for, both sides decide alike, and no list the server would
     * compile goes without one */
    const bool same = er_errid () != ER_OUT_OF_VIRTUAL_MEMORY;	/* a program that found no memory is dropped */
    assert (!same || agg_list->operand_prog_image_size == 0 || prog != NULL);
    assert (!same || agg_list->operand_prog_image != NULL || here == NULL);
    assert (!same || expr_image_same_prog (prog, here));
    for (k = 0; same && prog != NULL && here != NULL && k < n; k++)
      {
	assert (idx[k] == idx_here[k]);
      }
    expr_prog_free (here);
  }
#endif
  if (prog == NULL)
    {
      shmem_free_and_init (idx);
      return NULL;
    }
  *idx_out = idx;
  return prog;
}
#endif /* SERVER_MODE || SA_MODE */
