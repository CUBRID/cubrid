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
 * Regular variable - functionality encoded into XASL
 */

#ifndef _REGU_VAR_HPP_
#define _REGU_VAR_HPP_

#include "heap_attrinfo.h"
#include "object_domain.h"
#include "query_list.h"
#include "string_opfunc.h"
#include "object_primitive.h"
#include "db_function.hpp"
#include "xasl_sp.hpp"
#include "domain_rules.h"

#include <functional>

// forward definitions
struct xasl_node;
namespace cubxasl
{
  struct aggregate_list_node;
  struct pred_expr;
} // namespace cubxasl

typedef enum
{
  /* types used by both XASL interpreter and regulator */
  TYPE_DBVAL,			/* use dbval */
  TYPE_CONSTANT,		/* use varptr */
  TYPE_ORDERBY_NUM,		/* to be updated by orderby_num() in output list; act same as TYPE_CONSTANT */
  TYPE_INARITH,			/* use arithptr */
  TYPE_OUTARITH,		/* use arithptr */
  TYPE_ATTR_ID,			/* use attr_descr */
  TYPE_CLASS_ATTR_ID,		/* use attr_descr */
  TYPE_SHARED_ATTR_ID,		/* use attr_descr */
  TYPE_POSITION,		/* use pos_descr */
  TYPE_LIST_ID,			/* use srlist_id */
  TYPE_POS_VALUE,		/* use val_pos for host variable references */
  TYPE_OID,			/* does not have corresponding field use current object identifier value */
  TYPE_CLASSOID,		/* does not have corresponding field use current class identifier value */
  TYPE_FUNC,			/* use funcp */
  TYPE_REGUVAL_LIST,		/* use reguval_list */
  TYPE_REGU_VAR_LIST,		/* use regu_variable_list for 'CUME_DIST' and 'PERCENT_RANK' */
  TYPE_SP                       /* use sp_ptr */
} REGU_DATATYPE;

/* declare ahead REGU_VARIABLE */
typedef class regu_variable_node REGU_VARIABLE;
typedef struct regu_variable_list_node *REGU_VARIABLE_LIST;	/* TODO */

/*
 *       	         CATALOG STRUCTURES
 */

typedef int CL_ATTR_ID;

typedef struct attr_descr_node ATTR_DESCR;
struct attr_descr_node
{
  CL_ATTR_ID id;		/* Attribute identifier */
  DB_TYPE type;			/* Attribute data type */
  HEAP_CACHE_ATTRINFO *cache_attrinfo;	/* used to cache catalog info */
  DB_VALUE *cache_dbvalp;	/* cached value for particular attr */
  /* in cache_attrinfo */
  struct heap_attrvalue *cache_slot;	/* slot owning cache_dbvalp; inline peeks its lazy state, no re-locate */

  void reset ()
  {
    id = -1;
    type = DB_TYPE_NULL;
    cache_dbvalp = NULL;
    cache_slot = NULL;
  }
};				/* Attribute Descriptor */

/************************************************************************/
/* Regu stuff                                                           */
/************************************************************************/
typedef struct regu_value_item REGU_VALUE_ITEM;
struct regu_value_item
{
  REGU_VARIABLE *value;		/* REGU_VARIABLE */
  REGU_VALUE_ITEM *next;	/* next item */

  regu_value_item () = default;
};

typedef struct regu_value_list REGU_VALUE_LIST;
struct regu_value_list
{
  REGU_VALUE_ITEM *regu_list;	/* list head */
  REGU_VALUE_ITEM *current_value;	/* current used item */
  int count;

  regu_value_list () = default;
};

typedef struct valptr_list_node VALPTR_LIST;
typedef struct valptr_list_node OUTPTR_LIST;
struct valptr_list_node
{
  REGU_VARIABLE_LIST valptrp;	/* value pointer list */
  int valptr_cnt;		/* value count */

  /* compiled evaluation program covering the list's expressions (expr_compile.h).
   * Server-side runtime state, never serialized; built lazily on the first evaluated
   * row and owned by the XASL clone.  Columns the compiler cannot cover keep their
   * per-column interpreted fetch (their eval_prog_idx entry is -1).
   *
   * Concurrency contract: these fields (and the program they point to) are written with
   * plain, non-atomic stores.  That is safe only because an XASL clone is checked out to
   * exactly one executing thread at a time (the xcache clone mutex publishes the stores
   * when the clone changes hands).  Nothing here tolerates two threads sharing one clone
   * -- do not add such a caller without making this state per-thread or synchronized. */
  void *eval_prog;		/* EXPR_PROG * */
  int *eval_prog_idx;		/* program root index per column, or -1 */
  int eval_prog_state;		/* 0 = untried, 1 = active, 2 = disabled */
  /* the program already holds the current row: set when the tuple-descriptor pass asks its
   * caller to retry through qdata_copy_valptr_list_to_tuple (), consumed by the very next
   * use of the list so that copy does not evaluate the same row a second time (see
   * qdata_valptr_prog_ensure ()) */
  bool eval_prog_row_ready;
  /* the program's cells already hold the current row: a page batch computed the list's columns as vectors
   * and packed the row's values into the cells (expr_batch_proj_row ()), so the next evaluation of the list
   * reads them without running the program; consumed by that evaluation, cleared by the batch after the row */
  bool eval_prog_row_external;
  /* the scan this list projects (ACCESS_SPEC_TYPE *) when it is the node's only heap scan,
   * so the program may read values the scan's compiled data filter computes; NULL otherwise.
   * Set by qexec_set_expr_share_spec () before the first row; runtime only. */
  void *eval_prog_share_spec;
  /* CBRD-27361: the program XASL generation compiled for the list (expr_valptr_prog_image_at_generation ()), set by
   * the unpack; the first evaluation binds it instead of compiling.  NULL: none was written; size 0: the list keeps
   * its interpreted fetch. */
  const char *eval_prog_image;
  int eval_prog_image_size;

  valptr_list_node () = default;
};

typedef struct arith_list_node ARITH_TYPE;
struct arith_list_node
{
  TP_DOMAIN *domain;		/* resultant domain */
  DB_VALUE *value;		/* value of the subtree */
  REGU_VARIABLE *leftptr;	/* left operand */
  REGU_VARIABLE *rightptr;	/* right operand */
  REGU_VARIABLE *thirdptr;	/* third operand */
  OPERATOR_TYPE opcode;		/* operator value */
  MISC_OPERAND misc_operand;	/* currently used for trim qualifier and datetime extract field specifier */
  cubxasl::pred_expr *pred;		/* predicate expression */
  /* CBRD-27583: the casts the operator's kernel makes of a value of operand i (left, right, third; a
   * PREDICATE's truth value and a SYS_CONNECT_BY_PATH's path at 0): conv_type[i] the value's type, conv[i] its
   * converter into the domain the kernel casts it into, found at unpack (stx_arith_cast_target); NULL where the kernel
   * casts no value of operand i or the operand's domain is not fixed. Not serialized. */
  TP_VALUE_CONVERTER conv[3] = {};
  DB_TYPE conv_type[3] = {};
  /* CBRD-27583: the error the operator raises where a row computes it over operands that are not NULL -
   * XASL generation found it rejects their types (the node's domain is the NULL type) - or NO_ERROR */
  int fails = NO_ERROR;
  /* CBRD-27583: the decision the operator reads, which the compiler decided and the stream carries (a filter or
   * function index stream, stored in the catalog: the unpack's). The opcode picks the member (arith_decided_arith,
   * arith_decided_compares):
   * - T_ADD, T_SUB, T_MUL, T_DIV: arith, what the operator makes of its operands' values, over the domains XASL
   *   generation gave them (d2, domain_resolve_operand_coercion);
   * - FIELD, NULLIF, LEAST, GREATEST: compares, the comparisons the node makes - [0] the left operand (FIELD: the third
   *   against the left), [1] FIELD's third against the right. */
  union
  {
    DOMAIN_ARITH arith;
    const DOMAIN_COMPARE *compares;
  } decided = {};
  /* CBRD-27583: the converter of the operator's value into domain (qdata_coerce_result_to_domain) - an
   * addition's, subtraction's, multiplication's or division's of decided.arith's type, a concatenation's of the
   * domain's type - found at unpack; NULL converts nothing. Not serialized. */
  TP_VALUE_CONVERTER result_conv = NULL;

  /* NOTE: The following member is only used on server internally. */
  struct drand48_data *rand_seed;	/* seed to be used to generate pseudo-random sequence */
  QSTR_KEPT_BUFFER kept = {};	/* where a T_CONCAT, T_STRCAT or T_SUBSTRING puts its value; its size is set at unpack
				 * (stx_arith_kept_size), and what clears value frees it (qexec_clear_arith_list) */
};

typedef struct function_node FUNCTION_TYPE;
struct function_node
{
  DB_VALUE *value;		/* value of the function */
  REGU_VARIABLE_LIST operand;	/* operands */
  FUNC_CODE ftype;		/* function to call */
  mutable union function_tmp_obj *tmp_obj;
};

// NOTE: The following union is used when a function needs to store any object temporary in query execution
// please don't forget to deallocate it, refering regu_variable_node::clear_xasl_local() and qexec_clear_regu_var()
union function_tmp_obj
{
  cub_compiled_regex *compiled_regex;
};

/* regular variable flags */
const int REGU_VARIABLE_HIDDEN_COLUMN = 0x01;	/* does not go to list file */
const int REGU_VARIABLE_FIELD_COMPARE = 0x02;	/* for FIELD function, marks the bottom of regu tree */
const int REGU_VARIABLE_FIELD_NESTED = 0x04;	/* for FIELD function, reguvar is child in T_FIELD tree */
const int REGU_VARIABLE_APPLY_COLLATION = 0x08;	/* Apply collation from domain; flag used in context of COLLATE
						 * modifier */
const int REGU_VARIABLE_ANALYTIC_WINDOW = 0x10;	/* for analytic window func */
const int REGU_VARIABLE_INFER_COLLATION = 0x20;	/* retired: no setter since 2015, the pack and the unpack assert it
						 * absent; never reuse the bit */
const int REGU_VARIABLE_FETCH_ALL_CONST = 0x40;	/* is all constant: this execution's cache mark, not a type decision */
const int REGU_VARIABLE_FETCH_NOT_CONST = 0x80;	/* is not constant */
const int REGU_VARIABLE_CLEAR_AT_CLONE_DECACHE = 0x100;	/* clears regu variable at clone decache */
const int REGU_VARIABLE_UPD_INS_LIST = 0x200;	/* for update or insert query */
const int REGU_VARIABLE_STRICT_TYPE_CAST = 0x400;/* for update or insert query */
const int REGU_VARIABLE_CORRELATED = 0x800; /* for correlated scalar subquery cache */
const int REGU_VARIABLE_FAST_PEEK = 0x1000;	/* inline fetch_peek_dbval () may return its value pointer directly */
const int REGU_VARIABLE_AGG_OPERAND = 0x2000;	/* output expression whose value is consumed as an aggregate operand */
const int REGU_VARIABLE_KEY_LIMIT_ARITH = 0x4000;	/* T_SUB/T_LEAST/T_GREATEST the optimizer builds for a key limit;
							 * key_limit_eval () computes these nodes on their operands */
const int REGU_VARIABLE_KEY_LIMIT_EXCLUSIVE = 0x8000;	/* the N - 1 of rownum < N, >= N and = N:
							 * key_limit_eval () reads it as ceil (N) - 1 */
const int REGU_VARIABLE_LIMIT_SUM = 0x10000;	/* the T_ADD of the offset + count a LIMIT rewrite builds: an overflow
						 * gives the BIGINT maximum, or minimum when negative (fetch_limit_sum_ovf ()) */
const int REGU_VARIABLE_OUTPUT_SUBQUERY = 0x20000;	/* a subquery that is itself an item of an output list: the aptr
							 * list holds such items in the reverse order of the list */
const int REGU_VARIABLE_INTERNAL_LOB_STREAM = 0x40000;	/* top-level output: CLOB_TO_CHAR/BLOB_TO_BIT may hand the
							 * client a stream marker; INSERT ... SELECT output:
							 * BFILE_TO_BLOB/CFILE_TO_CLOB hand the insert a pending
							 * marker; set per execution */
const int REGU_VARIABLE_WRITTEN_ONLY = 0x80000;	/* a column of a scan that the block only writes to its list file
							 * (qexec_mark_written_only_columns ()); set per execution */

/* CBRD-27583: REGU_VARIABLE.conv_mode - the converter (a DOMAIN_CONVERT_MODE, the ENUM name converter or the CHAR
 * prefix converter) and what a failed conversion gives */
const int REGU_CONV_SELECTION = 0x07;
const int REGU_CONV_ENUM_NAME =
	0x04;	/* T_ADD's ENUM into DOUBLE through its name (domain_enumeration_name_converter) */
const int REGU_CONV_CHAR_PREFIX =
	0x05;	/* INDEX_PREFIX's CHAR into its column's VARCHAR through its bytes (domain_char_prefix_converter) */
const int REGU_CONV_NULL_ON_FUNCTION_ERRORS =
	0x10;	/* an arithmetic operand: NULL under return_null_on_function_errors */
const int REGU_CONV_INVALID_DATATYPE =
	0x20;	/* ROUND's and TRUNC's operand: ER_QPROC_INVALID_DATATYPE, NULL under return_null_on_function_errors */

class regu_variable_node
{
  public:
    REGU_DATATYPE type;

    int flags;			/* flags */
    TP_DOMAIN *domain;		/* domain of the value in this regu variable */
    /* CBRD-27583: the domain the value is read in, when its consumer wants it in another (domain); serialized with
     * the mode the compiler converts it in. conv is the unpack's converter between the two, into vfetch_to */
    TP_DOMAIN *original_domain = nullptr;
    TP_VALUE_CONVERTER conv = nullptr;
    unsigned char conv_mode = 0;	/* REGU_CONV_* */
    DB_VALUE *vfetch_to;		/* src db_value to fetch into in qp_fetchvlist */
    xasl_node *xasl;		/* query xasl pointer */
    union regu_data_value
    {
      /* fields used by both XASL interpreter and regulator */
      DB_VALUE dbval;		/* for DB_VALUE values */
      DB_VALUE *dbvalptr;		/* for constant values */
      ARITH_TYPE *arithptr;	/* arithmetic expression */
      cubxasl::aggregate_list_node *aggptr;	/* aggregate expression */
      ATTR_DESCR attr_descr;	/* attribute information */
      QFILE_TUPLE_VALUE_POSITION pos_descr;	/* list file columns */
      QFILE_SORTED_LIST_ID *srlist_id;	/* sorted list identifier for subquery results */
      int val_pos;		/* host variable references */
      struct function_node *funcp;	/* function */
      REGU_VALUE_LIST *reguval_list;	/* for "values" query */
      REGU_VARIABLE_LIST regu_var_list;	/* for CUME_DIST and PERCENT_RANK */
      cubxasl::sp_node *sp_ptr; /* stored procedure */
    } value;

    regu_variable_node () = default;

    using map_regu_func_type = std::function<void (regu_variable_node &regu, bool &stop)>;
    using map_xasl_func_type = std::function<void (xasl_node &xasl, bool &stop)>;
    // map_regu - recursive "walker" of regu variable tree applying function argument
    //
    // NOTE:
    //    stop argument may be used for interrupting mapper
    //
    //    !!! implementation is not mature; only arithmetic and function children are mapped.
    void map_regu (const map_regu_func_type &func);
    // map_regu_and_xasl - map regu variable and nested XASL's
    void map_regu_and_xasl (const map_regu_func_type &regu_func, const map_xasl_func_type &xasl_func);

    // free dynamically allocated memory from this node and all its children
    void clear_xasl ();

  private:
    void map_regu (const map_regu_func_type &func, bool &stop);

    // clear dynamically allocated memory from this node
    void clear_xasl_local ();
};

struct regu_variable_list_node
{
  REGU_VARIABLE_LIST next;	/* Next node */
  REGU_VARIABLE value;		/* Regulator variable */
};

typedef struct regu_varlist_list_node *REGU_VARLIST_LIST;	/* TODO */
struct regu_varlist_list_node
{
  REGU_VARLIST_LIST next;	/* Next mode */
  REGU_VARIABLE_LIST list;	/* Pointer of regular variable list */

  regu_varlist_list_node () = default;
};

typedef struct regu_ptr_list_node *REGU_PTR_LIST;	/* TODO */
struct regu_ptr_list_node
{
  REGU_PTR_LIST next;		/* Next node */
  REGU_VARIABLE *var_p;		/* Regulator variable pointer */
};

// regular variable flag functions
// note - uppercase names are used because they used to be macros.
inline bool REGU_VARIABLE_IS_FLAGED (const regu_variable_node *regu, int flag);
inline void REGU_VARIABLE_SET_FLAG (regu_variable_node *regu, int flag);
inline void REGU_VARIABLE_CLEAR_FLAG (regu_variable_node *regu, int flag);
inline DB_TYPE REGU_VARIABLE_GET_TYPE (const regu_variable_node *regu);
inline bool regu_is_variable_pos (const regu_variable_node *regu);
inline bool is_argument_wrapped_with_cast_op (const regu_variable_node *regu_var);
inline bool fetch_opcode_caches (OPERATOR_TYPE opcode);
inline bool regu_opcode_may_wait (OPERATOR_TYPE opcode);
inline TP_DOMAIN *regu_produced_domain (const regu_variable_node *regu);
inline bool arith_decides_arith (const arith_list_node *arith);
inline const DOMAIN_ARITH *arith_decided_arith (const arith_list_node *arith);
inline const DOMAIN_COMPARE *arith_decided_compares (const arith_list_node *arith);
inline DB_TYPE arith_result_type (const arith_list_node *arith);

//////////////////////////////////////////////////////////////////////////
// inline/template implementation
//////////////////////////////////////////////////////////////////////////

bool
REGU_VARIABLE_IS_FLAGED (const regu_variable_node *regu, int flag)
{
  return (regu->flags & flag) != 0;
}

void
REGU_VARIABLE_SET_FLAG (regu_variable_node *regu, int flag)
{
  regu->flags |= flag;
}

void
REGU_VARIABLE_CLEAR_FLAG (regu_variable_node *regu, int flag)
{
  regu->flags &= ~flag;
}

DB_TYPE
REGU_VARIABLE_GET_TYPE (const regu_variable_node *regu)
{
  if (regu)
    {
      return TP_DOMAIN_TYPE (regu->domain);
    }
  return DB_TYPE_UNKNOWN;
}

/* A variable POS: a host variable position whose domain the compiler left VARIABLE: the bound value carries its
 * type. */
bool
regu_is_variable_pos (const regu_variable_node *regu)
{
  return regu->type == TYPE_POS_VALUE && regu->domain != NULL && TP_DOMAIN_TYPE (regu->domain) == DB_TYPE_VARIABLE;
}

/* whether a regu is a cast (T_CAST, T_CAST_WRAP): the operand whose fetch error a date/time function replaces with a
 * conversion error (fetch.c), which the expression compiler mirrors on the server and at XASL generation */
bool
is_argument_wrapped_with_cast_op (const regu_variable_node *regu_var)
{
  if (regu_var == NULL)
    {
      return false;
    }

  if (regu_var->type == TYPE_INARITH || regu_var->type == TYPE_OUTARITH)
    {
      return (regu_var->value.arithptr->opcode == T_CAST || regu_var->value.arithptr->opcode == T_CAST_WRAP);
    }

  return false;
}

/* regu_opcode_may_wait () - an operator whose evaluation may wait for what the row does not hold: a serial's page, a
 * class lock and the catalog (the statistics functions).  A scan evaluates none of them with a heap or B-tree page
 * held: its block is compiled XASL_NO_FIXED_SCAN, its term is no key filter, the visits under a leaf latch and the
 * parallel scan workers refuse it.  SLEEP is not one: it waits for no page or lock, and a scan sleeps with the page
 * it holds.  Nor are INCR and DECR: the row's evaluation only copies the object's OID (fetch_op_incr ()), and the
 * lock and the update come after the scan (qexec_execute_selupd_list ()) */
bool
regu_opcode_may_wait (OPERATOR_TYPE opcode)
{
  switch (opcode)
    {
    case T_NEXT_VALUE:
    case T_CURRENT_VALUE:
    case T_CURRENT_VALUE_BY_OID:
    case T_INDEX_CARDINALITY:
    case T_ESTIMATED_TABLE_ROWS:
    case T_ESTIMATED_AVG_ROW_LENGTH:
    case T_ESTIMATED_DATA_LENGTH:
    case T_ESTIMATED_DATA_FREE:
    case T_CLASS_LAST_ANALYZED_BY_OID:
    case T_CLASS_STATS_STRATEGY_BY_OID:
    case T_SENSITIVITY_LABEL_GRADE_LEVEL:
      return true;
    default:
      return false;
    }
}

/* whether an arithmetic node over constant operands keeps its value for the rest of the execution by its operator
 * alone (fetch.c's fetch_arith_caches () adds the predicate): not an operator whose value changes without its operands
 * (a serial, a variable, a random number, a statistic, another tuple of the CONNECT BY list), and not the branch
 * operators CASE, DECODE, IF and PREDICATE, whose predicate the fetch does not analyze.  The expression compiler
 * computes a generic step once per execution by the same rule (expr_compile_generic ()), on the server and at XASL
 * generation */
bool
fetch_opcode_caches (OPERATOR_TYPE opcode)
{
  switch (opcode)
    {
    case T_INCR:
    case T_DECR:
    case T_CURRENT_VALUE:
    case T_CURRENT_VALUE_BY_OID:
    case T_NEXT_VALUE:
    case T_CASE:
    case T_DECODE:
    case T_IF:
    case T_PREDICATE:
    case T_ROW_COUNT:
    case T_LAST_INSERT_ID:
    case T_EVALUATE_VARIABLE:
    case T_DEFINE_VARIABLE:
    case T_RAND:
    case T_RANDOM:
    case T_DRAND:
    case T_DRANDOM:
    case T_SYS_GUID:
    case T_UUID:
    case T_EXEC_STATS:
    case T_TRACE_STATS:
    case T_SLEEP:
    case T_PRIOR:
    case T_QPRIOR:
    case T_CONNECT_BY_ROOT:
    case T_SYS_CONNECT_BY_PATH:
    case T_CLASS_LAST_ANALYZED_BY_OID:
    case T_CLASS_STATS_STRATEGY_BY_OID:
      return false;
    default:
      return true;
    }
}

/* CBRD-27583: the domain a regu's own evaluation produces its value in; domain is the one it delivers to its consumer,
 * after the conversion */
TP_DOMAIN *
regu_produced_domain (const regu_variable_node *regu)
{
  return regu->conv != NULL ? regu->original_domain : regu->domain;
}

/* CBRD-27583: whether a node's decision is its arith (T_ADD, T_SUB, T_MUL, T_DIV); else FIELD, NULLIF, LEAST and
 * GREATEST read compares */
bool
arith_decides_arith (const arith_list_node *arith)
{
  return arith->opcode == T_ADD || arith->opcode == T_SUB || arith->opcode == T_MUL || arith->opcode == T_DIV;
}

const DOMAIN_ARITH *
arith_decided_arith (const arith_list_node *arith)
{
  assert (arith_decides_arith (arith));
  return &arith->decided.arith;
}

const DOMAIN_COMPARE *
arith_decided_compares (const arith_list_node *arith)
{
  assert (arith->opcode == T_FIELD || arith->opcode == T_NULLIF || arith->opcode == T_LEAST
	  || arith->opcode == T_GREATEST);
  return arith->decided.compares;
}

/* CBRD-27583: the type of the value an operator coerces into its domain, which its result converter is found
 * for (result_conv): an addition's, subtraction's, multiplication's or division's decided.arith type (a collection
 * operator's: its domain's), a concatenation's (T_CONCAT, T_CONCAT_WS, T_STRCAT) its domain's; DB_TYPE_NULL for an
 * operator that coerces no such value */
DB_TYPE
arith_result_type (const arith_list_node *arith)
{
  if (arith_decides_arith (arith))
    {
      /* a collection operator's value is of its domain's type, the arith type the default without one */
      return arith->decided.arith.kind == DOMAIN_ARITH_COLLECTION && arith->domain != NULL
	     ? TP_DOMAIN_TYPE (arith->domain) : arith->decided.arith.type;
    }
  if (arith->opcode == T_CONCAT || arith->opcode == T_CONCAT_WS || arith->opcode == T_STRCAT)
    {
      return TP_DOMAIN_TYPE (arith->domain);
    }
  return DB_TYPE_NULL;
}

#endif /* _REGU_VAR_HPP_ */
