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

//
// query_aggregate - implementation of aggregate functions execution during queries
//

#include "query_aggregate.hpp"
#include "qfile_tuple_layout.h"

#include "arithmetic.h"
#include "btree.h"		// btree_find_min_or_max_key, btree_get_unique_statistics_for_count
#include "db_json.hpp"
#include "dbtype.h"
#include "fetch.h"
#include "list_file.h"
#include "memory_alloc.h"
#include "memory_hash.h"
#include "numeric_opfunc.h"
#include "object_domain.h"
#include "object_primitive.h"
#include "object_representation.h"
#include "expr_batch.h"
#include "expr_compile.h"
#include "query_executor.h"
#include "query_opfunc.h"
#include "regu_var.hpp"
#include "string_opfunc.h"
#include "system_parameter.h"
#include "xasl.h"		// QPROC_IS_INTERPOLATION_FUNC
#include "xasl_aggregate.hpp"
#include "statistics.h"

#include <cmath>
#include <utility>
#include "perf_monitor.h"
#include "thread_manager.hpp"

#include "memory_private_allocator.hpp"
// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

using namespace cubquery;

/* Maximum number of operands an aggregate carries in qdata_evaluate_aggregate_list ().
 * JSON_OBJECTAGG is the only one with two; every other aggregate has one.
 * GROUP_CONCAT looks like two in the parse tree, but pt_to_aggregate_node () moves
 * the separator into accumulator.value2 and cuts arg_list, so its operand list is
 * one. CUME_DIST and PERCENT_RANK never reach the operand loop - they return above.
 * Two is also all that function can consume: it reads stack_values[0] and, for
 * JSON_OBJECTAGG, stack_values[1], and qdata_aggregate_multiple_values_to_accumulator ()
 * rejects any other shape. A larger array would only copy operands nobody reads. */
#define AGG_MAX_OPERANDS 2

//
// static functions declarations
//
static int qdata_aggregate_value_to_accumulator (cubthread::entry *thread_p, cubxasl::aggregate_accumulator *acc,
    cubxasl::aggregate_accumulator_domain *domain, FUNC_CODE func_type,
    tp_domain *func_domain, db_value *value, bool is_acc_to_acc);
static void qdata_clear_value_array (DB_VALUE *values, int count);
static int qdata_aggregate_multiple_values_to_accumulator (cubthread::entry *thread_p,
    cubxasl::aggregate_accumulator *acc,
    cubxasl::aggregate_accumulator_domain *domain,
    FUNC_CODE func_type, tp_domain *func_domain,
    DB_VALUE *db_values, int n_values);
static int qdata_process_distinct_or_sort (cubthread::entry *thread_p, const VAL_DESCR *vd,
    cubxasl::aggregate_list_node *agg_p, QUERY_ID query_id);
static int qdata_aggregate_interpolation (cubthread::entry *thread_p, const VAL_DESCR *vd,
    cubxasl::aggregate_list_node *agg_p, QFILE_LIST_SCAN_ID *scan_id);

//
// implementation
//

/*
 * A sort GROUP BY's COUNT (DISTINCT) (CBRD-28181): a group's distinct values kept in memory, compared one by one,
 * up to QDATA_DISTINCT_MEM_MAX of them; past that the group's values go to the list file the node sorts at the
 * group's end, as every group's do otherwise -- a list file opened, written, sorted and destroyed per group, where
 * most groups hold a few values.  Only the types whose comparison here is the one the list's sort makes
 * (qdata_distinct_mem_eligible ()).
 */
#define QDATA_DISTINCT_MEM_MAX (64)

bool
qdata_distinct_mem_eligible (const VAL_DESCR *vd, const cubxasl::aggregate_list_node *agg_p)
{
  const tp_domain *dom;

  if (agg_p->function != PT_COUNT || agg_p->option != Q_DISTINCT || agg_p->sort_list != NULL
      || agg_p->flag.agg_optimized)
    {
      return false;
    }
  dom = qdata_aggregate_list_domain (vd, agg_p);
  if (dom == NULL)
    {
      return false;
    }
  switch (TP_DOMAIN_TYPE (dom))
    {
    case DB_TYPE_SHORT:
    case DB_TYPE_INTEGER:
    case DB_TYPE_BIGINT:
    case DB_TYPE_DATE:
    case DB_TYPE_TIME:
    case DB_TYPE_TIMESTAMP:
    case DB_TYPE_DATETIME:
      return true;
    default:
      return false;
    }
}

void
qdata_distinct_mem_clear (cubxasl::aggregate_list_node *agg_p)
{
  int i;

  for (i = 0; i < agg_p->distinct_cnt; i++)
    {
      pr_clear_value (&agg_p->distinct_vals[i]);
    }
  agg_p->distinct_cnt = 0;
  agg_p->distinct_listed = false;
}

void
qdata_distinct_mem_free (cubthread::entry *thread_p, cubxasl::aggregate_list_node *agg_p)
{
  qdata_distinct_mem_clear (agg_p);
  if (agg_p->distinct_vals != NULL)
    {
      db_private_free_and_init (thread_p, agg_p->distinct_vals);
    }
  agg_p->distinct_mem = false;
}

/* a value of the group: *kept when it is in memory (new or not); otherwise the group's values went to the list
 * file (opened now), and the value is the caller's to add after them */
static int
qdata_distinct_mem_add (cubthread::entry *thread_p, const VAL_DESCR *vd, cubxasl::aggregate_list_node *agg_p,
			DB_VALUE *value, bool *kept)
{
  int i, lo, hi, error;
  DB_VALUE_COMPARE_RESULT c;

  *kept = true;
  /* the values kept in order: a binary search finds the value or where it goes */
  lo = 0;
  hi = agg_p->distinct_cnt;
  while (lo < hi)
    {
      i = (lo + hi) / 2;
      c = tp_value_compare (value, &agg_p->distinct_vals[i], 1, 1);
      if (c == DB_EQ)
	{
	  return NO_ERROR;
	}
      if (c == DB_LT)
	{
	  hi = i;
	}
      else
	{
	  lo = i + 1;
	}
    }
  if (agg_p->distinct_vals == NULL)
    {
      agg_p->distinct_vals = (DB_VALUE *) db_private_alloc (thread_p, QDATA_DISTINCT_MEM_MAX * sizeof (DB_VALUE));
      if (agg_p->distinct_vals == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
		  QDATA_DISTINCT_MEM_MAX * sizeof (DB_VALUE));
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
    }
  if (agg_p->distinct_cnt < QDATA_DISTINCT_MEM_MAX)
    {
      /* the eligible types hold no pointer (qdata_distinct_mem_eligible ()): the values after lo move as bytes */
      memmove (&agg_p->distinct_vals[lo + 1], &agg_p->distinct_vals[lo],
	       (agg_p->distinct_cnt - lo) * sizeof (DB_VALUE));
      agg_p->distinct_cnt++;
      return pr_clone_value (value, &agg_p->distinct_vals[lo]);
    }

  /* more than the memory takes: the list file, with every value so far */
  *kept = false;
  error = qdata_process_distinct_or_sort (thread_p, vd, agg_p, vd->xasl_state->query_id);
  for (i = 0; i < agg_p->distinct_cnt && error == NO_ERROR; i++)
    {
      DB_VALUE *v = &agg_p->distinct_vals[i];

      error = qfile_add_values_tuple_to_list (thread_p, agg_p->list_id, &v, 1);
    }
  qdata_distinct_mem_clear (agg_p);
  agg_p->distinct_listed = true;
  return error;
}

static int
qdata_process_distinct_or_sort (cubthread::entry *thread_p, const VAL_DESCR *vd, cubxasl::aggregate_list_node *agg_p,
				QUERY_ID query_id)
{
  QFILE_TUPLE_VALUE_TYPE_LIST type_list;
  QFILE_LIST_ID *list_id_p;
  int ls_flag = QFILE_FLAG_DISTINCT;

  assert (xasl_aggregate_uses_list (agg_p));

  type_list.type_cnt = 1;
  type_list.domp = (TP_DOMAIN **) db_private_alloc (thread_p, sizeof (TP_DOMAIN *));

  if (type_list.domp == NULL)
    {
      return ER_FAILED;
    }

  type_list.domp[0] = qdata_aggregate_list_domain (vd, agg_p);
  /* if the agg has ORDER BY force setting 'QFILE_FLAG_ALL' : in this case, no additional SORT_LIST will be created,
   * but the one in the aggregate_list_node structure will be used */
  if (agg_p->sort_list != NULL)
    {
      ls_flag = QFILE_FLAG_ALL;
    }
  list_id_p = qfile_open_list (thread_p, &type_list, NULL, query_id, ls_flag, NULL);

  if (list_id_p == NULL)
    {
      db_private_free_and_init (thread_p, type_list.domp);
      return ER_FAILED;
    }

  db_private_free_and_init (thread_p, type_list.domp);

  qfile_close_list (thread_p, agg_p->list_id);
  qfile_destroy_list (thread_p, agg_p->list_id);

  if (qfile_copy_list_id (agg_p->list_id, list_id_p, true, QFILE_PROHIBIT_DEPENDENT) != NO_ERROR)
    {
      QFILE_FREE_AND_INIT_LIST_ID (list_id_p);
      return ER_FAILED;
    }

  QFILE_FREE_AND_INIT_LIST_ID (list_id_p);

  return NO_ERROR;
}

/* Word-domain evaluation of NUMERIC-only {+,-,*} aggregate operand trees.
 * Arithmetic is implemented in numeric_opfunc.c (NUMERIC_AGG_EXPR_VAL); this
 * path only walks the operand tree. Division and unsupported shapes fall back
 * to the legacy DB_VALUE path.
 *
 * Leaves use numeric_agg_expr_from_dbv (), shared with
 * fetch_agg_expr_eval_numeric (), so both entry points accept the same types.
 * Bare integer leaves do not occur: type checking wraps integers in T_CAST_WRAP
 * for NUMERIC operators, so the integer case is handled at the wrap.
 */

static bool
qdata_agg_expr_eval_numeric (const REGU_VARIABLE *regu, NUMERIC_AGG_EXPR_VAL *out)
{
  ARITH_TYPE *arith;
  NUMERIC_AGG_EXPR_VAL left, right;

  switch (regu->type)
    {
    case TYPE_CONSTANT:
      return numeric_agg_expr_from_dbv (regu->value.dbvalptr, out);
    case TYPE_DBVAL:
      return numeric_agg_expr_from_dbv (&regu->value.dbval, out);
    case TYPE_INARITH:
      break;
    default:
      return false;
    }

  arith = regu->value.arithptr;
  if (arith == NULL)
    {
      return false;
    }

  if (arith->opcode == T_CAST_WRAP && arith->rightptr != NULL)
    {
      /* Absorb the wrapped integer when its value can be read directly
       * (a constant or an inline value). Without thread context, leaves that
       * require fetching return false and fall back to fetch_agg_expr_eval_numeric (). */
      switch (arith->rightptr->type)
	{
	case TYPE_CONSTANT:
	  return numeric_agg_expr_from_int_dbv (arith->rightptr->value.dbvalptr, out);
	case TYPE_DBVAL:
	  return numeric_agg_expr_from_int_dbv (&arith->rightptr->value.dbval, out);
	default:
	  return false;
	}
    }

  switch (arith->opcode)
    {
    case T_ADD:
    case T_SUB:
    case T_MUL:
      break;
    default:
      /* division falls back to the legacy path */
      return false;
    }

  if (arith->leftptr == NULL || arith->rightptr == NULL)
    {
      return false;
    }

  if (!qdata_agg_expr_eval_numeric (arith->leftptr, &left) || !qdata_agg_expr_eval_numeric (arith->rightptr, &right))
    {
      return false;
    }

  if (arith->opcode == T_MUL)
    {
      return numeric_agg_expr_mul (&left, &right, out);
    }

  return numeric_agg_expr_add (&left, &right, arith->opcode == T_SUB, out);
}

/*
 * qdata_initialize_aggregate_list () -
 *   return: NO_ERROR, or ER_code
 *   agg_list(in)       : Aggregate expression node list
 *   query_id(in)       : Associated query id
 *
 * Note: Initialize the aggregate expression list.
 */
int
qdata_initialize_aggregate_list (cubthread::entry *thread_p, cubxasl::aggregate_list_node *agg_list_p,
				 QUERY_ID query_id, const VAL_DESCR *vd)
{
  cubxasl::aggregate_list_node *agg_p;

  for (agg_p = agg_list_p; agg_p != NULL; agg_p = agg_p->next)
    {

      agg_p->is_ended = false;
      /* the value of groupby_num() remains unchanged; it will be changed while evaluating groupby_num predicates
       * against each group at 'xs_eval_grbynum_pred()' */
      if (agg_p->function == PT_GROUPBY_NUM)
	{
	  /* nothing to do with groupby_num() */
	  continue;
	}

      /* CAUTION : if modify initializing ACC's value then should change qdata_alloc_agg_hvalue() */
      /* shared_from is not reset: links last the whole execution, and this runs at every sort-path group start */
      agg_p->accumulator.curr_cnt = 0;
      agg_p->accumulator.sum_acc.is_active = false;
      if (agg_p->function == PT_GROUP_CONCAT)
	{
	  agg_p->info.group_concat.capacity = 0;
	}
      if (db_value_domain_init (agg_p->accumulator.value, DB_VALUE_DOMAIN_TYPE (agg_p->accumulator.value),
				DB_DEFAULT_PRECISION, DB_DEFAULT_SCALE) != NO_ERROR)
	{
	  return ER_FAILED;
	}

      /* This set is made, because if class is empty, aggregate results should return NULL, except count(*) and count */
      if (agg_p->function == PT_COUNT_STAR || agg_p->function == PT_COUNT)
	{
	  db_make_bigint (agg_p->accumulator.value, 0);
	}

      /* create temporary list file to handle distincts */
      if (agg_p->distinct_mem)
	{
	  /* the group's values in memory, the list opened only when they outgrow it (qdata_distinct_mem_add ()) */
	  qdata_distinct_mem_clear (agg_p);
	}
      else if (xasl_aggregate_uses_list (agg_p))
	{
	  if (qdata_process_distinct_or_sort (thread_p, vd, agg_p, query_id) != NO_ERROR)
	    {
	      return ER_FAILED;
	    }
	}
      else if (agg_p->function == PT_MAX || agg_p->function == PT_MIN)
	{
	  /* since max(distinct a) == max(a), handle these without distinct processing */
	  agg_p->option = Q_ALL;
	}

      if (agg_p->function == PT_CUME_DIST || agg_p->function == PT_PERCENT_RANK)
	{
	  /* init info.dist_percent */
	  agg_p->info.dist_percent.const_array = NULL;
	  agg_p->info.dist_percent.list_len = 0;
	  agg_p->info.dist_percent.nlargers = 0;
	}
      else
	{
	  /* If there are other functions need initializing. Do it here. */
	  ;
	}
    }

  return NO_ERROR;
}

/*
 * qdata_aggregate_accumulator_to_accumulator () - aggregate two accumulators
 *   return: error code or NO_ERROR
 *   thread_p(in): thread
 *   acc(in/out): source1 and target accumulator
 *   acc_dom(in): accumulator domain
 *   func_type(in): function
 *   func_domain(in): function domain
 *   new_acc(in): source2 accumulator
 */
int
qdata_aggregate_accumulator_to_accumulator (cubthread::entry *thread_p, cubxasl::aggregate_accumulator *acc,
    cubxasl::aggregate_accumulator_domain *acc_dom, FUNC_CODE func_type,
    tp_domain *func_domain, cubxasl::aggregate_accumulator *new_acc)
{
  TP_DOMAIN *double_domain;
  int error = NO_ERROR;

  switch (func_type)
    {
    case PT_GROUPBY_NUM:
    case PT_COUNT_STAR:
      /* do nothing */
      break;

    case PT_MIN:
    case PT_MAX:
    case PT_COUNT:
    case PT_AGG_BIT_AND:
    case PT_AGG_BIT_OR:
    case PT_AGG_BIT_XOR:
    case PT_AVG:
    case PT_SUM:
      if (new_acc->sum_acc.is_active)
	{
	  if (acc->sum_acc.is_active)
	    {
	      if (qdata_sum_acc_merge (&acc->sum_acc, &new_acc->sum_acc) != NO_ERROR)
		{
		  return ER_FAILED;
		}
	      /* curr_cnt is summed after the switch */
	      break;
	    }

	  if (acc->curr_cnt < 1)
	    {
	      /* acc->value is not the running sum in this mode, but clone it so
	       * its domain matches what finalize will write back. */
	      acc->sum_acc = new_acc->sum_acc;
	      pr_clear_value (acc->value);
	      if (pr_clone_value (new_acc->value, acc->value) != NO_ERROR)
		{
		  return ER_FAILED;
		}
	      break;
	    }

	  /* acc has no word state: its partial came back from a spill file as a
	   * plain DB_VALUE (the words do not fit the list file columns). Finalize
	   * the source too and merge value to value below. */
	  if (qdata_sum_acc_finalize (&new_acc->sum_acc, new_acc->value) != NO_ERROR)
	    {
	      return ER_FAILED;
	    }
	}
      // these functions only affect acc.value and new_acc can be treated as an ordinary value
      error =
	      qdata_aggregate_value_to_accumulator (thread_p, acc, acc_dom, func_type, func_domain, new_acc->value, true);
      break;

    // JSON_ARRAYAGG: append the partial arrays by preserving every element.
    case PT_JSON_ARRAYAGG:
      if (!DB_IS_NULL (new_acc->value))
	{
	  if (DB_IS_NULL (acc->value))
	    {
	      error = pr_clone_value (new_acc->value, acc->value);
	    }
	  else
	    {
	      DB_VALUE merge_result;
	      db_make_null (&merge_result);
	      DB_VALUE *merge_args[2] = { acc->value, new_acc->value };
	      error = db_evaluate_json_merge_preserve (&merge_result, (DB_VALUE * const *) merge_args, 2);
	      if (error == NO_ERROR)
		{
		  pr_clear_value (acc->value);
		  *acc->value = merge_result;
		}
	      else
		{
		  pr_clear_value (&merge_result);
		}
	    }
	}
      break;

    // JSON_OBJECTAGG: merge the partial objects keeping the FIRST value for each duplicate key, to
    // match the serial result (db_accumulate_json_objectagg ignores ER_JSON_DUPLICATE_KEY, so the
    // first value wins). JSON_MERGE_PRESERVE must not be used here: it wraps duplicate-key values
    // into an array, which would diverge from the serial single-value-per-key result.
    case PT_JSON_OBJECTAGG:
      if (!DB_IS_NULL (new_acc->value))
	{
	  if (DB_IS_NULL (acc->value))
	    {
	      error = pr_clone_value (new_acc->value, acc->value);
	    }
	  else
	    {
	      JSON_DOC *acc_doc = db_get_json_document (acc->value);
	      const JSON_DOC *new_doc = db_get_json_document (new_acc->value);
	      error = db_json_object_merge_ignore_duplicates_func (new_doc, acc_doc);
	    }
	}
      break;

    case PT_STDDEV:
    case PT_STDDEV_POP:
    case PT_STDDEV_SAMP:
    case PT_VARIANCE:
    case PT_VAR_POP:
    case PT_VAR_SAMP:
      /* we don't copy operator; default domain is double */
      double_domain = tp_domain_resolve_default (DB_TYPE_DOUBLE);

      if (acc->curr_cnt < 1 && new_acc->curr_cnt >= 1)
	{
	  /* initialize domains */
	  if (db_value_domain_init (acc->value, DB_TYPE_DOUBLE, DB_DEFAULT_PRECISION, DB_DEFAULT_SCALE) != NO_ERROR)
	    {
	      return ER_FAILED;
	    }
	  if (db_value_domain_init (acc->value2, DB_TYPE_DOUBLE, DB_DEFAULT_PRECISION, DB_DEFAULT_SCALE) != NO_ERROR)
	    {
	      return ER_FAILED;
	    }

	  /* clear values */
	  pr_clear_value (acc->value);
	  pr_clear_value (acc->value2);

	  /* set values */
	  double_domain->type->setval (acc->value, new_acc->value, true);
	  double_domain->type->setval (acc->value2, new_acc->value2, true);
	}
      else if (acc->curr_cnt >= 1 && new_acc->curr_cnt >= 1)
	{
	  /* acc.value += new_acc.value: two DOUBLEs by construction */
	  if (qdata_arith_dbval (T_ADD, &domain_arith_double, acc->value, new_acc->value, acc->value, double_domain, NULL)
	      != NO_ERROR)
	    {
	      return ER_FAILED;
	    }

	  /* acc.value2 += new_acc.value2 */
	  if (qdata_arith_dbval (T_ADD, &domain_arith_double, acc->value2, new_acc->value2, acc->value2, double_domain, NULL)
	      != NO_ERROR)
	    {
	      return ER_FAILED;
	    }
	}
      else
	{
	  /* we don't treat cases when new_acc or both accumulators are uninitialized */
	}
      break;

    default:
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_INVALID_XASLNODE, 0);
      return ER_FAILED;
    }

  /* increase tuple count */
  acc->curr_cnt += new_acc->curr_cnt;

  /* all ok */
  return error;
}

/*
 * qdata_copy_to_accumulator () - CBRD-27583: a value copied into an aggregate's accumulator, in value_dom: with
 *   the converter the node planned for its argument's type (first_conv, tp_value_cast_force's conversion), a clone
 *   where it planned none
 *   return: NO_ERROR or the conversion's error
 *   is_acc_to_acc(in): an accumulator merged in, which comes in the type its state left it (a spilled partial):
 *		       tp_value_cast_force converts it
 */
int
qdata_copy_to_accumulator (const cubxasl::aggregate_accumulator_domain *acc_dom, const DB_VALUE *value,
			   DB_VALUE *acc_value, bool is_acc_to_acc)
{
  if (is_acc_to_acc)
    {
      return TP_DOMAIN_TYPE (acc_dom->value_dom) != DB_VALUE_DOMAIN_TYPE (value)
	     ? db_value_coerce (value, acc_value, acc_dom->value_dom) : pr_clone_value (value, acc_value);
    }
  if (acc_dom->first_conv == NULL)
    {
      /* a value of the argument's type, which the node found to be value_dom's */
      assert (DB_IS_NULL (value) || DB_VALUE_DOMAIN_TYPE (value) == TP_DOMAIN_TYPE (acc_dom->value_dom));
      return pr_clone_value (value, acc_value);
    }
  const TP_DOMAIN_STATUS status = tp_value_cast_with_converter (value, acc_value, acc_dom->value_dom, true,
				  DB_VALUE_DOMAIN_TYPE (value), acc_dom->first_conv);
  return status == DOMAIN_COMPATIBLE ? NO_ERROR : tp_domain_status_er_set (status, ARG_FILE_LINE, value,
	 acc_dom->value_dom);
}

/*
 * qdata_aggregate_value_to_accumulator () - aggregate a value to accumulator
 *   returns: error code or NO_ERROR
 *   thread_p(in): thread
 *   acc(in): accumulator
 *   domain(in): accumulator domain
 *   func_type(in): function type
 *   func_domain(in): function domain
 *   value(in): value
 *   value_next(int): value of the second argument; used only for JSON_OBJECTAGG
 */
static int
qdata_aggregate_value_to_accumulator (cubthread::entry *thread_p, cubxasl::aggregate_accumulator *acc,
				      cubxasl::aggregate_accumulator_domain *domain, FUNC_CODE func_type,
				      tp_domain *func_domain, db_value *value, bool is_acc_to_acc)
{
  DB_VALUE squared;
  bool copy_operator = false;
  int coll_id = -1;

  if (DB_IS_NULL (value))
    {
      return NO_ERROR;
    }

  if (domain != NULL && domain->value_dom != NULL)
    {
      coll_id = domain->value_dom->collation_id;
    }

  /* aggregate new value */
  switch (func_type)
    {
    case PT_MIN:
      if (coll_id == -1)
	{
	  return ER_FAILED;
	}
      if (acc->curr_cnt < 1 || domain->value_dom->type->cmpval (acc->value, value, 1, 1, NULL, coll_id) > 0)
	{
	  /* we have new minimum */
	  copy_operator = true;
	}
      break;

    case PT_MAX:
      if (coll_id == -1)
	{
	  return ER_FAILED;
	}
      if (acc->curr_cnt < 1 || domain->value_dom->type->cmpval (acc->value, value, 1, 1, NULL, coll_id) < 0)
	{
	  /* we have new maximum */
	  copy_operator = true;
	}
      break;

    case PT_COUNT:
      if (is_acc_to_acc)
	{
	  /* from qdata_aggregate_accumulator_to_accumulator (). value param is number of count */
	  db_make_bigint (acc->value, db_get_bigint (acc->value) + db_get_bigint (value));
	}
      else
	{
	  /* from qdata_aggregate_multiple_values_to_accumulator(). value param is value of column */
	  db_make_bigint (acc->value, acc->curr_cnt + 1);
	}
      break;

    case PT_AGG_BIT_AND:
    case PT_AGG_BIT_OR:
    case PT_AGG_BIT_XOR:
    {
      int error;
      DB_VALUE tmp_val;
      db_make_bigint (&tmp_val, (DB_BIGINT) 0);

      if (acc->curr_cnt < 1)
	{
	  /* init result value */
	  if (!DB_IS_NULL (value))
	    {
	      if (qdata_bit_or_dbval (&tmp_val, value, acc->value, domain->value_dom) != NO_ERROR)
		{
		  return ER_FAILED;
		}
	    }
	}
      else
	{
	  /* update result value */
	  if (!DB_IS_NULL (value))
	    {
	      if (DB_IS_NULL (acc->value))
		{
		  /* basically an initialization */
		  if (qdata_bit_or_dbval (&tmp_val, value, acc->value, domain->value_dom) != NO_ERROR)
		    {
		      return ER_FAILED;
		    }
		}
	      else
		{
		  /* actual computation */
		  if (func_type == PT_AGG_BIT_AND)
		    {
		      error = qdata_bit_and_dbval (acc->value, value, acc->value, domain->value_dom);
		    }
		  else if (func_type == PT_AGG_BIT_OR)
		    {
		      error = qdata_bit_or_dbval (acc->value, value, acc->value, domain->value_dom);
		    }
		  else
		    {
		      error = qdata_bit_xor_dbval (acc->value, value, acc->value, domain->value_dom);
		    }

		  if (error != NO_ERROR)
		    {
		      return ER_FAILED;
		    }
		}
	    }
	}
    }
    break;

    case PT_AVG:
    case PT_SUM:
    {
      /* whether the typed accumulator takes the value: the node planned it for its argument's type; an accumulator
       * merged in comes in the type its state left it */
      bool use_sum_acc = is_acc_to_acc ? SUM_ACC_IS_AGG_SUPPORTED_TYPE (DB_VALUE_DOMAIN_TYPE (value))
			 : domain->accumulator_takes;

      if (acc->curr_cnt < 1)
	{
	  copy_operator = true;
	}
      else if (!use_sum_acc)
	{
	  if (acc->sum_acc.is_active)
	    {
	      /* guard: an unsupported type must not arrive while the accumulator is active */
	      assert (false);
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_INVALID_XASLNODE, 0);
	      return ER_FAILED;
	    }
	  /* unsupported types keep the per-row add into acc->value, after the operand coercion the node planned for a
	   * value; another accumulator comes in the accumulator's type */
	  const DOMAIN_OPERAND_COERCION *coercion = &domain->operand_coercion;
	  if (qdata_coerce_arith_operands (T_ADD, is_acc_to_acc ? NULL : coercion->conv,
					   coercion->operand_domain, &coercion->arith, acc->value, value, acc->value,
					   domain->value_dom, coercion->result) != NO_ERROR)
	    {
	      return ER_FAILED;
	    }
	}

      /* supported types accumulate through the accumulator, the first value included */
      if (use_sum_acc
	  && qdata_sum_acc_accumulate (&acc->sum_acc, acc->curr_cnt < 1, acc->value, value) != NO_ERROR)
	{
	  return ER_FAILED;
	}
    }
    break;

    case PT_STDDEV:
    case PT_STDDEV_POP:
    case PT_STDDEV_SAMP:
    case PT_VARIANCE:
    case PT_VAR_POP:
    case PT_VAR_SAMP:
      /* into DOUBLE with the converter the node planned for its argument's type, none for a DOUBLE */
      if (!is_acc_to_acc && domain->operand_coercion.conv[1] != NULL)
	{
	  DB_VALUE coerced;
	  db_make_null (&coerced);
	  if (tp_value_convert (domain->operand_coercion.conv[1], domain->value_dom, value, &coerced)
	      != DOMAIN_COMPATIBLE)
	    {
	      pr_clear_value (&coerced);
	      return ER_FAILED;
	    }
	  pr_clear_value (value);
	  *value = coerced;
	}

      if (acc->curr_cnt < 1)
	{
	  /* calculate X^2: two DOUBLEs by construction (domain_arith_double) */
	  if (qdata_arith_dbval (T_MUL, &domain_arith_double, value, value, &squared, domain->value2_dom, NULL) != NO_ERROR)
	    {
	      return ER_FAILED;
	    }

	  /* clear values */
	  pr_clear_value (acc->value);
	  pr_clear_value (acc->value2);

	  /* set values */
	  domain->value_dom->type->setval (acc->value, value, true);
	  domain->value2_dom->type->setval (acc->value2, &squared, true);
	}
      else
	{
	  /* compute X^2 */
	  if (qdata_arith_dbval (T_MUL, &domain_arith_double, value, value, &squared, domain->value2_dom, NULL) != NO_ERROR)
	    {
	      return ER_FAILED;
	    }

	  /* acc.value += X */
	  if (qdata_arith_dbval (T_ADD, &domain_arith_double, acc->value, value, acc->value, domain->value_dom, NULL)
	      != NO_ERROR)
	    {
	      pr_clear_value (&squared);
	      return ER_FAILED;
	    }

	  /* acc.value += X^2 */
	  if (qdata_arith_dbval (T_ADD, &domain_arith_double, acc->value2, &squared, acc->value2, domain->value2_dom, NULL)
	      != NO_ERROR)
	    {
	      pr_clear_value (&squared);
	      return ER_FAILED;
	    }

	  /* done with squared */
	  pr_clear_value (&squared);
	}
      break;

    case PT_JSON_ARRAYAGG:
      if (db_accumulate_json_arrayagg (value, acc->value) != NO_ERROR)
	{
	  return ER_FAILED;
	}
      break;

    default:
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_INVALID_XASLNODE, 0);
      return ER_FAILED;
    }

  /* copy operator if necessary */
  if (copy_operator)
    {
      pr_clear_value (acc->value);
      if (qdata_copy_to_accumulator (domain, value, acc->value, is_acc_to_acc) != NO_ERROR)
	{
	  return ER_FAILED;
	}
    }

  /* clear value and exit nicely */
  return NO_ERROR;
}

static int
qdata_aggregate_multiple_values_to_accumulator (cubthread::entry *thread_p, cubxasl::aggregate_accumulator *acc,
    cubxasl::aggregate_accumulator_domain *domain, FUNC_CODE func_type,
    tp_domain *func_domain, DB_VALUE *db_values, int n_values)
{
  // we have only one argument so aggregate only the first db_value
  if (n_values == 1)
    {
      return qdata_aggregate_value_to_accumulator (thread_p, acc, domain, func_type, func_domain, &db_values[0], false);
    }

  // maybe this condition will be changed in the future based on the future arguments conditions
  for (int idx = 0; idx < n_values; idx++)
    {
      if (DB_IS_NULL (&db_values[idx]))
	{
	  return NO_ERROR;
	}
    }

  switch (func_type)
    {
    case PT_JSON_OBJECTAGG:
      if (db_accumulate_json_objectagg (&db_values[0], &db_values[1], acc->value) != NO_ERROR)
	{
	  return ER_FAILED;
	}
      break;

    default:
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_INVALID_XASLNODE, 0);
      return ER_FAILED;
    }

  return NO_ERROR;
}

/*
 * qdata_agg_is_plain_sum_avg () - is this a plain SUM/AVG over one operand?
 *   return: true if the aggregate may take the fast path in
 *           qdata_evaluate_aggregate_list ()
 *
 * Rejects DISTINCT, aggregate ORDER BY, multiple operands, and other functions;
 * these remain on the general per-function path.
 *
 * flag.min_max_optimized is checked only by the assert below, not by the test.
 * It is set only by pt_optimize_min_max_list () for PT_MIN/PT_MAX and cleared
 * elsewhere, so SUM/AVG cannot carry it.
 */
static inline bool
qdata_agg_is_plain_sum_avg (const cubxasl::aggregate_list_node *agg_p)
{
  assert (!agg_p->flag.min_max_optimized || (agg_p->function != PT_SUM && agg_p->function != PT_AVG));

  return ((agg_p->function == PT_SUM || agg_p->function == PT_AVG)
	  && agg_p->operands != NULL && agg_p->operands->next == NULL
	  && agg_p->option != Q_DISTINCT && agg_p->sort_list == NULL);
}

/*
 * qdata_agg_may_share_accumulator () - can this aggregate take part in accumulator sharing?
 *   return: true for a plain SUM/AVG over a single referenced value or arithmetic expression
 */
static inline bool
qdata_agg_may_share_accumulator (const cubxasl::aggregate_list_node *agg_p, const VAL_DESCR *vd)
{
  /* qdata_agg_is_plain_sum_avg () also guarantees operands != NULL.
   * Keep is_answered as a runtime check: it can skip aggregate evaluation,
   * leaving no accumulator for a sharer to copy. TYPE_INARITH compatibility
   * is checked by qdata_agg_share_args_equal (). */
  return (qdata_agg_is_plain_sum_avg (agg_p) && !agg_p->is_answered
	  && (agg_p->operands->value.type == TYPE_CONSTANT || agg_p->operands->value.type == TYPE_INARITH)
	  && agg_p->accumulator_domain.value_dom != NULL);
}

/*
 * qdata_agg_share_args_equal () - do two aggregate arguments carry the identical
 *                                 value on every row?
 *   return: true when the regu trees are structurally the same computation
 *
 * Compares the trees conservatively, position by position. Constants must
 * reference the same DB_VALUE; arithmetic nodes must use the same whitelisted
 * operator with pairwise-equal operands in the same order. Domains must also
 * match at every node so both sides coerce identically. Functions, casts,
 * predicates, extra operands, and commutative reorderings compare unequal.
 * The comparison matches pt_aggregate_arg_eq ()'s structural semantics used for
 * GROUP BY argument deduplication.
 *
 * T_DIV is allowed because sharing only avoids duplicate evaluation; it does
 * not depend on whether the accumulator uses the fast path or the fallback.
 */
static bool
qdata_agg_share_args_equal (const regu_variable_node *arg, const regu_variable_node *other)
{
  if (arg == NULL || other == NULL)
    {
      return false;
    }

  /* the compiled domains: a value pointer's regus share its producer's execution domain, and arithmetic over equal
   * operands takes equal domains in an execution */
  if (arg->type != other->type || arg->domain != other->domain)
    {
      return false;
    }

  switch (arg->type)
    {
    case TYPE_CONSTANT:
      return (arg->value.dbvalptr != NULL && arg->value.dbvalptr == other->value.dbvalptr);

    case TYPE_INARITH:
    {
      const ARITH_TYPE *arith = arg->value.arithptr;
      const ARITH_TYPE *other_arith = other->value.arithptr;

      if (arith == NULL || other_arith == NULL || arith->opcode != other_arith->opcode
	  || arith->domain != other_arith->domain || arith->pred != NULL || other_arith->pred != NULL
	  || arith->thirdptr != NULL || other_arith->thirdptr != NULL)
	{
	  return false;
	}

      switch (arith->opcode)
	{
	case T_ADD:
	case T_SUB:
	case T_MUL:
	case T_DIV:
	  break;
	default:
	  return false;
	}

      return (qdata_agg_share_args_equal (arith->leftptr, other_arith->leftptr)
	      && qdata_agg_share_args_equal (arith->rightptr, other_arith->rightptr));
    }

    default:
      return false;
    }
}

/*
 * qdata_link_shared_accumulators () - let SUM and AVG over the same argument
 *                                     share one accumulator
 *   agg_list(in/out): aggregate list of the query
 *
 * SUM and AVG over the same argument accumulate the same sum, so the later
 * aggregate can reuse the earlier one's accumulator instead of accumulating
 * the value again. It records the owner's index and copies the accumulated
 * state at finalization before completing its own result.
 *
 * Aggregates share only when they compute the identical value on every row
 * (qdata_agg_share_args_equal ()), are plain SUM or AVG, and use the same
 * accumulator domain. The domains must already be resolved before this runs.
 */
void
qdata_link_shared_accumulators (cubxasl::aggregate_list_node *agg_list, const VAL_DESCR *vd)
{
  cubxasl::aggregate_list_node *agg_p, *acc_owner_p;
  int index, acc_owner_index;

  for (agg_p = agg_list, index = 0; agg_p != NULL; agg_p = agg_p->next, index++)
    {
      agg_p->accumulator.shared_from = 0;

      if (!qdata_agg_may_share_accumulator (agg_p, vd))
	{
	  continue;
	}

      for (acc_owner_p = agg_list, acc_owner_index = 0; acc_owner_p != agg_p;
	   acc_owner_p = acc_owner_p->next, acc_owner_index++)
	{
	  if (acc_owner_p->accumulator.shared_from == 0 && qdata_agg_may_share_accumulator (acc_owner_p, vd)
	      && acc_owner_p->accumulator_domain.value_dom == agg_p->accumulator_domain.value_dom
	      && qdata_agg_share_args_equal (&acc_owner_p->operands->value, &agg_p->operands->value))
	    {
	      agg_p->accumulator.shared_from = acc_owner_index + 1;
	      break;
	    }
	}
    }
}

/*
 * qdata_link_shared_accumulators_by_cell () - extend accumulator sharing to operands the
 *                                             compiled operand program evaluates into the
 *                                             same cell
 *   agg_list(in/out): aggregate list of the query (head carries the program)
 *
 * qdata_link_shared_accumulators () compares the operand regu trees, so SUM (a + b) and
 * AVG (b + a), or two operands whose literals are distinct plan nodes with the same value,
 * accumulate separately.  The compiled program (expr_compile.h) has already resolved such
 * operands to one cell -- common sub-expressions once, commuted operands, literals by value
 * -- and a root cell holds the operand's value for the row unconditionally, so two plain
 * SUM/AVG whose roots are the same cell compute the identical value on every row and may
 * share exactly like regu-equal ones.  Only adds links; runs on the first evaluation of
 * every execution, after the program was verified (or recompiled) for that execution's
 * bind types -- the unification of two roots can depend on them (a coercion step inserted
 * for one binding and not another), so a link is never taken from an earlier execution's
 * program.  Like the regu-based link it needs the accumulator domains resolved.
 *
 * Callers: qdata_evaluate_aggregate_list () (first evaluation of an execution) and the
 * BUILDVALUE end-of-execution link site in query_executor.c, where develop's
 * qdata_link_shared_accumulators () resets every link right before finalize and the cell
 * links must be re-derived (from the same program the rows used).  The parallel BUILDVALUE_OPT hook must NOT link by cell: its
 * write_finalize () merges a worker's accumulators into the coordinator's without
 * propagating shared sums first, and the coordinator (no program) would not know the link.
 * The parallel hash GROUP BY worker is fine: its partial groups leave through
 * qdata_save_agg_htable_to_list (), which propagates shared sums before flattening.
 */
void
qdata_link_shared_accumulators_by_cell (cubxasl::aggregate_list_node *agg_list, const VAL_DESCR *vd)
{
  cubxasl::aggregate_list_node *agg_p, *acc_owner_p;
  EXPR_PROG *prog;
  int index, acc_owner_index, root, owner_root;

  if (agg_list == NULL || agg_list->operand_prog_state != 1 || agg_list->operand_prog == NULL
      || agg_list->operand_prog_idx == NULL)
    {
      return;
    }
  prog = (EXPR_PROG *) agg_list->operand_prog;

  for (agg_p = agg_list, index = 0; agg_p != NULL; agg_p = agg_p->next, index++)
    {
      if (agg_p->accumulator.shared_from != 0 || agg_p->operand_prog_base < 0
	  || !qdata_agg_may_share_accumulator (agg_p, vd))
	{
	  continue;
	}
      root = agg_list->operand_prog_idx[agg_p->operand_prog_base];
      if (root < 0)
	{
	  continue;
	}

      for (acc_owner_p = agg_list, acc_owner_index = 0; acc_owner_p != agg_p;
	   acc_owner_p = acc_owner_p->next, acc_owner_index++)
	{
	  if (acc_owner_p->accumulator.shared_from != 0 || acc_owner_p->operand_prog_base < 0
	      || !qdata_agg_may_share_accumulator (acc_owner_p, vd)
	      || acc_owner_p->accumulator_domain.value_dom != agg_p->accumulator_domain.value_dom)
	    {
	      continue;
	    }
	  owner_root = agg_list->operand_prog_idx[acc_owner_p->operand_prog_base];
	  if (owner_root >= 0 && prog->root_cells[owner_root] == prog->root_cells[root])
	    {
	      agg_p->accumulator.shared_from = acc_owner_index + 1;
	      break;
	    }
	}
    }
}

/*
 * qdata_clear_value_array () - clear an array of db_values
 *   return: void
 *   values(in/out): array of values
 *   count(in): number of leading values to clear
 */
static void
qdata_clear_value_array (DB_VALUE *values, int count)
{
  for (int idx = 0; idx < count; idx++)
    {
      pr_clear_value (&values[idx]);
    }
}

/*
 * qdata_agg_operand_prog_ensure () - the list's compiled operand program for this execution
 *   return: the active program, or NULL when the operands are interpreted
 *   agg_list_p(in/out): the aggregate list; its head carries the program state
 *   val_desc_p(in): the execution's value descriptor
 *
 * The same lazy hook every consumer of the list makes before its first row -- compile on
 * first use (the XASL fixes the domains for every execution), recompile when the scan filter
 * it shares values with was recompiled, and derive the cell-based accumulator links once per
 * execution.  Pulled out of qdata_evaluate_aggregate_list () so that a page batch
 * (qdata_evaluate_aggregate_batch ()) and a parallel worker settle the program the same way.
 */
EXPR_PROG *
qdata_agg_operand_prog_ensure (cubthread::entry *thread_p, cubxasl::aggregate_list_node *agg_list_p,
			       val_descr *val_desc_p)
{
  EXPR_PROG *operand_prog = NULL;
  bool compiled_now = false;

  if (agg_list_p->operand_prog_state == 0)
    {
      qdata_agg_operand_prog_compile (thread_p, agg_list_p, val_desc_p);
      compiled_now = true;
    }
  if (agg_list_p->operand_prog_state == 1)
    {
      operand_prog = (EXPR_PROG *) agg_list_p->operand_prog;
      if (!expr_prog_share_current (operand_prog, agg_list_p->operand_prog_share_spec))
	{
	  /* the scan filter whose slots it reads was recompiled: recompile */
	  expr_prog_free (operand_prog);
	  free_and_init (agg_list_p->operand_prog_idx);
	  agg_list_p->operand_prog = NULL;
	  agg_list_p->operand_prog_state = 0;
	  qdata_agg_operand_prog_compile (thread_p, agg_list_p, val_desc_p);
	  operand_prog = (agg_list_p->operand_prog_state == 1) ? (EXPR_PROG *) agg_list_p->operand_prog : NULL;
	  compiled_now = true;
	}
    }
  if (operand_prog != NULL)
    {
      /* The program says which
       * operands are one and the same cell: let SUM/AVG over them share an accumulator.
       * Derived once per execution -- qdata_link_shared_accumulators () reset the links
       * at execution start -- from the program of THIS execution, never from a program a
       * later row may replace.  A hash GROUP BY entry created before this row keeps its
       * own links and accumulates such a pair separately (correct, just not shared). */
      unsigned long long stamp = EXPR_PROG_EXEC_STAMP (val_desc_p);

      if (compiled_now || (stamp != 0 && agg_list_p->operand_prog_link_stamp != stamp))
	{
	  qdata_link_shared_accumulators_by_cell (agg_list_p, val_desc_p);
	  agg_list_p->operand_prog_link_stamp = stamp;
	}
    }
  return operand_prog;
}

/*
 * qdata_agg_chunk_consume () - the aggregate node of a chunk chain: accumulate the chunk's selected rows
 *   return: NO_ERROR, or an error code
 *   node(in): its state is a QDATA_AGG_CHUNK_STATE
 */
int
qdata_agg_chunk_consume (cubthread::entry *thread_p, EXPR_CHUNK_NODE *node, EXPR_BATCH_PLAN *plan, EXPR_BATCH *batch)
{
  QDATA_AGG_CHUNK_STATE *st = (QDATA_AGG_CHUNK_STATE *) node->state;

  return qdata_evaluate_aggregate_batch (thread_p, st->agg_list, st->vd, plan, batch, st->skip_optimized, NULL);
}

/*
 * qdata_evaluate_aggregate_batch () - accumulate the rows of one page batch
 *   return: NO_ERROR, or an error code
 *   agg_list_p(in/out): the aggregate list (the accumulators are its nodes' own)
 *   val_desc_p(in): the execution's value descriptor
 *   plan(in): the batch plan built over this list (expr_batch.h)
 *   batch(in): the page batch expr_batch_run () evaluated
 *   skip_optimized(in): leave the aggregates the optimizer answered before the scan alone (the
 *                       serial loop's rule; a parallel worker accumulates them)
 *   alt_acc_list(in): the accumulators to take the rows instead of the nodes' own -- a hash GROUP BY's group
 *                     (qdata_group_accumulators ()), as qdata_evaluate_aggregate_list () takes them -- or NULL
 *   acc_cells(in): by aggregate, its place in alt_acc_list, or -1 for one that has none; NULL: the aggregate's own
 *
 * One typed loop per aggregate over the page's selected rows, where the row path makes one
 * call per row and aggregate.  What the row path does on a value's first arrival -- keep it
 * in acc->value, seed the word accumulator through qdata_aggregate_value_to_accumulator ()
 * -- happens here on the first value of the page the same way, as a DB_VALUE; the values
 * after it go straight into the word accumulator (expr_batch_agg_sum_rest ()).  MIN/MAX take
 * the page's extreme value in that one call; COUNT takes a count.
 */
int
qdata_evaluate_aggregate_batch (cubthread::entry *thread_p, cubxasl::aggregate_list_node *agg_list_p,
				val_descr *val_desc_p, EXPR_BATCH_PLAN *plan, const EXPR_BATCH *batch,
				bool skip_optimized, cubxasl::aggregate_accumulator *alt_acc_list,
				const short *acc_cells)
{
  cubxasl::aggregate_list_node *agg_p;
  int i, error;

  for (agg_p = agg_list_p, i = 0; agg_p != NULL; agg_p = agg_p->next, i++)
    {
      const int cell = (acc_cells != NULL) ? acc_cells[i] : i;
      if (cell < 0)
	{
	  continue;
	}
      cubxasl::aggregate_accumulator *accumulator = (alt_acc_list != NULL) ? &alt_acc_list[cell] : &agg_p->accumulator;
      DB_VALUE dbv;
      int pos = 0, cnt;
      INT64 n_added = 0;

      /* skip_optimized: the serial loop leaves an aggregate the optimizer answered before the
       * scan (is_answered) and an ended one alone; a parallel worker's loop accumulates them
       * like any other, and the coordinator takes the workers' sums */
      if (accumulator->shared_from > 0 || (skip_optimized && (agg_p->is_answered || agg_p->is_ended)))
	{
	  continue;
	}
      if (!expr_batch_agg_covered (plan, i))
	{
	  /* an internal fault, not the plan's content: ER_QPROC_INVALID_XASLNODE would have the client compile the
	   * statement again and run it (db_execute_and_keep_statement_local (), the CAS's recompile_statement ()),
	   * hiding it, so the generic error goes out here and below */
	  assert (false);
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
	  return ER_FAILED;
	}
      switch (agg_p->function)
	{
	case PT_COUNT_STAR:
	  accumulator->curr_cnt += batch->n_sel;
	  break;
	case PT_COUNT:
	  cnt = expr_batch_agg_count (plan, batch, i);
	  if (cnt > 0)
	    {
	      /* the row path keeps COUNT (x) in acc->value (qdata_aggregate_value_to_accumulator ())
	       * and the finalize reads it from there; curr_cnt is kept beside it as the row path does */
	      accumulator->curr_cnt += cnt;
	      db_make_bigint (accumulator->value, accumulator->curr_cnt);
	    }
	  break;
	case PT_SUM:
	case PT_AVG:
	  if (!accumulator->sum_acc.is_active
	      || accumulator->sum_acc.sum_type != sum_acc_agg_sum_type_for (expr_batch_agg_type (plan, i)))
	    {
	      /* the first value of the group (or an accumulator a spill emptied): the same call the
	       * row path makes for it, which keeps it in acc->value and seeds the word accumulator */
	      if (!expr_batch_agg_next_value (plan, batch, i, &pos, &dbv))
		{
		  break;		/* every value of the page is NULL */
		}
	      error = qdata_aggregate_value_to_accumulator (thread_p, accumulator, &agg_p->accumulator_domain,
		      agg_p->function, agg_p->domain, &dbv, false);
	      pr_clear_value (&dbv);
	      if (error != NO_ERROR)
		{
		  return error;
		}
	      accumulator->curr_cnt++;
	      if (!accumulator->sum_acc.is_active
		  || accumulator->sum_acc.sum_type != sum_acc_agg_sum_type_for (expr_batch_agg_type (plan, i)))
		{
		  /* the accumulator did not open in the vector's type: the plan admits only an aggregate whose node
		   * planned the word accumulator (accumulator_takes) over the vector's type, so this cannot happen */
		  assert (false);
		  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
		  return ER_FAILED;
		}
	    }
	  error = expr_batch_agg_sum_rest (plan, batch, i, pos, &accumulator->sum_acc, &n_added);
	  accumulator->curr_cnt += n_added;
	  if (error != NO_ERROR)
	    {
	      return error;
	    }
	  break;
	case PT_MIN:
	case PT_MAX:
	  cnt = expr_batch_agg_extremum (plan, batch, i, agg_p->function == PT_MIN, &dbv);
	  if (cnt > 0)
	    {
	      error = qdata_aggregate_value_to_accumulator (thread_p, accumulator, &agg_p->accumulator_domain,
		      agg_p->function, agg_p->domain, &dbv, false);
	      pr_clear_value (&dbv);
	      if (error != NO_ERROR)
		{
		  return error;
		}
	      accumulator->curr_cnt += cnt;
	    }
	  break;
	default:
	  assert (false);
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
	  return ER_FAILED;
	}
    }
  return NO_ERROR;
}

/*
 * qdata_evaluate_aggregate_scatter () - accumulate rows of one page batch, each into its own group
 *   return: NO_ERROR, or an error code
 *   agg_list_p(in): a hash GROUP BY's aggregate list
 *   plan(in), batch(in): the page batch expr_batch_run () evaluated
 *   rows(in): the batch rows, in row order
 *   accs(in): accs[t] is the accumulators of row t's group (qdata_group_accumulators ())
 *   acc_cells(in): by aggregate, its place in them, or -1 for one that has none
 *   n(in): the rows
 *   grown(out): grown[t] set when an accumulator of row t's group changed its value's size
 *
 * What qdata_evaluate_aggregate_batch () does a group at a time, done an aggregate at a time over rows of many
 * groups: a group's rows still go into it in row order, so its accumulators end as the row path leaves them.
 */
int
qdata_evaluate_aggregate_scatter (cubthread::entry *thread_p, cubxasl::aggregate_list_node *agg_list_p,
				  EXPR_BATCH_PLAN *plan, const EXPR_BATCH *batch, const int *rows,
				  cubxasl::aggregate_accumulator *const *accs, const short *acc_cells, int n,
				  unsigned char *grown)
{
  cubxasl::aggregate_list_node *agg_p;
  int i, t, pos, error;

  for (agg_p = agg_list_p, i = 0; agg_p != NULL; agg_p = agg_p->next, i++)
    {
      const int cell = acc_cells[i];

      if (cell < 0)
	{
	  /* an aggregate that shares another's accumulator is left to it, as qdata_evaluate_aggregate_batch () does */
	  continue;
	}
      if (!expr_batch_agg_covered (plan, i))
	{
	  assert (false);
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
	  return ER_FAILED;
	}
      if (agg_p->function == PT_MIN || agg_p->function == PT_MAX)
	{
	  for (t = 0; t < n; t++)
	    {
	      cubxasl::aggregate_accumulator *accumulator = &accs[t][cell];
	      DB_VALUE dbv;

	      if (!expr_batch_agg_value_at (plan, batch, i, rows[t], &dbv))
		{
		  continue;
		}
	      error = qdata_aggregate_value_to_accumulator (thread_p, accumulator, &agg_p->accumulator_domain,
		      agg_p->function, agg_p->domain, &dbv, false);
	      pr_clear_value (&dbv);
	      if (error != NO_ERROR)
		{
		  return error;
		}
	      accumulator->curr_cnt++;
	      grown[t] = 1;
	    }
	  continue;
	}
      for (pos = 0;;)
	{
	  cubxasl::aggregate_accumulator *accumulator;
	  DB_VALUE dbv;

	  error = expr_batch_agg_scatter (plan, batch, i, agg_p->function, rows, accs, cell, n, &pos, grown);
	  if (error != NO_ERROR)
	    {
	      return error;
	    }
	  if (pos >= n)
	    {
	      break;
	    }
	  /* the first value of row pos's group: the call the row path makes for it (qdata_evaluate_aggregate_batch ()) */
	  accumulator = &accs[pos][cell];
	  if (!expr_batch_agg_value_at (plan, batch, i, rows[pos], &dbv))
	    {
	      assert (false);
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
	      return ER_FAILED;
	    }
	  error = qdata_aggregate_value_to_accumulator (thread_p, accumulator, &agg_p->accumulator_domain,
		  agg_p->function, agg_p->domain, &dbv, false);
	  pr_clear_value (&dbv);
	  if (error != NO_ERROR)
	    {
	      return error;
	    }
	  accumulator->curr_cnt++;
	  grown[pos] = 1;
	  if (!accumulator->sum_acc.is_active
	      || accumulator->sum_acc.sum_type != sum_acc_agg_sum_type_for (expr_batch_agg_type (plan, i)))
	    {
	      assert (false);
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
	      return ER_FAILED;
	    }
	  pos++;
	}
    }
  return NO_ERROR;
}

/*
 * qdata_evaluate_aggregate_list () -
 *   return: NO_ERROR, or ER_code
 *   agg_list(in): aggregate expression node list
 *   val_desc_p(in): value descriptor
 *   alt_acc_list(in): alternate accumulator list
 *   acc_cells(in): by aggregate, its place in alt_acc_list, or -1 for one that has none; NULL: the aggregate's own
 *
 * Note: Evaluate given aggregate expression list.
 * Note2: If alt_acc_list is not provided, default accumulators will be used.
 *        Alternate accumulators can not be used for DISTINCT processing or
 *        the GROUP_CONCAT and MEDIAN function.
 */
/*
 * qdata_agg_operand_prog_compile () - lazily settle the operand expressions of a whole
 *				       aggregate list into one program (expr_compile.h)
 *
 * The program XASL generation compiled for the list (expr_agg_prog_settle ()); the server
 * compiles none itself.  Only plain accumulating functions participate
 * (expr_agg_roots ()): the operands of any aggregate the per-row loop may skip are left out
 * so the unconditional per-row program evaluation cannot change behavior.  Roots the
 * expression compiler cannot cover purely are excluded the same way (the compiler is
 * called without fallback roots), so every compiled step is side-effect free.
 *
 * The program evaluates the operands of EVERY participating aggregate before the
 * per-row loop accumulates the first one, whereas the interpreted loop fetches and
 * accumulates one aggregate at a time.  This is deliberate: one pass over the flat step
 * array is what removes the per-aggregate fetch dispatch, and it is what lets a
 * sub-expression shared by several aggregates (SUM (x * y), AVG (x * y)) compile to a
 * single step chain.  The only observable consequence is WHICH error a row that fails
 * twice reports: when accumulating aggregate i overflows on a row whose operand of a
 * later aggregate j also fails, the interpreter reports i's accumulate error and this
 * path reports j's operand error.  The row fails either way, and operand errors keep
 * their list order among themselves because roots are emitted in list order.
 *
 * Exported (not static) for the parallel BUILDVALUE_OPT accumulation loop, which
 * compiles each worker's clone the same way.
 */
void
qdata_agg_operand_prog_compile (cubthread::entry *thread_p, cubxasl::aggregate_list_node *agg_list_p,
				val_descr *val_desc_p)
{
  cubxasl::aggregate_list_node *agg_p;
  int *idx = NULL, *bases;
  int n_aggs = 0, k;
  EXPR_PROG *prog;

  agg_list_p->operand_prog_state = 2;	/* disabled unless everything below succeeds */

  for (agg_p = agg_list_p; agg_p != NULL; agg_p = agg_p->next)
    {
      n_aggs++;
    }
  cubmem::no_refusal scope (sizeof (int) * n_aggs);	/* nothing to tell an error by */
  bases = (int *) db_private_alloc (thread_p, sizeof (int) * n_aggs);
  if (bases == NULL)
    {
      return;
    }
  for (k = 0; k < n_aggs; k++)
    {
      bases[k] = -1;
    }

  /* the roots, and the program XASL generation compiled for them */
  prog = expr_agg_prog_settle (thread_p, agg_list_p, val_desc_p, &idx, bases);
  for (agg_p = agg_list_p, k = 0; agg_p != NULL; agg_p = agg_p->next, k++)
    {
      agg_p->operand_prog_base = bases[k];
    }
  db_private_free_and_init (thread_p, bases);
  if (prog == NULL)
    {
      return;
    }

  agg_list_p->operand_prog = prog;
  agg_list_p->operand_prog_idx = idx;
  agg_list_p->operand_prog_state = 1;

  /* a program that computes nothing (every covered operand is a plain column or a wired
   * constant) does nothing the fast path's own peek does not: the accumulator
   * (SUM_ACC, query_sum_accumulator.h) reads such an operand in place */
  if (prog->n_compute == 0 && prog->n_shared == 0)
    {
      expr_prog_free (prog);
      free_and_init (idx);
      agg_list_p->operand_prog = NULL;
      agg_list_p->operand_prog_idx = NULL;
      agg_list_p->operand_prog_state = 3;
    }
}

int
qdata_evaluate_aggregate_list (cubthread::entry *thread_p, cubxasl::aggregate_list_node *agg_list_p,
			       val_descr *val_desc_p, cubxasl::aggregate_accumulator *alt_acc_list,
			       bool use_desc_index, const short *acc_cells)
{
  cubxasl::aggregate_list_node *agg_p;
  cubxasl::aggregate_accumulator *accumulator;
  DB_VALUE *percentile_val = NULL;
  const PR_TYPE *pr_type_p;
  DB_TYPE dbval_type;
  int i, error;
  cubxasl::aggregate_percentile_info *percentile = NULL;
  DB_VALUE *db_value_p = NULL;
  EXPR_PROG *operand_prog = NULL;
  DB_VALUE stack_values[AGG_MAX_OPERANDS];
  int n_values = 0;

  if (agg_list_p != NULL)
    {
      operand_prog = qdata_agg_operand_prog_ensure (thread_p, agg_list_p, val_desc_p);
      /* every participating operand of the row is evaluated here, before any aggregate
       * accumulates; see qdata_agg_operand_prog_compile () for why and for the error
       * precedence this implies on a row that fails twice */
      if (operand_prog != NULL && expr_prog_eval (operand_prog, thread_p, val_desc_p, NULL, NULL) != NO_ERROR)
	{
	  return ER_FAILED;
	}
    }

  for (agg_p = agg_list_p, i = 0; agg_p != NULL; agg_p = agg_p->next, i++)
    {
      const int cell = (acc_cells != NULL) ? acc_cells[i] : i;

      if (cell < 0)
	{
	  /* it has nothing to accumulate, or shares an earlier one's */
	  continue;
	}
      /* determine accumulator */
      accumulator = (alt_acc_list != NULL ? &alt_acc_list[cell] : &agg_p->accumulator);

      if (agg_p->is_answered || agg_p->is_ended)
	{
	  continue;
	}

      if (accumulator->shared_from > 0)
	{
	  /* An earlier aggregate accumulates this same sum.
	   * The state is copied from it at finalize time. */
	  continue;
	}

      if (agg_p->function == PT_COUNT_STAR)
	{
	  /* increment and continue */
	  accumulator->curr_cnt++;
	  continue;
	}

      /*
       * the value of groupby_num() remains unchanged;
       * it will be changed while evaluating groupby_num predicates
       * against each group at 'xs_eval_grbynum_pred()'
       */
      if (agg_p->function == PT_GROUPBY_NUM)
	{
	  /* nothing to do with groupby_num() */
	  continue;
	}

      if (agg_p->function == PT_CUME_DIST || agg_p->function == PT_PERCENT_RANK)
	{
	  /* CUME_DIST and PERCENT_RANK use a REGU_VAR_LIST reguvar as operator and are treated in a special manner */
	  error = qdata_calculate_aggregate_cume_dist_percent_rank (thread_p, agg_p, val_desc_p);
	  if (error != NO_ERROR)
	    {
	      return error;
	    }

	  continue;
	}

      /* Fast path for a plain SUM/AVG over one operand. It has two layers.
       *
       *   outer, any type -- peek the operand and pass it to
       *                      qdata_aggregate_value_to_accumulator (), avoiding
       *                      the per-row DB_VALUE vector.
       *   inner, NUMERIC  -- evaluate the expression in the word domain and defer
       *                      rounding and packing to finalization.
       *
       * The outer layer preserves the general path's semantics: a plain SUM/AVG
       * reaches the same qdata_aggregate_value_to_accumulator () call. Other
       * aggregate-specific branches are excluded by qdata_agg_is_plain_sum_avg ().
       *
       * The inner layer is tried per row. A NUMERIC expression may fall back for one
       * row (division, a non-NUMERIC leaf, or overflow) and fuse again on the next.
       */
      if (qdata_agg_is_plain_sum_avg (agg_p))
	{
	  DB_VALUE *peek_val = NULL;
	  int prog_root = (operand_prog != NULL && agg_p->operand_prog_base >= 0)
			  ? agg_list_p->operand_prog_idx[agg_p->operand_prog_base] : -1;

	  if (prog_root >= 0)
	    {
	      /* The compiled operand program (expr_compile.h) evaluated this operand for the
	       * row already, together with every other operand of the list (shared
	       * sub-expressions once, the scan filter's values reused): read its cell.  The
	       * value then takes the same accumulator path as a peeked operand below. */
	      peek_val = expr_prog_value (operand_prog, prog_root);
	    }
	  else
	    {
	      if (accumulator->sum_acc.is_active && accumulator->sum_acc.sum_type == DB_TYPE_NUMERIC
		  && agg_p->operands->value.type == TYPE_INARITH)
		{
		  NUMERIC_AGG_EXPR_VAL cv;

		  if (qdata_agg_expr_eval_numeric (&agg_p->operands->value, &cv))
		    {
		      if (numeric_sum_acc_add_expr_val (&accumulator->sum_acc, &cv) != NO_ERROR)
			{
			  return ER_FAILED;
			}

		      accumulator->curr_cnt++;
		      continue;
		    }
		}

	      /* Peek the operand instead of copying it. For a marked arithmetic
	       * expression this also runs the fused evaluation in fetch_peek_arith (). */
	      if (fetch_peek_dbval (thread_p, &agg_p->operands->value, val_desc_p, NULL, NULL, NULL, &peek_val) !=
		  NO_ERROR)
		{
		  return ER_FAILED;
		}
	    }

	  if (DB_IS_NULL (peek_val))
	    {
	      continue;
	    }

	  /* an active typed accumulator takes the argument's type (accumulator_takes), every value's */
	  if (accumulator->sum_acc.is_active)
	    {
	      assert (accumulator->sum_acc.sum_type == sum_acc_agg_sum_type_for (DB_VALUE_DOMAIN_TYPE (peek_val)));
	      if (qdata_sum_acc_add_dbv (&accumulator->sum_acc, peek_val) != NO_ERROR)
		{
		  return ER_FAILED;
		}

	      accumulator->curr_cnt++;
	      continue;
	    }

	  error = qdata_aggregate_value_to_accumulator (thread_p, accumulator, &agg_p->accumulator_domain,
		  agg_p->function, agg_p->domain, peek_val, false);
	  if (error != NO_ERROR)
	    {
	      return error;
	    }

	  accumulator->curr_cnt++;
	  continue;
	}

      TP_DOMAIN *agg_domain = agg_p->domain;

      /* fetch operands value. aggregate regulator variable should only contain constants */
      REGU_VARIABLE_LIST operand = NULL;
      int opr_ordinal = agg_p->operand_prog_base;
      n_values = 0;
      for (operand = agg_p->operands; operand != NULL; operand = operand->next)
	{
	  if (n_values >= AGG_MAX_OPERANDS)
	    {
	      assert (false);
	      qdata_clear_value_array (stack_values, n_values);
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_INVALID_XASLNODE, 0);
	      return ER_FAILED;
	    }

	  // create an empty value
	  db_make_null (&stack_values[n_values]);
	  n_values++;

	  int prog_root = -1;
	  if (operand_prog != NULL && opr_ordinal >= 0)
	    {
	      prog_root = agg_list_p->operand_prog_idx[opr_ordinal++];
	    }

	  if (prog_root >= 0)
	    {
	      /* the compiled program evaluated this operand for the row already */
	      if (pr_clone_value (expr_prog_value (operand_prog, prog_root), &stack_values[n_values - 1]) != NO_ERROR)
		{
		  qdata_clear_value_array (stack_values, n_values);
		  return ER_FAILED;
		}
	    }
	  // fetch it
	  else if (fetch_copy_dbval (thread_p, &operand->value, val_desc_p, NULL, NULL, NULL,
				     &stack_values[n_values - 1]) != NO_ERROR)
	    {
	      qdata_clear_value_array (stack_values, n_values);
	      return ER_FAILED;
	    }
	}

      if (agg_p->flag.min_max_optimized)
	{
	  switch (agg_p->function)
	    {
	    case PT_MIN:
	      if (use_desc_index == agg_p->flag.part_key_descending)
		{
		  pr_clear_value (accumulator->value);
		  if (qdata_copy_to_accumulator (&agg_p->accumulator_domain, &stack_values[0], accumulator->value,
						 false) != NO_ERROR)
		    {
		      qdata_clear_value_array (stack_values, n_values);
		      return ER_FAILED;
		    }
		  agg_p->is_ended = true;
		  qdata_clear_value_array (stack_values, n_values);
		  continue;
		}

	      break;

	    case PT_MAX:
	      if (use_desc_index != agg_p->flag.part_key_descending)
		{
		  pr_clear_value (accumulator->value);
		  if (qdata_copy_to_accumulator (&agg_p->accumulator_domain, &stack_values[0], accumulator->value,
						 false) != NO_ERROR)
		    {
		      qdata_clear_value_array (stack_values, n_values);
		      return ER_FAILED;
		    }
		  agg_p->is_ended = true;
		  qdata_clear_value_array (stack_values, n_values);
		  continue;
		}
	      break;

	    default:
	      assert (false);
	      break;
	    }
	}

      /*
       * eliminate null values
       * consider only the first argument, because for the rest will depend on the function
       */
      db_value_p = &stack_values[0];
      if (DB_IS_NULL (db_value_p))
	{
	  /*
	   * for JSON_ARRAYAGG we need to include also NULL values in the result set
	   * so we need to construct a NULL JSON value
	   */
	  if (agg_p->function == PT_JSON_ARRAYAGG)
	    {
	      // this creates a new JSON_DOC with the type DB_JSON_NULL
	      JSON_DOC *null_doc = db_json_allocate_doc ();
	      if (null_doc == NULL)
		{
		  qdata_clear_value_array (stack_values, n_values);
		  return ER_OUT_OF_VIRTUAL_MEMORY;
		}
	      db_make_json (db_value_p, null_doc, true);
	    }
	  /*
	   * for JSON_OBJECTAGG we need to include keep track of key-value pairs
	   * the key can not be NULL so this will throw an error
	   * the value can be NULL and we will wrap this into a JSON with DB_JSON_NULL type in the next statement
	   */
	  else if (agg_p->function == PT_JSON_OBJECTAGG)
	    {
	      qdata_clear_value_array (stack_values, n_values);
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_JSON_OBJECT_NAME_IS_NULL, 0);
	      return ER_JSON_OBJECT_NAME_IS_NULL;
	    }
	  else
	    {
	      qdata_clear_value_array (stack_values, n_values);
	      continue;
	    }
	}

      /*
       * for JSON_OBJECTAGG, we wrap the second argument with a null JSON only if the value is NULL
       */
      if (agg_p->function == PT_JSON_OBJECTAGG)
	{
	  if (DB_IS_NULL (&stack_values[1]))
	    {
	      JSON_DOC *null_doc = db_json_allocate_doc ();
	      if (null_doc == NULL)
		{
		  qdata_clear_value_array (stack_values, n_values);
		  return ER_OUT_OF_VIRTUAL_MEMORY;
		}
	      db_make_json (&stack_values[1], null_doc, true);
	    }
	}

      /*
       * handle distincts by inserting each operand into a list file,
       * which will be distinct-ified and counted/summed/averaged
       * in qdata_finalize_aggregate_list ()
       */
      if (xasl_aggregate_uses_list (agg_p))
	{
	  /* convert domain to the median domains (number, date/time) to make 1,2,11 '1','2','11' result the same */
	  if (QPROC_IS_INTERPOLATION_FUNC (agg_p))
	    {
	      /* never be null type */
	      assert (!DB_IS_NULL (db_value_p));

	      error = qdata_update_agg_interpolation_func_value_and_domain (val_desc_p, agg_p, db_value_p);
	      if (error != NO_ERROR)
		{
		  qdata_clear_value_array (stack_values, n_values);
		  return ER_FAILED;
		}
	    }

	  if (agg_p->distinct_mem && !agg_p->distinct_listed)
	    {
	      bool kept;

	      error = qdata_distinct_mem_add (thread_p, val_desc_p, agg_p, db_value_p, &kept);
	      if (error != NO_ERROR || kept)
		{
		  qdata_clear_value_array (stack_values, n_values);
		  if (error != NO_ERROR)
		    {
		      return error;
		    }
		  continue;
		}
	      /* the values went to the list: this one follows them */
	    }

	  dbval_type = DB_VALUE_DOMAIN_TYPE (db_value_p);
	  pr_type_p = pr_type_from_id (dbval_type);

	  if (pr_type_p == NULL)
	    {
	      qdata_clear_value_array (stack_values, n_values);
	      return ER_FAILED;
	    }

	  /* the list assembler encodes the value for the list's column layout (a raw disk image would not match a
	   * VAR/DIRECT column) */
	  if (qfile_add_values_tuple_to_list (thread_p, agg_p->list_id, &db_value_p, 1) != NO_ERROR)
	    {
	      qdata_clear_value_array (stack_values, n_values);
	      return ER_FAILED;
	    }

	  qdata_clear_value_array (stack_values, n_values);

	  /* for PERCENTILE funcs, we have to check percentile value */
	  if (agg_p->function != PT_PERCENTILE_CONT && agg_p->function != PT_PERCENTILE_DISC)
	    {
	      continue;
	    }
	}

      if (QPROC_IS_INTERPOLATION_FUNC (agg_p))
	{
	  percentile = &agg_p->info.percentile;
	  /* when build value */
	  if (agg_p->function == PT_PERCENTILE_CONT || agg_p->function == PT_PERCENTILE_DISC)
	    {
	      assert (percentile->percentile_reguvar != NULL);

	      error = fetch_peek_dbval (thread_p, percentile->percentile_reguvar, val_desc_p, NULL, NULL, NULL,
					&percentile_val);
	      if (error != NO_ERROR)
		{
		  assert (er_errid () != NO_ERROR);

		  qdata_clear_value_array (stack_values, n_values);
		  return ER_FAILED;
		}
	    }

	  if (agg_p->accumulator.curr_cnt < 1)
	    {
	      if (agg_p->function == PT_PERCENTILE_CONT || agg_p->function == PT_PERCENTILE_DISC)
		{
		  /* XASL generation casts the ratio to DOUBLE: a NULL is the value without its type */
		  assert (DB_IS_NULL (percentile_val) || DB_VALUE_TYPE (percentile_val) == DB_TYPE_DOUBLE);
		  if (DB_IS_NULL (percentile_val))
		    {
		      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_INVALID_DATATYPE, 0);
		      return ER_FAILED;
		    }

		  percentile->cur_group_percentile = db_get_double (percentile_val);
		  if (percentile->cur_group_percentile < 0 || percentile->cur_group_percentile > 1)
		    {
		      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_PERCENTILE_FUNC_INVALID_PERCENTILE_RANGE, 1,
			      percentile->cur_group_percentile);
		      return ER_FAILED;
		    }
		}
	    }

	  /* clear value */
	  qdata_clear_value_array (stack_values, n_values);

	  /* percentile value check */
	  if (agg_p->function == PT_PERCENTILE_CONT || agg_p->function == PT_PERCENTILE_DISC)
	    {
	      if (DB_IS_NULL (percentile_val) || db_get_double (percentile_val) != percentile->cur_group_percentile)
		{
		  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_PERCENTILE_FUNC_PERCENTILE_CHANGED_IN_GROUP, 0);
		  return ER_FAILED;
		}
	    }
	}
      else if (agg_p->function == PT_GROUP_CONCAT)
	{
	  assert (alt_acc_list == NULL);

	  /* group concat function requires special care */
	  if (agg_p->accumulator.curr_cnt < 1)
	    {
	      error = qdata_group_concat_first_value (thread_p, val_desc_p, agg_p, db_value_p);
	    }
	  else
	    {
	      error = qdata_group_concat_value (thread_p, val_desc_p, agg_p, db_value_p);
	    }

	  /* increment tuple count */
	  agg_p->accumulator.curr_cnt++;

	  /* clear value */
	  qdata_clear_value_array (stack_values, n_values);

	  /* check error */
	  if (error != NO_ERROR)
	    {
	      return error;
	    }
	}
      else
	{
	  /* aggregate value */
	  error = qdata_aggregate_multiple_values_to_accumulator (thread_p, accumulator, &agg_p->accumulator_domain,
		  agg_p->function, agg_domain, stack_values, n_values);

	  /* increment tuple count */
	  accumulator->curr_cnt++;

	  /* clear values */
	  qdata_clear_value_array (stack_values, n_values);

	  /* handle error */
	  if (error != NO_ERROR)
	    {
	      return error;
	    }
	}
    }

  return NO_ERROR;
}

/*
 * qdata_evaluate_aggregate_optimize () -
 *   return:
 *   agg_ptr(in)        :
 *   hfid(in)   :
 *   super_oid(in): The super oid of a class. This should be used when dealing
 *		    with a partition class. It the index is a global index,
 *		    the min/max value from the partition in this case
 *		    will be retrieved from the heap.
 */
int
qdata_evaluate_aggregate_optimize (cubthread::entry *thread_p, cubxasl::aggregate_list_node *agg_p, HFID *hfid_p,
				   OID *super_oid)
{
  long long oid_count = 0, null_count = 0, key_count = 0;
  int flag_btree_stat_needed = true;

  if (!agg_p->is_answered)
    {
      return ER_FAILED;
    }

  if (hfid_p->vfid.fileid < 0)
    {
      return ER_FAILED;
    }

  if ((agg_p->function == PT_MIN) || (agg_p->function == PT_MAX))
    {
      flag_btree_stat_needed = false;
    }

  if (flag_btree_stat_needed)
    {
      if (BTID_IS_NULL (&agg_p->btid))
	{
	  return ER_FAILED;
	}

      if (btree_get_unique_statistics_for_count (thread_p, &agg_p->btid, &oid_count, &null_count, &key_count) !=
	  NO_ERROR)
	{
	  return ER_FAILED;
	}
    }

  switch (agg_p->function)
    {
    case PT_COUNT:
      if (agg_p->option == Q_ALL)
	{
	  db_make_bigint (agg_p->accumulator.value, oid_count - null_count);
	}
      else
	{
	  db_make_bigint (agg_p->accumulator.value, key_count);
	}
      break;

    case PT_COUNT_STAR:
      agg_p->accumulator.curr_cnt = oid_count;
      break;

    case PT_MIN:
      if (btree_find_min_or_max_key (thread_p, &agg_p->btid, agg_p->accumulator.value, true) != NO_ERROR)
	{
	  return ER_FAILED;
	}
      break;

    case PT_MAX:
      if (btree_find_min_or_max_key (thread_p, &agg_p->btid, agg_p->accumulator.value, false) != NO_ERROR)
	{
	  return ER_FAILED;
	}
      break;

    default:
      break;
    }

  return NO_ERROR;
}

bool
qdata_evaluate_aggregate_min_max_finished (cubthread::entry *thread_p, cubxasl::aggregate_list_node *agg_list_p)
{
  cubxasl::aggregate_list_node *agg_p;
  int i;

  for (agg_p = agg_list_p, i = 0; agg_p != NULL; agg_p = agg_p->next, i++)
    {
      if (! (agg_p->function == PT_MIN || agg_p->function == PT_MAX))
	{
	  assert (false);
	}
      if (!agg_p->is_ended)
	{
	  return false;
	}
    }
  return true;
}

/*
 * qdata_evaluate_aggregate_hierarchy () - aggregate evaluation optimization
 *					   across a class hierarchy
 * return : error code or NO_ERROR
 * thread_p (in)  : thread entry
 * agg_p (in)	  : aggregate to be evaluated
 * root_hfid (in) : HFID of the root class in the hierarchy
 * root_btid (in) : BTID of the root class in the hierarchy
 * helper (in)	  : hierarchy helper
 */
int
qdata_evaluate_aggregate_hierarchy (cubthread::entry *thread_p, cubxasl::aggregate_list_node *agg_p, HFID *root_hfid,
				    BTID *root_btid, hierarchy_aggregate_helper *helper, const VAL_DESCR *vd)
{
  int error = NO_ERROR, i, cmp = DB_EQ, cur_cnt = 0;
  DB_VALUE result;
  if (!agg_p->is_answered)
    {
      return ER_FAILED;
    }

  /* evaluate aggregate on the root class */
  error = qdata_evaluate_aggregate_optimize (thread_p, agg_p, root_hfid, NULL);
  if (error != NO_ERROR)
    {
      return error;
    }

  db_make_null (&result);
  error = pr_clone_value (agg_p->accumulator.value, &result);
  if (error != NO_ERROR)
    {
      return error;
    }

  pr_clear_value (agg_p->accumulator.value);
  /* iterate through classes in the hierarchy and merge aggregate values */
  for (i = 0; i < helper->count && error == NO_ERROR; i++)
    {
      if (!BTID_IS_NULL (&agg_p->btid))
	{
	  assert (helper->btids != NULL);
	  BTID_COPY (&agg_p->btid, &helper->btids[i]);
	}
      error = qdata_evaluate_aggregate_optimize (thread_p, agg_p, &helper->hfids[i], NULL);
      if (error != NO_ERROR)
	{
	  goto cleanup;
	}
      switch (agg_p->function)
	{
	case PT_COUNT:
	  /* add current value to result */
	  /* a COUNT merges two BIGINTs into its BIGINT domain by construction: nothing to convert */
	  assert (TP_DOMAIN_TYPE (agg_p->domain) == DB_TYPE_BIGINT);
	  error = qdata_arith_dbval (T_ADD, &domain_arith_bigint, agg_p->accumulator.value, &result, &result,
				     agg_p->domain, NULL);
	  pr_clear_value (agg_p->accumulator.value);
	  break;
	case PT_COUNT_STAR:
	  cur_cnt += agg_p->accumulator.curr_cnt;
	  break;
	case PT_MIN:
	  if (DB_IS_NULL (&result))
	    {
	      error = pr_clone_value (agg_p->accumulator.value, &result);
	      if (error != NO_ERROR)
		{
		  goto cleanup;
		}
	    }
	  else if (!DB_IS_NULL (agg_p->accumulator.value))
	    {
	      /* a class with no value (empty or all NULL) gives NULL: not a minimum */
	      cmp = eval_compare_values_resolved (thread_p, agg_p->merge_compare, NULL, agg_p->accumulator.value, &result,
						  1, NULL);
	      if (cmp == DB_LT)
		{
		  /* agg_p->value is lower than result so make it the new minimum */
		  pr_clear_value (&result);
		  error = pr_clone_value (agg_p->accumulator.value, &result);
		  if (error != NO_ERROR)
		    {
		      goto cleanup;
		    }
		}
	    }
	  break;

	case PT_MAX:
	  if (DB_IS_NULL (&result))
	    {
	      error = pr_clone_value (agg_p->accumulator.value, &result);
	      if (error != NO_ERROR)
		{
		  goto cleanup;
		}
	    }
	  else if (!DB_IS_NULL (agg_p->accumulator.value))
	    {
	      cmp = eval_compare_values_resolved (thread_p, agg_p->merge_compare, NULL, agg_p->accumulator.value, &result,
						  1, NULL);
	      if (cmp == DB_GT)
		{
		  /* agg_p->value is greater than result so make it the new maximum */
		  pr_clear_value (&result);
		  error = pr_clone_value (agg_p->accumulator.value, &result);
		  if (error != NO_ERROR)
		    {
		      goto cleanup;
		    }
		}
	    }
	  break;

	default:
	  break;
	}
      pr_clear_value (agg_p->accumulator.value);
    }

  if (agg_p->function == PT_COUNT_STAR)
    {
      agg_p->accumulator.curr_cnt = cur_cnt;
    }
  else
    {
      error = pr_clone_value (&result, agg_p->accumulator.value);
    }

cleanup:
  pr_clear_value (&result);

  if (!BTID_IS_NULL (&agg_p->btid))
    {
      /* restore btid of agg_p */
      BTID_COPY (&agg_p->btid, root_btid);
    }
  return error;
}

/*
 * qdata_agg_node_at () - nth node of an aggregate list
 *   return: the node, or NULL if the list is shorter
 */
static cubxasl::aggregate_list_node *
qdata_agg_node_at (cubxasl::aggregate_list_node *agg_list, int index)
{
  while (agg_list != NULL && index > 0)
    {
      agg_list = agg_list->next;
      index--;
    }

  return agg_list;
}

/*
 * qdata_propagate_shared_accumulators () - propagate accumulated sums to aggregates
 *                                          that share them
 *   return: NO_ERROR, or ER_code
 *   agg_list(in/out): aggregate list of the query
 *
 * Must run before finalization: AVG finalization transforms the sum into an
 * average, so a sharing SUM must receive its own copy of the accumulated state.
 * Each sharing aggregate gets a copy here and is finalized independently.
 */
static int
qdata_propagate_shared_accumulators (cubxasl::aggregate_list_node *agg_list)
{
  cubxasl::aggregate_list_node *agg_p, *acc_owner_p;

  for (agg_p = agg_list; agg_p != NULL; agg_p = agg_p->next)
    {
      if (agg_p->accumulator.shared_from <= 0)
	{
	  continue;
	}

      acc_owner_p = qdata_agg_node_at (agg_list, agg_p->accumulator.shared_from - 1);
      if (acc_owner_p == NULL)
	{
	  assert (false);
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_INVALID_XASLNODE, 0);
	  return ER_FAILED;
	}

      agg_p->accumulator.curr_cnt = acc_owner_p->accumulator.curr_cnt;
      agg_p->accumulator.sum_acc = acc_owner_p->accumulator.sum_acc;
      if (!acc_owner_p->accumulator.sum_acc.is_active)
	{
	  /* The owner's accumulator never went active, so whatever was
	   * accumulated lives in its value. Copy that too. */
	  pr_clear_value (agg_p->accumulator.value);
	  if (pr_clone_value (acc_owner_p->accumulator.value, agg_p->accumulator.value) != NO_ERROR)
	    {
	      return ER_FAILED;
	    }
	}
    }

  return NO_ERROR;
}

/*
 * qdata_finalize_aggregate_list () -
 *   return: NO_ERROR, or ER_code
 *   agg_list(in)       : Aggregate expression node list
 *
 * Note: Make the final evaluation on the aggregate expression list.
 */
int
qdata_finalize_aggregate_list (cubthread::entry *thread_p, cubxasl::aggregate_list_node *agg_list_p,
			       const VAL_DESCR *vd)
{
  int error = NO_ERROR;
  AGGREGATE_TYPE *agg_p;
  DB_VALUE sqr_val;
  DB_VALUE dbval;
  DB_VALUE xavgval, xavg_1val, x2avgval;
  DB_VALUE xavg2val, varval;
  DB_VALUE dval;
  double dtmp;
  QFILE_LIST_ID *list_id_p;
  QFILE_LIST_SCAN_ID scan_id;
  SCAN_CODE scan_code;
  QFILE_TUPLE_RECORD tuple_record = QFILE_TUPLE_RECORD_INITIALIZER;
  double dbl;

  error = qdata_propagate_shared_accumulators (agg_list_p);
  if (error != NO_ERROR)
    {
      return error;
    }

  db_make_null (&sqr_val);
  db_make_null (&dbval);
  db_make_null (&xavgval);
  db_make_null (&xavg_1val);
  db_make_null (&x2avgval);
  db_make_null (&xavg2val);
  db_make_null (&varval);
  db_make_null (&dval);

  for (agg_p = agg_list_p; agg_p != NULL; agg_p = agg_p->next)
    {
      TP_DOMAIN *tmp_domain_ptr = NULL;
      TP_DOMAIN *agg_domain = agg_p->domain;

      if (agg_p->function == PT_VARIANCE || agg_p->function == PT_STDDEV || agg_p->function == PT_VAR_POP
	  || agg_p->function == PT_STDDEV_POP || agg_p->function == PT_VAR_SAMP || agg_p->function == PT_STDDEV_SAMP)
	{
	  tmp_domain_ptr = tp_domain_resolve_default (DB_TYPE_DOUBLE);
	}

      /* set count-star aggregate values */
      if (agg_p->function == PT_COUNT_STAR)
	{
	  db_make_bigint (agg_p->accumulator.value, agg_p->accumulator.curr_cnt);
	}

      /* the value of groupby_num() remains unchanged; it will be changed while evaluating groupby_num predicates
       * against each group at 'xs_eval_grbynum_pred()' */
      if (agg_p->function == PT_GROUPBY_NUM)
	{
	  /* nothing to do with groupby_num() */
	  continue;
	}

      /* Turn the word accumulator into acc->value once, before any consumer
       * (AVG's division below, domain casts) reads it. This is the single rounding point. */
      if ((agg_p->function == PT_SUM || agg_p->function == PT_AVG) && agg_p->accumulator.sum_acc.is_active)
	{
	  error = qdata_sum_acc_finalize (&agg_p->accumulator.sum_acc, agg_p->accumulator.value);
	  if (error != NO_ERROR)
	    {
	      goto exit;
	    }
	}

      if (agg_p->function == PT_CUME_DIST)
	{
	  /* calculate the result for CUME_DIST */
	  dbl = (double) (agg_p->info.dist_percent.nlargers + 1) / (agg_p->accumulator.curr_cnt + 1);
	  assert (dbl <= 1.0 && dbl > 0.0);
	  db_make_double (agg_p->accumulator.value, dbl);

	  /* free const_array */
	  if (agg_p->info.dist_percent.const_array != NULL)
	    {
	      db_private_free_and_init (thread_p, agg_p->info.dist_percent.const_array);
	      agg_p->info.dist_percent.list_len = 0;
	    }
	  continue;
	}
      else if (agg_p->function == PT_PERCENT_RANK)
	{
	  /* calculate the result for PERCENT_RANK */
	  if (agg_p->accumulator.curr_cnt == 0)
	    {
	      dbl = 0.0;
	    }
	  else
	    {
	      dbl = (double) (agg_p->info.dist_percent.nlargers) / agg_p->accumulator.curr_cnt;
	    }
	  assert (dbl <= 1.0 && dbl >= 0.0);
	  db_make_double (agg_p->accumulator.value, dbl);

	  /* free const_array */
	  if (agg_p->info.dist_percent.const_array != NULL)
	    {
	      db_private_free_and_init (thread_p, agg_p->info.dist_percent.const_array);
	      agg_p->info.dist_percent.list_len = 0;
	    }
	  continue;
	}

      if (agg_p->distinct_mem && !agg_p->distinct_listed)
	{
	  /* a COUNT (DISTINCT) whose values stayed in memory: they are distinct already */
	  assert (agg_p->function == PT_COUNT);
	  db_make_bigint (agg_p->accumulator.value, agg_p->distinct_cnt);
	  agg_p->accumulator.curr_cnt = agg_p->distinct_cnt;
	  qdata_distinct_mem_clear (agg_p);
	}
      /* process list file for sum/avg/count distinct */
      else if (xasl_aggregate_uses_list (agg_p))
	{
	  if (!agg_p->is_answered)
	    {
	      /* the keys sort the list's column in its compiled domain (pt_set_interpolation_list_domain,
	       * pt_decide_aggregate_domains) */
	      list_id_p = qfile_sort_list (thread_p, agg_p->list_id, agg_p->sort_list, agg_p->option, false);

	      if (list_id_p != NULL && er_has_error ())
		{
		  /* Some unexpected errors (like ER_INTERRUPTED due to timeout) should be handled. */
		  qfile_close_list (thread_p, list_id_p);
		  qfile_destroy_list (thread_p, list_id_p);
		  list_id_p = NULL;
		  ASSERT_ERROR_AND_SET (error);
		  goto exit;
		}

	      if (list_id_p == NULL)
		{
		  if (!er_has_error ())
		    {
		      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
		    }

		  ASSERT_ERROR_AND_SET (error);
		  goto exit;
		}

	      agg_p->list_id = list_id_p;

	      if (agg_p->function == PT_COUNT)
		{
		  db_make_bigint (agg_p->accumulator.value, list_id_p->tuple_cnt);
		}
	      else
		{
		  /* scan list file, accumulating total for sum/avg */
		  error = qfile_open_list_scan (list_id_p, &scan_id);
		  if (error != NO_ERROR)
		    {
		      ASSERT_ERROR ();
		      qfile_close_list (thread_p, list_id_p);
		      qfile_destroy_list (thread_p, list_id_p);
		      goto exit;
		    }

		  /* median and percentile funcs don't need to read all rows */
		  if (list_id_p->tuple_cnt > 0 && QPROC_IS_INTERPOLATION_FUNC (agg_p))
		    {
		      error = qdata_aggregate_interpolation (thread_p, vd, agg_p, &scan_id);
		      if (error != NO_ERROR)
			{
			  ASSERT_ERROR ();
			  qfile_close_scan (thread_p, &scan_id);
			  qfile_close_list (thread_p, list_id_p);
			  qfile_destroy_list (thread_p, list_id_p);
			  goto exit;
			}
		    }
		  else
		    {
		      /* the first distinct value is taken as it is, the second added to it and every later one to the
		       * sum, with the operand coercions the node planned (distinct_coercion, operand_coercion) */
		      const bool sum_or_avg = agg_p->function == PT_SUM || agg_p->function == PT_AVG;
		      bool added = false;
		      while (true)
			{
			  scan_code = qfile_scan_list_next (thread_p, &scan_id, &tuple_record, PEEK);

			  if (scan_code == S_ERROR && er_has_error ())
			    {
			      /* Some unexpected errors (like ER_INTERRUPTED due to timeout) should be handled. */
			      ASSERT_ERROR_AND_SET (error);
			      qfile_close_scan (thread_p, &scan_id);
			      qfile_close_list (thread_p, list_id_p);
			      qfile_destroy_list (thread_p, list_id_p);
			      goto exit;
			    }

			  if (scan_code != S_SUCCESS)
			    {
			      break;
			    }

			  {
			    bool is_null;

			    (void) pr_clear_value (&dbval);
			    error = qfile_slot_read_column_value (&tuple_record, 0, list_id_p->type_list.domp[0], &dbval, true,
								  &is_null);
			    if (error == NO_ERROR && is_null)
			      {
				continue;
			      }
			  }
			  if (error != NO_ERROR)
			    {
			      ASSERT_ERROR ();
			      qfile_close_scan (thread_p, &scan_id);
			      qfile_close_list (thread_p, list_id_p);
			      qfile_destroy_list (thread_p, list_id_p);
			      goto exit;
			    }

			  if (agg_p->function == PT_AGG_BIT_AND || agg_p->function == PT_AGG_BIT_OR
			      || agg_p->function == PT_AGG_BIT_XOR)
			    {
			      error = qdata_aggregate_value_to_accumulator (thread_p, &agg_p->accumulator,
				      &agg_p->accumulator_domain, agg_p->function, agg_domain,
				      &dbval, false);
			      if (error != NO_ERROR)
				{
				  ASSERT_ERROR ();
				  (void) pr_clear_value (&dbval);
				  qfile_close_scan (thread_p, &scan_id);
				  qfile_close_list (thread_p, list_id_p);
				  qfile_destroy_list (thread_p, list_id_p);
				  goto exit;
				}
			      /* a zero count makes the accumulator take the value instead of combining with it */
			      agg_p->accumulator.curr_cnt++;
			      continue;
			    }

			  if (agg_p->function == PT_VARIANCE || agg_p->function == PT_STDDEV
			      || agg_p->function == PT_VAR_POP || agg_p->function == PT_STDDEV_POP
			      || agg_p->function == PT_VAR_SAMP || agg_p->function == PT_STDDEV_SAMP)
			    {
			      /* the list holds the argument's type: the converter into DOUBLE the node planned */
			      const TP_VALUE_CONVERTER into_double = agg_p->accumulator_domain.operand_coercion.conv[1];
			      if (into_double != NULL)
				{
				  DB_VALUE coerced;
				  db_make_null (&coerced);
				  const TP_DOMAIN_STATUS status = tp_value_convert (into_double, tmp_domain_ptr, &dbval,
								  &coerced);
				  if (status != DOMAIN_COMPATIBLE)
				    {
				      error = tp_domain_status_er_set (status, ARG_FILE_LINE, &dbval, tmp_domain_ptr);
				      (void) pr_clear_value (&coerced);
				      (void) pr_clear_value (&dbval);
				      qfile_close_scan (thread_p, &scan_id);
				      qfile_close_list (thread_p, list_id_p);
				      qfile_destroy_list (thread_p, list_id_p);
				      goto exit;
				    }
				  (void) pr_clear_value (&dbval);
				  dbval = coerced;
				}
			    }

			  if (DB_IS_NULL (agg_p->accumulator.value))
			    {
			      /* first iteration: can't add to a null agg_ptr->value */
			      const PR_TYPE *tmp_pr_type;
			      DB_TYPE dbval_type = DB_VALUE_DOMAIN_TYPE (&dbval);

			      tmp_pr_type = pr_type_from_id (dbval_type);
			      if (tmp_pr_type == NULL)
				{
				  ASSERT_ERROR_AND_SET (error);
				  (void) pr_clear_value (&dbval);
				  qfile_close_scan (thread_p, &scan_id);
				  qfile_close_list (thread_p, list_id_p);
				  qfile_destroy_list (thread_p, list_id_p);
				  goto exit;
				}

			      if (agg_p->function == PT_STDDEV || agg_p->function == PT_VARIANCE
				  || agg_p->function == PT_STDDEV_POP || agg_p->function == PT_VAR_POP
				  || agg_p->function == PT_STDDEV_SAMP || agg_p->function == PT_VAR_SAMP)
				{
				  error = qdata_arith_dbval (T_MUL, &domain_arith_double, &dbval, &dbval, &sqr_val, tmp_domain_ptr, NULL);
				  if (error != NO_ERROR)
				    {
				      ASSERT_ERROR ();
				      (void) pr_clear_value (&dbval);
				      qfile_close_scan (thread_p, &scan_id);
				      qfile_close_list (thread_p, list_id_p);
				      qfile_destroy_list (thread_p, list_id_p);
				      goto exit;
				    }

				  if (tmp_pr_type->setval (agg_p->accumulator.value2, &sqr_val, true) != NO_ERROR)
				    {
				      assert (false);
				      error = ER_FAILED;
				      goto exit;
				    }
				}
			      if (agg_p->function == PT_GROUP_CONCAT)
				{
				  error = qdata_group_concat_first_value (thread_p, vd, agg_p, &dbval);
				  if (error != NO_ERROR)
				    {
				      ASSERT_ERROR ();
				      (void) pr_clear_value (&dbval);
				      qfile_close_scan (thread_p, &scan_id);
				      qfile_close_list (thread_p, list_id_p);
				      qfile_destroy_list (thread_p, list_id_p);
				      goto exit;
				    }
				}
			      else
				{
				  if (tmp_pr_type->setval (agg_p->accumulator.value, &dbval, true) != NO_ERROR)
				    {
				      ASSERT_ERROR_AND_SET (error);
				      (void) pr_clear_value (&dbval);
				      qfile_close_scan (thread_p, &scan_id);
				      qfile_close_list (thread_p, list_id_p);
				      qfile_destroy_list (thread_p, list_id_p);
				      goto exit;
				    }
				}
			    }
			  else
			    {
			      if (agg_p->function == PT_STDDEV || agg_p->function == PT_VARIANCE
				  || agg_p->function == PT_STDDEV_POP || agg_p->function == PT_VAR_POP
				  || agg_p->function == PT_STDDEV_SAMP || agg_p->function == PT_VAR_SAMP)
				{
				  error = qdata_arith_dbval (T_MUL, &domain_arith_double, &dbval, &dbval, &sqr_val, tmp_domain_ptr, NULL);
				  if (error != NO_ERROR)
				    {
				      ASSERT_ERROR ();
				      (void) pr_clear_value (&dbval);
				      qfile_close_scan (thread_p, &scan_id);
				      qfile_close_list (thread_p, list_id_p);
				      qfile_destroy_list (thread_p, list_id_p);
				      goto exit;
				    }

				  error = qdata_arith_dbval (T_ADD, &domain_arith_double, agg_p->accumulator.value2, &sqr_val,
							     agg_p->accumulator.value2, tmp_domain_ptr, NULL);
				  if (error != NO_ERROR)
				    {
				      ASSERT_ERROR ();
				      (void) pr_clear_value (&dbval);
				      (void) pr_clear_value (&sqr_val);
				      qfile_close_scan (thread_p, &scan_id);
				      qfile_close_list (thread_p, list_id_p);
				      qfile_destroy_list (thread_p, list_id_p);
				      goto exit;
				    }
				}

			      if (agg_p->function == PT_GROUP_CONCAT)
				{
				  error = qdata_group_concat_value (thread_p, vd, agg_p, &dbval);
				  if (error != NO_ERROR)
				    {
				      ASSERT_ERROR ();
				      (void) pr_clear_value (&dbval);
				      qfile_close_scan (thread_p, &scan_id);
				      qfile_close_list (thread_p, list_id_p);
				      qfile_destroy_list (thread_p, list_id_p);
				      goto exit;
				    }
				}
			      else
				{

				  const cubxasl::aggregate_accumulator_domain *acc_dom = &agg_p->accumulator_domain;
				  /* the sum in value_dom, cast to agg_p->domain at the end; an AVG over a NUMERIC keeps
				   * the sum floating */
				  TP_DOMAIN *domain_ptr =
					  tmp_domain_ptr != NULL ? tmp_domain_ptr
					  : agg_p->function == PT_AVG && acc_dom->value_dom != NULL
					  && TP_DOMAIN_TYPE (acc_dom->value_dom) == DB_TYPE_NUMERIC ? NULL : acc_dom->value_dom;

				  /* a STDDEV / VARIANCE adds two DOUBLEs by construction */
				  const DOMAIN_OPERAND_COERCION *coercion =
					  added ? &acc_dom->operand_coercion : &acc_dom->distinct_coercion;
				  error = qdata_coerce_arith_operands (T_ADD,
								       sum_or_avg ? coercion->conv : NULL,
								       coercion->operand_domain,
								       sum_or_avg ? &coercion->arith : &domain_arith_double,
								       agg_p->accumulator.value, &dbval,
								       agg_p->accumulator.value, domain_ptr,
								       sum_or_avg && domain_ptr != NULL
								       ? coercion->result : NULL);
				  added = true;
				  if (error != NO_ERROR)
				    {
				      ASSERT_ERROR ();
				      (void) pr_clear_value (&dbval);
				      qfile_close_scan (thread_p, &scan_id);
				      qfile_close_list (thread_p, list_id_p);
				      qfile_destroy_list (thread_p, list_id_p);
				      goto exit;
				    }
				}
			    }
			}	/* while (true) */
		    }

		  qfile_close_scan (thread_p, &scan_id);
		  agg_p->accumulator.curr_cnt = list_id_p->tuple_cnt;
		}
	    }

	  /* close and destroy temporary list files */
	  qfile_close_list (thread_p, agg_p->list_id);
	  qfile_destroy_list (thread_p, agg_p->list_id);
	}

      if (agg_p->function == PT_GROUP_CONCAT && !DB_IS_NULL (agg_p->accumulator.value))
	{
	  db_string_fix_string_size (agg_p->accumulator.value);
	}
      /* compute averages */
      if (agg_p->accumulator.curr_cnt > 0
	  && (agg_p->function == PT_AVG || agg_p->function == PT_STDDEV || agg_p->function == PT_VARIANCE
	      || agg_p->function == PT_STDDEV_POP || agg_p->function == PT_VAR_POP || agg_p->function == PT_STDDEV_SAMP
	      || agg_p->function == PT_VAR_SAMP))
	{
	  TP_DOMAIN *double_domain_ptr = tp_domain_resolve_default (DB_TYPE_DOUBLE);

	  /* compute AVG(X) = SUM(X)/COUNT(X), with the division's operand coercion the node planned */
	  (void) pr_clear_value (&dbval);
	  db_make_double (&dbval, agg_p->accumulator.curr_cnt);
	  const DOMAIN_OPERAND_COERCION *divide = &agg_p->accumulator_domain.divide_coercion;
	  error = qdata_coerce_arith_operands (T_DIV, divide->conv, divide->operand_domain, &divide->arith,
					       agg_p->accumulator.value, &dbval, &xavgval, double_domain_ptr, divide->result);
	  if (error != NO_ERROR)
	    {
	      ASSERT_ERROR ();
	      goto exit;
	    }

	  if (agg_p->function == PT_AVG)
	    {
	      /* the division's result domain made it a DOUBLE */
	      assert (DB_IS_NULL (&xavgval) || DB_VALUE_DOMAIN_TYPE (&xavgval) == DB_TYPE_DOUBLE);
	      (void) pr_clear_value (agg_p->accumulator.value);
	      (void) pr_clone_value (&xavgval, agg_p->accumulator.value);
	      continue;
	    }

	  if (agg_p->function == PT_STDDEV_SAMP || agg_p->function == PT_VAR_SAMP)
	    {
	      /* compute SUM(X^2) / (n-1) */
	      if (agg_p->accumulator.curr_cnt > 1)
		{
		  db_make_double (&dbval, agg_p->accumulator.curr_cnt - 1);
		}
	      else
		{
		  /* when not enough samples, return NULL */
		  db_make_null (agg_p->accumulator.value);
		  continue;
		}
	    }
	  else
	    {
	      assert (agg_p->function == PT_STDDEV || agg_p->function == PT_STDDEV_POP || agg_p->function == PT_VARIANCE
		      || agg_p->function == PT_VAR_POP);
	      /* compute SUM(X^2) / n */
	      db_make_double (&dbval, agg_p->accumulator.curr_cnt);
	    }

	  error = qdata_arith_dbval (T_DIV, &domain_arith_double, agg_p->accumulator.value2, &dbval, &x2avgval,
				     double_domain_ptr, NULL);
	  if (error != NO_ERROR)
	    {
	      ASSERT_ERROR ();
	      goto exit;
	    }

	  /* compute {SUM(X) / (n)} OR {SUM(X) / (n-1)} for xxx_SAMP agg */
	  error = qdata_arith_dbval (T_DIV, &domain_arith_double, agg_p->accumulator.value, &dbval, &xavg_1val,
				     double_domain_ptr, NULL);
	  if (error != NO_ERROR)
	    {
	      ASSERT_ERROR ();
	      goto exit;
	    }

	  /* compute AVG(X) * {SUM(X) / (n)} , AVG(X) * {SUM(X) / (n-1)} for xxx_SAMP agg */
	  error = qdata_arith_dbval (T_MUL, &domain_arith_double, &xavgval, &xavg_1val, &xavg2val, double_domain_ptr, NULL);
	  if (error != NO_ERROR)
	    {
	      ASSERT_ERROR ();
	      goto exit;
	    }

	  /* compute VAR(X) = SUM(X^2)/(n) - AVG(X) * {SUM(X) / (n)} OR VAR(X) = SUM(X^2)/(n-1) - AVG(X) * {SUM(X) /
	   * (n-1)} for xxx_SAMP aggregates */
	  error = qdata_arith_dbval (T_SUB, &domain_arith_double, &x2avgval, &xavg2val, &varval, double_domain_ptr, NULL);
	  if (error != NO_ERROR)
	    {
	      ASSERT_ERROR ();
	      goto exit;
	    }

	  if (agg_p->function == PT_VARIANCE || agg_p->function == PT_STDDEV || agg_p->function == PT_VAR_POP
	      || agg_p->function == PT_STDDEV_POP || agg_p->function == PT_VAR_SAMP
	      || agg_p->function == PT_STDDEV_SAMP)
	    {
	      pr_clone_value (&varval, agg_p->accumulator.value);
	    }

	  if (agg_p->function == PT_STDDEV || agg_p->function == PT_STDDEV_POP || agg_p->function == PT_STDDEV_SAMP)
	    {
	      /* the subtraction's result domain made the variance a DOUBLE */
	      assert (DB_VALUE_DOMAIN_TYPE (&varval) == DB_TYPE_DOUBLE);
	      dtmp = db_get_double (&varval);

	      /* mathematically, dtmp should be zero or positive; however, due to some precision errors, in some cases
	       * it can be a very small negative number of which we cannot extract the square root */
	      dtmp = (dtmp < 0.0f ? 0.0f : dtmp);

	      dtmp = sqrt (dtmp);
	      db_make_double (&dval, dtmp);

	      pr_clone_value (&dval, agg_p->accumulator.value);
	    }
	}

      /* Resolve the final result of aggregate function. Since the evaluation value might be changed to keep the
       * precision during the aggregate function evaluation, for example, use DOUBLE instead FLOAT, we need to cast the
       * result to the original domain. */
      const TP_DOMAIN *value_dom = agg_p->accumulator_domain.value_dom;
      if (agg_p->function == PT_SUM && agg_domain != value_dom)
	{
	  /* the sum in value_dom - a single distinct FLOAT, held as it is, casts to the FLOAT it is - with the converter
	   * the node planned */
	  const TP_DOMAIN_STATUS status =
		  tp_value_cast_with_converter (agg_p->accumulator.value, agg_p->accumulator.value, agg_domain, true,
						TP_DOMAIN_TYPE (value_dom), agg_p->accumulator_domain.final_conv);
	  error = status == DOMAIN_COMPATIBLE ? NO_ERROR
		  : tp_domain_status_er_set (status, ARG_FILE_LINE, agg_p->accumulator.value, agg_domain);
	  if (error != NO_ERROR)
	    {
	      ASSERT_ERROR ();
	      return ER_FAILED;
	    }
	}

      /* the only distinct value is not converted through addition */
      if (agg_p->function == PT_SUM)
	{
	  numeric_db_value_to_float_domain (agg_p->accumulator.value, agg_domain);
	}
    }

exit:
  if (error != NO_ERROR)
    {
      // make sure all list ids are cleared
      for (agg_p = agg_list_p; agg_p != NULL; agg_p = agg_p->next)
	{
	  qfile_close_list (thread_p, agg_p->list_id);
	  qfile_destroy_list (thread_p, agg_p->list_id);
	}
    }

  (void) pr_clear_value (&dbval);

  return error;
}

/*
 * qdata_calculate_aggregate_cume_dist_percent_rank () -
 *   return: NO_ERROR, or ER_code
 *   agg_p(in): aggregate type
 *   val_desc_p(in):
 *
 */
int
qdata_calculate_aggregate_cume_dist_percent_rank (cubthread::entry *thread_p, cubxasl::aggregate_list_node *agg_p,
    VAL_DESCR *val_desc_p)
{
  DB_VALUE *val_node, **val_node_p;
  int *len;
  int i, nloops, cmp;
  REGU_VARIABLE_LIST regu_var_list, regu_var_node, regu_tmp_node;
  AGGREGATE_DIST_PERCENT_INFO *info_p;
  SORT_LIST *sort_p;
  SORT_ORDER s_order;
  SORT_NULLS s_nulls;

  assert (agg_p != NULL && agg_p->sort_list != NULL && agg_p->operands->value.type == TYPE_REGU_VAR_LIST);

  regu_var_list = agg_p->operands->value.value.regu_var_list;
  info_p = &agg_p->info.dist_percent;
  assert (regu_var_list != NULL && info_p != NULL);

  sort_p = agg_p->sort_list;
  assert (sort_p != NULL);

  /* for the first time, init */
  if (agg_p->accumulator.curr_cnt == 0)
    {
      /* first split the const list and type list: CUME_DIST and PERCENT_RANK is defined as: CUME_DIST( const_list)
       * WITHIN GROUP (ORDER BY type_list) ...  const list: the hypothetical values for calculation type list: field
       * name given in the ORDER BY clause; All these information is store in the agg_p->operand.value.regu_var_list;
       * First N values are type_list, and the last N values are const_list. */
      assert (info_p->list_len == 0 && info_p->const_array == NULL);

      regu_var_node = regu_tmp_node = regu_var_list;
      len = &info_p->list_len;
      info_p->nlargers = 0;
      nloops = 0;

      /* find the length of the type list and const list */
      while (regu_tmp_node)
	{
	  ++nloops;
	  regu_var_node = regu_var_node->next;
	  regu_tmp_node = regu_tmp_node->next->next;
	}
      *len = nloops;

      /* memory alloc for const array */
      assert (info_p->const_array == NULL);
      info_p->const_array = (DB_VALUE **) db_private_alloc (thread_p, nloops * sizeof (DB_VALUE *));

      if (info_p->const_array == NULL)
	{
	  goto exit_on_error;
	}

      /* now we have found the start of the const list, fetch DB_VALUE from the list into info.dist_percent */
      for (i = 0; i < nloops; i++)
	{
	  val_node_p = &info_p->const_array[i];
	  /* in the ORDER BY item's domain: XASL generation cast the value into it */
	  if (fetch_peek_dbval (thread_p, &regu_var_node->value, val_desc_p, NULL, NULL, NULL, val_node_p) != NO_ERROR)
	    {
	      goto exit_on_error;
	    }

	  regu_var_node = regu_var_node->next;
	}
    }

  /* comparing the values of type list and const list */
  assert (info_p->list_len != 0 && info_p->const_array != NULL);

  regu_var_node = regu_var_list;
  cmp = 0;
  nloops = info_p->list_len;

  for (i = 0; i < nloops; i++)
    {
      /* Note: To handle 'nulls first/last', we need to compare NULLs values */
      s_order = sort_p->s_order;
      s_nulls = sort_p->s_nulls;
      sort_p = sort_p->next;

      if (fetch_peek_dbval (thread_p, &regu_var_node->value, val_desc_p, NULL, NULL, NULL, &val_node) != NO_ERROR)
	{
	  goto exit_on_error;
	}

      /* compare the value and find the order in asc or desc */
      if (DB_IS_NULL (val_node) && DB_IS_NULL (info_p->const_array[i]))
	{
	  /* NULL and NULL comparison */
	  cmp = DB_EQ;
	}
      else if (!DB_IS_NULL (val_node) && DB_IS_NULL (info_p->const_array[i]))
	{
	  /* non-NULL and NULL comparison */
	  if (s_nulls == S_NULLS_LAST)
	    {
	      cmp = DB_LT;
	    }
	  else
	    {
	      cmp = DB_GT;
	    }
	}
      else if (DB_IS_NULL (val_node) && !DB_IS_NULL (info_p->const_array[i]))
	{
	  /* NULL and non-NULL comparison */
	  if (s_nulls == S_NULLS_LAST)
	    {
	      cmp = DB_GT;
	    }
	  else
	    {
	      cmp = DB_LT;
	    }
	}
      else
	{
	  /* non-NULL values comparison, in the ORDER BY item's domain the constant was coerced into */
	  const TP_DOMAIN *order_domain = regu_var_node->value.domain;
	  assert (TP_DOMAIN_TYPE (order_domain) != DB_TYPE_VARIABLE);
	  cmp = order_domain->type->cmpval (val_node, info_p->const_array[i], 1, 0, NULL, order_domain->collation_id);

	  if (cmp == DB_UNK && er_errid () == ER_OUT_OF_VIRTUAL_MEMORY)
	    {
	      goto exit_on_error;
	    }
	  assert (cmp != DB_UNK);
	}

      if (cmp != DB_EQ)
	{
	  if (s_order == S_DESC)
	    {
	      /* in a descend order */
	      cmp = -cmp;
	    }
	  break;
	}
      /* equal, compare next value */
      regu_var_node = regu_var_node->next;
    }

  switch (agg_p->function)
    {
    case PT_CUME_DIST:
      if (cmp <= 0)
	{
	  info_p->nlargers++;
	}
      break;
    case PT_PERCENT_RANK:
      if (cmp < 0)
	{
	  info_p->nlargers++;
	}
      break;
    default:
      goto exit_on_error;
    }

  agg_p->accumulator.curr_cnt++;

  return NO_ERROR;

exit_on_error:
  /* error! free const_array */
  if (agg_p->info.dist_percent.const_array != NULL)
    {
      db_private_free_and_init (thread_p, agg_p->info.dist_percent.const_array);
    }
  return ER_FAILED;
}

/*
 * qdata_alloc_agg_hkey () - allocate new hash aggregate key
 *   returns: pointer to new structure or NULL on error
 *   thread_p(in): thread
 *   val_cnt(in): size of key
 *   alloc_vals(in): if true will allocate dbvalues
 *   compares(in): per key column, the domain its values compare in (the context's key_compares)
 */
aggregate_hash_key *
qdata_alloc_agg_hkey (cubthread::entry *thread_p, int val_cnt, bool alloc_vals, const tp_domain **compares)
{
  aggregate_hash_key *key;
  int i;

  key = (aggregate_hash_key *) db_private_alloc (thread_p, sizeof (aggregate_hash_key));
  if (key == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (aggregate_hash_key));
      return NULL;
    }

  key->values = (DB_VALUE **) db_private_alloc (thread_p, sizeof (DB_VALUE *) * val_cnt);
  if (key->values == NULL)
    {
      db_private_free (thread_p, key);
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (DB_VALUE *) * val_cnt);
      return NULL;
    }

  if (alloc_vals)
    {
      for (i = 0; i < val_cnt; i++)
	{
	  key->values[i] = pr_make_value ();
	}
    }

  key->val_count = val_cnt;
  key->free_values = alloc_vals;
  key->compares = compares;
  key->hash = 0;
  return key;
}

/*
 * qdata_free_agg_hkey () - free hash aggregate key
 *   thread_p(in): thread
 *   key(in): aggregate hash key
 */
void
qdata_free_agg_hkey (cubthread::entry *thread_p, aggregate_hash_key *key)
{
  int i = 0;

  if (key == NULL)
    {
      return;
    }
  if (key->values != NULL)
    {
      if (key->free_values)
	{
	  for (i = 0; i < key->val_count; i++)
	    {
	      if (key->values[i])
		{
		  pr_free_value (key->values[i]);
		}
	    }
	}

      /* free values array */
      db_private_free (thread_p, key->values);
    }

  /* free structure */
  db_private_free (thread_p, key);
}

/*
 * qdata_alloc_agg_hkey () - allocate new hash aggregate key
 *   returns: pointer to new structure or NULL on error
 *   thread_p(in): thread
 */
aggregate_hash_value *
qdata_alloc_agg_hvalue (cubthread::entry *thread_p, int func_cnt, cubxasl::aggregate_list_node *g_agg_list)
{
  aggregate_hash_value *value;
  int i;
  cubxasl::aggregate_list_node *agg_p;

  /* alloc structure */
  value = (aggregate_hash_value *) db_private_alloc (thread_p, sizeof (aggregate_hash_value));
  if (value == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (aggregate_hash_value));
      return NULL;
    }

  if (func_cnt > 0)
    {
      value->accumulators =
	      (cubxasl::aggregate_accumulator *) db_private_alloc (thread_p,
		  sizeof (cubxasl::aggregate_accumulator) * func_cnt);
      if (value->accumulators == NULL)
	{
	  db_private_free (thread_p, value);
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
		  sizeof (cubxasl::aggregate_accumulator) * func_cnt);
	  return NULL;
	}
    }
  else
    {
      value->accumulators = NULL;
    }

  value->func_count = func_cnt;
  /* alloc DB_VALUEs */
  for (i = 0; i < func_cnt; i++)
    {
      value->accumulators[i].value = pr_make_value ();
      value->accumulators[i].value2 = pr_make_value ();
      value->accumulators[i].sum_acc.is_active = false;
      value->accumulators[i].shared_from = 0;
    }
  /* initialize accumulators.value */
  for (i = 0, agg_p = g_agg_list; agg_p != NULL; agg_p = agg_p->next, i++)
    {
      /* accumulator sharing was decided per query; each group's array inherits it */
      value->accumulators[i].shared_from = agg_p->accumulator.shared_from;

      /* CAUTION : if modify initializing ACC's value then should change qdata_initialize_aggregate_list() */
      if (agg_p->function == PT_GROUPBY_NUM)
	{
	  /* nothing to do with groupby_num() */
	  continue;
	}
      value->accumulators[i].curr_cnt = 0;

      /* This set is made, because if class is empty, aggregate results should return NULL, except count(*) and count */
      if (agg_p->function == PT_COUNT_STAR || agg_p->function == PT_COUNT)
	{
	  db_make_bigint (value->accumulators[i].value, 0);
	}
    }

  /* initialize counter */
  value->tuple_count = 0;

  /* initialize tuple */
  value->first_tuple = QFILE_TUPLE_RECORD_INITIALIZER;

  return value;
}

/*
 * qdata_free_agg_hkey () - free hash aggregate key
 *   thread_p(in): thread
 *   key(in): aggregate hash key
 */
void
qdata_free_agg_hvalue (cubthread::entry *thread_p, aggregate_hash_value *value)
{
  int i = 0;

  if (value == NULL)
    {
      return;
    }

  /* free values */
  if (value->accumulators != NULL)
    {
      for (i = 0; i < value->func_count; i++)
	{
	  if (value->accumulators[i].value != NULL)
	    {
	      pr_free_value (value->accumulators[i].value);
	    }

	  if (value->accumulators[i].value2 != NULL)
	    {
	      pr_free_value (value->accumulators[i].value2);
	    }
	}

      db_private_free (thread_p, value->accumulators);
    }

  /* free tuple */
  value->first_tuple.size = 0;
  if (value->first_tuple.tpl != NULL)
    {
      db_private_free (thread_p, value->first_tuple.tpl);
    }

  /* free structure */
  db_private_free (thread_p, value);
}

/* ---------------------------------------------------------------------------------------- */
/* the groups' slab (query_aggregate.hpp) */

/* Blocks of block_size bytes are bumped out of chunks on the thread's private heap, a freed block's first word links
 * the free list.  One thread makes, uses and destroys a slab. */
#define QDATA_SLAB_CHUNK (256 * 1024 - 64)	/* four of them fit a 1 MB extent of the heap */
#define QDATA_SLAB_FIRST_CHUNK (4 * 1024 - 64)	/* later ones as large as all before, up to QDATA_SLAB_CHUNK */

#define QDATA_SLAB_ALIGNMENT (16)	/* the heap's */
#define QDATA_ALLOC_HEADER (16)	/* what the allocator keeps with a buffer */

/* the head of a chunk; the blocks follow */
struct agg_slab_chunk
{
  agg_slab_chunk *prev;
};
#define QDATA_SLAB_CHUNK_HEADER DB_ALIGN (sizeof (agg_slab_chunk), QDATA_SLAB_ALIGNMENT)

/* where an aggregate's value is */
#define QDATA_SLAB_NO_VALUE (-1)	/* in the accumulator: a SUM/AVG's typed sum, or nothing */
#define QDATA_SLAB_COUNT_VALUE (-2)	/* COUNT (x): the accumulator's count */

struct agg_slab_func
{
  int value;			/* its value's place among the block's values, or one of the above */
  int value2;			/* its second value's, or QDATA_SLAB_NO_VALUE */
  int shared_from;		/* aggregate_accumulator::shared_from when the slab was made */
};

struct agg_slab_key
{
  int off;			/* the column's place in a block */
  DB_TYPE cell_type;		/* the type of the values in its cell, or DB_TYPE_NULL: it keeps a DB_VALUE */
};

struct agg_group_slab
{
  size_t block_size;
  int n_keys;
  int n_funcs;
  int n_cells;			/* accumulators in a block */
  int n_values;			/* values in a block */
  int inline_cap;
  size_t chunk_bytes;		/* of all chunks */
  size_t n_left;		/* the newest chunk's blocks that no group has taken; the freed ones are taken first */
  size_t n_freed;
  size_t off_accs, off_vals, off_tuple;	/* the key follows the header */
  agg_slab_chunk *chunks;	/* the newest first */
  char *next_block;		/* the first of n_left */
  char *free_blocks;		/* freed blocks, linked by their first word */
  agg_slab_key *keys;
  short *cells;			/* by aggregate, its accumulator's place in a block, or -1 */
  agg_slab_func *funcs;
  DB_VALUE *view_cells;		/* a key column each: the values of the view's cells */
  DB_VALUE *scratch;		/* two an aggregate: the values that have no place in a block point here */
  aggregate_hash_key view_key;	/* one group at a time as the lists and the output take it (qdata_group_view ()) */
  aggregate_hash_value view_value;
};

static inline agg_key_cell *
qdata_group_key_cell (const agg_group_slab *slab, agg_group *group, int k)
{
  assert (slab->keys[k].cell_type != DB_TYPE_NULL);
  return (agg_key_cell *) ((char *) group + slab->keys[k].off);
}

static inline DB_VALUE *
qdata_group_key_value (const agg_group_slab *slab, agg_group *group, int k)
{
  assert (slab->keys[k].cell_type == DB_TYPE_NULL);
  return (DB_VALUE *) ((char *) group + slab->keys[k].off);
}

/*
 * qdata_key_cell_set () - the cell of a value
 *   return:
 *   type(in): the key column's type
 *   value(in): the value, of that type or NULL
 *   cell(out): the cell
 */
static inline void
qdata_key_cell_set (DB_TYPE type, const DB_VALUE *value, agg_key_cell *cell)
{
  cell->bits = 0;
  cell->is_null = DB_IS_NULL (value);
  if (cell->is_null)
    {
      return;
    }
  assert (DB_VALUE_DOMAIN_TYPE (value) == type);
  switch (type)
    {
    case DB_TYPE_SHORT:
      cell->bits = (UINT64) (INT64) db_get_short (value);
      break;
    case DB_TYPE_INTEGER:
      cell->bits = (UINT64) (INT64) db_get_int (value);
      break;
    case DB_TYPE_BIGINT:
      cell->bits = (UINT64) db_get_bigint (value);
      break;
    case DB_TYPE_DATE:
      cell->bits = *db_get_date (value);
      break;
    case DB_TYPE_TIME:
      cell->bits = *db_get_time (value);
      break;
    case DB_TYPE_TIMESTAMP:
      cell->bits = *db_get_timestamp (value);
      break;
    case DB_TYPE_DATETIME:
      cell->bits = ((UINT64) db_get_datetime (value)->date << 32) | db_get_datetime (value)->time;
      break;
    case DB_TYPE_FLOAT:
      memcpy (&cell->bits, &value->data.f, sizeof (float));
      break;
    case DB_TYPE_DOUBLE:
      memcpy (&cell->bits, &value->data.d, sizeof (double));
      break;
    default:
      assert (false);
      break;
    }
}

/*
 * qdata_key_cell_get () - the value of a cell
 *   return:
 *   type(in): the key column's type
 *   cell(in): the cell
 *   value(out): the value
 */
static void
qdata_key_cell_get (DB_TYPE type, const agg_key_cell *cell, DB_VALUE *value)
{
  DB_DATETIME datetime;
  DB_DATE date;
  DB_TIME time;
  float f;
  double d;

  if (cell->is_null)
    {
      db_value_domain_init (value, type, DB_DEFAULT_PRECISION, DB_DEFAULT_SCALE);
      return;
    }
  switch (type)
    {
    case DB_TYPE_SHORT:
      db_make_short (value, (short) (INT64) cell->bits);
      break;
    case DB_TYPE_INTEGER:
      db_make_int (value, (int) (INT64) cell->bits);
      break;
    case DB_TYPE_BIGINT:
      db_make_bigint (value, (INT64) cell->bits);
      break;
    case DB_TYPE_DATE:
      date = (DB_DATE) cell->bits;
      db_value_put_encoded_date (value, &date);
      break;
    case DB_TYPE_TIME:
      time = (DB_TIME) cell->bits;
      db_value_put_encoded_time (value, &time);
      break;
    case DB_TYPE_TIMESTAMP:
      db_make_timestamp (value, (DB_TIMESTAMP) cell->bits);
      break;
    case DB_TYPE_DATETIME:
      datetime.date = (unsigned int) (cell->bits >> 32);
      datetime.time = (unsigned int) cell->bits;
      db_make_datetime (value, &datetime);
      break;
    case DB_TYPE_FLOAT:
      memcpy (&f, &cell->bits, sizeof (f));
      db_make_float (value, f);
      break;
    case DB_TYPE_DOUBLE:
      memcpy (&d, &cell->bits, sizeof (d));
      db_make_double (value, d);
      break;
    default:
      assert (false);
      db_make_null (value);
      break;
    }
}

/*
 * qdata_key_cell_same () - whether two cells' values are equal, as their type's comparison finds them
 *   return: true when they are; two NULLs are
 *   type(in): the key column's type
 *   a(in), b(in): the cells
 */
static inline bool
qdata_key_cell_same (DB_TYPE type, const agg_key_cell *a, const agg_key_cell *b)
{
  if (a->bits == b->bits)
    {
      return a->is_null == b->is_null;
    }
  if (a->is_null || b->is_null)
    {
      return false;
    }
  /* other bits: 0.0 and -0.0 are equal, and so are all NaNs */
  if (type == DB_TYPE_DOUBLE)
    {
      double x, y;

      memcpy (&x, &a->bits, sizeof (x));
      memcpy (&y, &b->bits, sizeof (y));
      return x == y || (std::isnan (x) && std::isnan (y));
    }
  if (type == DB_TYPE_FLOAT)
    {
      float x, y;

      memcpy (&x, &a->bits, sizeof (x));
      memcpy (&y, &b->bits, sizeof (y));
      return x == y || (std::isnan (x) && std::isnan (y));
    }
  return false;
}

/*
 * qdata_agg_has_second_value () - whether an aggregate uses its accumulator's value2
 *   return: true for the variance family
 *   function(in): the aggregate's function
 */
static bool
qdata_agg_has_second_value (FUNC_CODE function)
{
  switch (function)
    {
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

/*
 * qdata_slab_create () - the slab of a table's groups
 *   return: the slab, or NULL with the error set
 *   thread_p(in): thread
 *   key(in): a key of the table
 *   g_agg_list(in): the aggregates
 *   n_funcs(in): how many they are
 *   inline_cap(in): the first tuple's bytes a block holds, 0: the groups keep none
 */
agg_group_slab *
qdata_slab_create (cubthread::entry *thread_p, const aggregate_hash_key *key,
		   const cubxasl::aggregate_list_node *g_agg_list, int n_funcs, int inline_cap)
{
  const int n_keys = key->val_count;
  const cubxasl::aggregate_list_node *agg_p;
  agg_group_slab *slab;
  size_t off;
  char *mem;
  int i;

  static_assert (sizeof (agg_group) == 32, "a group's header");
  static_assert (sizeof (agg_key_cell) == QDATA_SLAB_ALIGNMENT, "a key cell");
  off = sizeof (agg_group_slab) + (sizeof (DB_VALUE *) + sizeof (DB_VALUE) + sizeof (agg_slab_key)) * n_keys
	+ (sizeof (cubxasl::aggregate_accumulator) + sizeof (DB_VALUE) * 2 + sizeof (agg_slab_func)
	   + sizeof (short)) * n_funcs;
  mem = (char *) db_private_alloc (thread_p, off);
  if (mem == NULL)
    {
      return NULL;
    }
  memset (mem, 0, off);
  slab = (agg_group_slab *) mem;
  mem += sizeof (agg_group_slab);
  slab->view_key.values = (DB_VALUE **) mem;
  mem += sizeof (DB_VALUE *) * n_keys;
  slab->view_value.accumulators = (n_funcs > 0) ? (cubxasl::aggregate_accumulator *) mem : NULL;
  mem += sizeof (cubxasl::aggregate_accumulator) * n_funcs;
  slab->scratch = (DB_VALUE *) mem;
  mem += sizeof (DB_VALUE) * 2 * n_funcs;
  slab->view_cells = (DB_VALUE *) mem;
  mem += sizeof (DB_VALUE) * n_keys;
  slab->keys = (agg_slab_key *) mem;
  mem += sizeof (agg_slab_key) * n_keys;
  slab->funcs = (agg_slab_func *) mem;
  mem += sizeof (agg_slab_func) * n_funcs;
  slab->cells = (short *) mem;

  slab->n_keys = n_keys;
  slab->n_funcs = n_funcs;
  slab->view_key.val_count = n_keys;
  slab->view_key.compares = key->compares;
  slab->view_value.func_count = n_funcs;
  slab->view_value.first_tuple = QFILE_TUPLE_RECORD_INITIALIZER;
  for (i = 0; i < 2 * n_funcs; i++)
    {
      db_make_null (&slab->scratch[i]);
    }
  for (i = 0, agg_p = g_agg_list; agg_p != NULL && i < n_funcs; agg_p = agg_p->next, i++)
    {
      agg_slab_func *f = &slab->funcs[i];

      f->value = f->value2 = QDATA_SLAB_NO_VALUE;
      f->shared_from = agg_p->accumulator.shared_from;
      if (f->shared_from > 0 || agg_p->function == PT_GROUPBY_NUM)
	{
	  slab->cells[i] = -1;
	  continue;
	}
      slab->cells[i] = (short) slab->n_cells++;
      if (agg_p->function == PT_COUNT || agg_p->function == PT_COUNT_STAR)
	{
	  f->value = QDATA_SLAB_COUNT_VALUE;
	}
      else if ((agg_p->function == PT_SUM || agg_p->function == PT_AVG)
	       && agg_p->accumulator_domain.accumulator_takes)
	{
	  continue;
	}
      else
	{
	  f->value = slab->n_values++;
	  if (qdata_agg_has_second_value (agg_p->function))
	    {
	      f->value2 = slab->n_values++;
	    }
	}
    }

  slab->inline_cap = (inline_cap > 0) ? DB_ALIGN (MAX (inline_cap, (int) sizeof (char *)), MAX_ALIGNMENT) : 0;
  off = sizeof (agg_group);
  for (i = 0; i < n_keys; i++)
    {
      const DB_TYPE type = TP_DOMAIN_TYPE (key->compares[i]);
      const bool in_cell = qdata_key_type_in_cell (type);

      slab->keys[i].off = (int) off;
      slab->keys[i].cell_type = in_cell ? type : DB_TYPE_NULL;
      off += in_cell ? sizeof (agg_key_cell) : sizeof (DB_VALUE);
    }
  slab->off_accs = off;
  off += sizeof (cubxasl::aggregate_accumulator) * slab->n_cells;
  slab->off_vals = off;
  off += sizeof (DB_VALUE) * slab->n_values;
  slab->off_tuple = off;
  slab->block_size = DB_ALIGN (off + slab->inline_cap, QDATA_SLAB_ALIGNMENT);
  return slab;
}

/*
 * qdata_slab_free_chunks () - give every block's memory back
 *   return:
 *   thread_p(in): thread
 *   slab(in): the slab, its groups freed
 */
static void
qdata_slab_free_chunks (cubthread::entry *thread_p, agg_group_slab *slab)
{
  for (agg_slab_chunk *chunk = slab->chunks, *prev; chunk != NULL; chunk = prev)
    {
      prev = chunk->prev;
      db_private_free (thread_p, chunk);
    }
  slab->chunks = NULL;
  slab->chunk_bytes = 0;
  slab->n_left = 0;
  slab->n_freed = 0;
  slab->next_block = NULL;
  slab->free_blocks = NULL;
}

/*
 * qdata_slab_destroy () - free the slab with every block of it
 *   return:
 *   thread_p(in): thread
 *   slab(in): the slab, its groups freed, or NULL
 */
static void
qdata_slab_destroy (cubthread::entry *thread_p, agg_group_slab *slab)
{
  int i;

  if (slab == NULL)
    {
      return;
    }
  for (i = 0; i < 2 * slab->n_funcs; i++)
    {
      pr_clear_value (&slab->scratch[i]);
    }
  qdata_slab_free_chunks (thread_p, slab);
  db_private_free_and_init (thread_p, slab);
}

/*
 * qdata_slab_next_blocks () - the blocks of the next chunk
 *   return: at least 1
 *   slab(in): the slab
 *   budget(in): the bytes the table may take now
 *
 * What no group has taken of the newest chunk counts as used, so the chunks grow with the groups.
 */
static inline size_t
qdata_slab_next_blocks (const agg_group_slab *slab, UINT64 budget)
{
  const size_t most = (size_t) MIN (budget / 32, (UINT64) QDATA_SLAB_CHUNK);
  const size_t size = MIN (MAX (slab->chunk_bytes, (size_t) QDATA_SLAB_FIRST_CHUNK), most);

  return (size > QDATA_SLAB_CHUNK_HEADER + slab->block_size) ? (size - QDATA_SLAB_CHUNK_HEADER) / slab->block_size : 1;
}

static inline size_t
qdata_slab_chunk_size (const agg_group_slab *slab, size_t n_blocks)
{
  return QDATA_SLAB_CHUNK_HEADER + n_blocks * slab->block_size;
}

/*
 * qdata_slab_block () - take a block
 *   return: the block, or NULL with the error set
 *   thread_p(in): thread
 *   slab(in): the slab
 *   budget(in): the bytes the table may take
 */
static char *
qdata_slab_block (cubthread::entry *thread_p, agg_group_slab *slab, UINT64 budget)
{
  char *p = slab->free_blocks;

  if (p != NULL)
    {
      slab->free_blocks = * (char **) p;
      slab->n_freed--;
      return p;
    }
  if (slab->n_left == 0)
    {
      const size_t n_blocks = qdata_slab_next_blocks (slab, budget);
      const size_t size = qdata_slab_chunk_size (slab, n_blocks);
      agg_slab_chunk *chunk = (agg_slab_chunk *) db_private_alloc (thread_p, size);

      if (chunk == NULL)
	{
	  return NULL;
	}
      chunk->prev = slab->chunks;
      slab->chunks = chunk;
      slab->chunk_bytes += size + QDATA_ALLOC_HEADER;
      slab->n_left = n_blocks;
      slab->next_block = (char *) chunk + QDATA_SLAB_CHUNK_HEADER;
    }
  p = slab->next_block;
  slab->next_block += slab->block_size;
  slab->n_left--;
  return p;
}

/*
 * qdata_slab_block_free () - give a block back; its first word becomes the free list's link
 *   return:
 *   slab(in): the slab
 *   block(in): the block
 */
static void
qdata_slab_block_free (agg_group_slab *slab, char *block)
{
  * (char **) block = slab->free_blocks;
  slab->free_blocks = block;
  slab->n_freed++;
}

const short *
qdata_slab_cells (const agg_group_slab *slab)
{
  return slab->cells;
}

cubxasl::aggregate_accumulator *
qdata_group_accumulators (const agg_group_slab *slab, agg_group *group)
{
  return (cubxasl::aggregate_accumulator *) ((char *) group + slab->off_accs);
}

/*
 * qdata_group_first_tuple () - the first tuple a group keeps
 *   return: the tuple, or NULL when it keeps none
 *   slab(in): the slab
 *   group(in): the group
 */
char *
qdata_group_first_tuple (const agg_group_slab *slab, agg_group *group)
{
  char *at = (char *) group + slab->off_tuple;

  return (group->tuple_size == 0) ? NULL : group->tuple_outside ? * (char **) at : at;
}

/*
 * qdata_group_clear_key () - free what the first columns of a group's key hold
 *   return:
 *   slab(in): the slab
 *   group(in): the group
 *   n(in): the columns
 */
static void
qdata_group_clear_key (const agg_group_slab *slab, agg_group *group, int n)
{
  int i;

  for (i = 0; i < n; i++)
    {
      if (slab->keys[i].cell_type == DB_TYPE_NULL)
	{
	  pr_clear_value (qdata_group_key_value (slab, group, i));
	}
    }
}

/*
 * qdata_slab_new_group () - a new group with a copy of a key and room for its first tuple
 *   return: NO_ERROR, or ER_OUT_OF_VIRTUAL_MEMORY / the copy's error
 *   thread_p(in): thread
 *   slab(in): the slab
 *   key(in): the key, its hash set
 *   tuple_size(in): the first tuple's bytes, 0: none; what does not fit the block is allocated alone
 *   budget(in): the bytes the table may take
 *   out_group(out): the group
 */
int
qdata_slab_new_group (cubthread::entry *thread_p, agg_group_slab *slab, const aggregate_hash_key *key, int tuple_size,
		      UINT64 budget, agg_group **out_group)
{
  agg_group *group = (agg_group *) qdata_slab_block (thread_p, slab, budget);
  cubxasl::aggregate_accumulator *accs;
  DB_VALUE *vals;
  int i;

  assert (key->val_count == slab->n_keys);
  if (group == NULL)
    {
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  memset (group, 0, sizeof (*group));
  group->hash = key->hash;
  group->batch_mark = -1;
  for (i = 0; i < slab->n_keys; i++)
    {
      if (slab->keys[i].cell_type != DB_TYPE_NULL)
	{
	  qdata_key_cell_set (slab->keys[i].cell_type, key->values[i], qdata_group_key_cell (slab, group, i));
	  continue;
	}
      if (pr_clone_value (key->values[i], qdata_group_key_value (slab, group, i)) != NO_ERROR)
	{
	  i++;
	  goto no_memory;
	}
    }
  if (tuple_size > slab->inline_cap)
    {
      char *tpl = (char *) db_private_alloc (thread_p, tuple_size);

      if (tpl == NULL)
	{
	  goto no_memory;
	}
      * (char **) ((char *) group + slab->off_tuple) = tpl;
      group->tuple_outside = true;
    }
  group->tuple_size = tuple_size;

  accs = qdata_group_accumulators (slab, group);
  vals = (DB_VALUE *) ((char *) group + slab->off_vals);
  memset (accs, 0, sizeof (*accs) * slab->n_cells);
  for (i = 0; i < slab->n_values; i++)
    {
      db_make_null (&vals[i]);
    }
  for (i = 0; i < slab->n_funcs; i++)
    {
      const agg_slab_func *f = &slab->funcs[i];

      if (slab->cells[i] >= 0)
	{
	  accs[slab->cells[i]].value = (f->value >= 0) ? &vals[f->value] : &slab->scratch[2 * i];
	  accs[slab->cells[i]].value2 = (f->value2 >= 0) ? &vals[f->value2] : &slab->scratch[2 * i + 1];
	}
    }
  *out_group = group;
  return NO_ERROR;

no_memory:
  qdata_group_clear_key (slab, group, i);
  qdata_slab_block_free (slab, (char *) group);
  return ER_OUT_OF_VIRTUAL_MEMORY;
}

/*
 * qdata_slab_free_group () - free what a group holds of its own, and give its block back
 *   return:
 *   thread_p(in): thread
 *   slab(in): the slab
 *   group(in): the group
 */
void
qdata_slab_free_group (cubthread::entry *thread_p, agg_group_slab *slab, agg_group *group)
{
  DB_VALUE *vals = (DB_VALUE *) ((char *) group + slab->off_vals);
  int i;

  qdata_group_clear_key (slab, group, slab->n_keys);
  for (i = 0; i < slab->n_values; i++)
    {
      pr_clear_value (&vals[i]);
    }
  if (group->tuple_outside)
    {
      db_private_free (thread_p, qdata_group_first_tuple (slab, group));
    }
  qdata_slab_block_free (slab, (char *) group);
}

/*
 * qdata_value_own_bytes () - the memory a value holds outside itself
 *   return: bytes; of a JSON or a collection, not all of them (its type does not tell its size)
 *   value(in): the value
 */
int
qdata_value_own_bytes (const DB_VALUE *value)
{
  int size = 0;

  if (value->need_clear)
    {
      size += pr_value_mem_size (value) + QDATA_ALLOC_HEADER;
    }
  if (TP_IS_CHAR_TYPE (DB_VALUE_DOMAIN_TYPE (value)) && value->data.ch.info.compressed_need_clear)
    {
      size += value->data.ch.medium.compressed_size + QDATA_ALLOC_HEADER;
    }
  return size;
}

/*
 * qdata_group_view () - a group as a key and a value with one accumulator an aggregate, as the lists and the output
 *			 take them
 *   return: the value; it is the slab's and holds until the next call
 *   slab(in): the slab
 *   group(in): the group
 *   tuple_layout(in): the layout of its first tuple
 *   key(out): the key
 *
 * What the view points to in the group's block may be moved out of it (qdata_load_agg_hvalue_in_agg_list ()); its
 * accumulators are copies, and the values without a place in the block are the slab's own.
 */
aggregate_hash_value *
qdata_group_view (agg_group_slab *slab, agg_group *group, const qfile_tuple_value_type_list *tuple_layout,
		  aggregate_hash_key **key)
{
  const cubxasl::aggregate_accumulator *accs = qdata_group_accumulators (slab, group);
  aggregate_hash_value *value = &slab->view_value;
  int i;

  slab->view_key.hash = group->hash;
  for (i = 0; i < slab->n_keys; i++)
    {
      if (slab->keys[i].cell_type != DB_TYPE_NULL)
	{
	  qdata_key_cell_get (slab->keys[i].cell_type, qdata_group_key_cell (slab, group, i), &slab->view_cells[i]);
	  slab->view_key.values[i] = &slab->view_cells[i];
	}
      else
	{
	  slab->view_key.values[i] = qdata_group_key_value (slab, group, i);
	}
    }
  for (i = 0; i < slab->n_funcs; i++)
    {
      cubxasl::aggregate_accumulator *acc = &value->accumulators[i];
      DB_VALUE *scratch = &slab->scratch[2 * i];

      pr_clear_value (scratch);
      db_make_null (scratch);
      assert (DB_IS_NULL (scratch + 1));
      if (slab->cells[i] >= 0)
	{
	  *acc = accs[slab->cells[i]];
	  if (slab->funcs[i].value == QDATA_SLAB_COUNT_VALUE)
	    {
	      db_make_bigint (scratch, acc->curr_cnt);
	    }
	}
      else
	{
	  memset (acc, 0, sizeof (*acc));
	  acc->value = scratch;
	  acc->value2 = scratch + 1;
	}
      acc->shared_from = slab->funcs[i].shared_from;
    }
  value->tuple_count = group->tuple_count;
  qfile_slot_set_tuple_ptr_and_layout (&value->first_tuple, qdata_group_first_tuple (slab, group), group->tuple_size,
				       tuple_layout);
  *key = &slab->view_key;
  return value;
}

/*
 * qdata_key_sketch_add_hashed () - note a GROUP BY key in a distinct-key sketch (HyperLogLog: a register per hash
 *				     prefix keeps the longest run of leading zeros after it)
 *   return:
 *   regs(in/out): the sketch
 *   h(in): qdata_hash_agg_hkey () of the key
 */
void
qdata_key_sketch_add_hashed (unsigned char *regs, unsigned int h)
{
  unsigned int w;
  unsigned char rank;

  /* h needs no mixing: qdata_hash_agg_hkey () folds a combination of mixed hashes (mht_valhash64 ()) */
  w = h << 10;
  /* 1 + the leading zeros of the 22 bits after the prefix, 23 when all are zero */
  rank = (w == 0) ? 23 : (unsigned char) (__builtin_clz (w) + 1);
  if (regs[h >> 22] < rank)
    {
      regs[h >> 22] = rank;
    }
}

void
qdata_key_sketch_merge (unsigned char *regs, const unsigned char *other)
{
  int i;

  for (i = 0; i < QDATA_KEY_SKETCH_REGS; i++)
    {
      if (regs[i] < other[i])
	{
	  regs[i] = other[i];
	}
    }
}

/* the distinct keys a sketch saw, about: the harmonic mean of the registers, linear counting while few are set */
double
qdata_key_sketch_estimate (const unsigned char *regs)
{
  const double m = QDATA_KEY_SKETCH_REGS;
  double sum = 0, est;
  int i, zeros = 0;

  for (i = 0; i < QDATA_KEY_SKETCH_REGS; i++)
    {
      sum += ldexp (1.0, - (int) regs[i]);
      zeros += (regs[i] == 0);
    }
  est = (0.7213 / (1 + 1.079 / m)) * m * m / sum;
  if (est <= 2.5 * m && zeros > 0)
    {
      est = m * log (m / zeros);
    }
  else if (est > 4294967296.0 / 30 && est < 4294967296.0)
    {
      /* the 32-bit hash space correction; at or past 2^32 its log would take 0 or less (-inf, NaN), so a raw
       * estimate that large is kept as it is (CBRD-28749) */
      est = -4294967296.0 * log (1 - est / 4294967296.0);
    }
  return est;
}

/*
 * qdata_hash_agg_hkey () - compute hash of aggregate key
 *   returns: hash value
 *   key(in): key
 *
 * Behavior:
 *   - Keys the comparison finds equal hash alike (mht_valhash64 ()), but for the keys
 *     qexec_gby_keys_hash_as_compared () rejects.
 *   - The hash merge of the GROUP BY leftovers (qexec_gby_hash_merge ()) meets two groups only when their hashes are
 *     equal, so it leaves those keys to the sort.
 */
unsigned int
qdata_hash_agg_hkey (const void *key)
{
  aggregate_hash_key *ckey = (aggregate_hash_key *) key;
  UINT64 hash_val = 0;
  int i;

  /* build hash value */
  for (i = 0; i < ckey->val_count; i++)
    {
      hash_val = mht_combinehash64 (hash_val, mht_valhash64 (ckey->values[i]));
    }

  return mht_foldhash64_to_32 (hash_val);
}

/*
 * qdata_agg_hkey_compare () - compare two aggregate keys
 *   returns: comparison result
 *   key1(in): first key
 *   key2(in): second key
 *   diff_pos(out): if not equal, position of difference, otherwise -1
 */
DB_VALUE_COMPARE_RESULT
qdata_agg_hkey_compare (aggregate_hash_key *ckey1, aggregate_hash_key *ckey2, int *diff_pos)
{
  DB_VALUE_COMPARE_RESULT result;
  int i;

  assert (diff_pos);
  *diff_pos = -1;

  if (ckey1 == ckey2)
    {
      /* same pointer, same values */
      return DB_EQ;
    }

  if (ckey1->val_count != ckey2->val_count)
    {
      /* can't compare keys of different sizes; shouldn't get here */
      assert (false);
      return DB_UNK;
    }

  for (i = 0; i < ckey1->val_count; i++)
    {
      /* a key from the scan and one read back from a partial list are values of the key's one domain (the scan's key
       * regu's, which types the partial list's column): keys the comparison finds equal hash alike, but for the keys
       * qexec_gby_keys_hash_as_compared () rejects (qdata_hash_agg_hkey ()) */
      assert (ckey1->compares != NULL);
      result = domain_compare_in_domain (ckey1->compares[i], ckey1->values[i], ckey2->values[i], 0, 1);
      if (result != DB_EQ)
	{
	  *diff_pos = i;
	  return result;
	}
    }

  /* if we got this far, it's equal */
  return DB_EQ;
}

/*
 * qdata_agg_hkey_eq () - check equality of two aggregate keys
 *   returns: true if equal, false otherwise
 *   key1(in): first key
 *   key2(in): second key
 */
int
qdata_agg_hkey_eq (const void *key1, const void *key2)
{
  aggregate_hash_key *ckey1 = (aggregate_hash_key *) key1;
  aggregate_hash_key *ckey2 = (aggregate_hash_key *) key2;
  int decoy;

  /* compare for equality */
  return (qdata_agg_hkey_compare (ckey1, ckey2, &decoy) == DB_EQ);
}

/* ---------------------------------------------------------------------------------------- */
/* the groups' table (query_aggregate.hpp) */

#define QDATA_GROUP_TABLE_SLOTS (1024)	/* at first; doubled when 3/4 are taken */
#define QDATA_GROUP_TABLE_PIECES (8)	/* the directory's, at first; doubled */
#define QDATA_PACKED_DIV (32)	/* the budget's part agg_group_table.packed may take */
#define QDATA_PACKED_WAYS (8)	/* the slots a key may be in */
#define QDATA_PACKED_SLOTS (64)	/* at first */
#define QDATA_PACKED_PER_GROUP (4)	/* slots a group: enlarged when there are fewer */

static inline UINTPTR *
qdata_group_table_dir (const agg_group_table *table, unsigned int gid)
{
  return &table->dir[gid >> AGG_GROUP_DIR_BITS][gid & (AGG_GROUP_DIR_PIECE - 1)];
}

/*
 * qdata_group_table_create () - an empty table
 *   return: the table, or NULL with the error set
 *   thread_p(in): thread
 */
agg_group_table *
qdata_group_table_create (cubthread::entry *thread_p)
{
  agg_group_table *table = (agg_group_table *) db_private_alloc (thread_p, sizeof (agg_group_table));

  if (table == NULL)
    {
      return NULL;
    }
  memset (table, 0, sizeof (*table));
  table->slots = (agg_slot *) db_private_alloc (thread_p, sizeof (agg_slot) * QDATA_GROUP_TABLE_SLOTS);
  table->dir = (UINTPTR **) db_private_alloc (thread_p, sizeof (UINTPTR *) * QDATA_GROUP_TABLE_PIECES);
  if (table->slots == NULL || table->dir == NULL)
    {
      qdata_group_table_destroy (thread_p, table);
      return NULL;
    }
  memset (table->slots, 0, sizeof (agg_slot) * QDATA_GROUP_TABLE_SLOTS);
  table->mask = QDATA_GROUP_TABLE_SLOTS - 1;
  table->cap_pieces = QDATA_GROUP_TABLE_PIECES;
  return table;
}

/*
 * qdata_group_table_clear () - free every group; the slots and the directory stay
 *   return:
 *   thread_p(in): thread
 *   table(in): the table
 */
void
qdata_group_table_clear (cubthread::entry *thread_p, agg_group_table *table)
{
  unsigned int gid;

  for (gid = 0; gid < table->n_dir; gid++)
    {
      agg_group *group = qdata_group_table_at (table, gid);

      if (group != NULL)
	{
	  qdata_slab_free_group (thread_p, table->slab, group);
	}
    }
  if (table->n_groups > 0)
    {
      memset (table->slots, 0, sizeof (agg_slot) * ((size_t) table->mask + 1));
    }
  table->n_groups = 0;
  table->n_dir = 0;
  table->free_gid1 = 0;
  table->hand = 0;
  table->own_bytes = 0;
}

/*
 * qdata_group_table_destroy () - free the groups, their slab and the table
 *   return:
 *   thread_p(in): thread
 *   table(in): the table, or NULL
 */
void
qdata_group_table_destroy (cubthread::entry *thread_p, agg_group_table *table)
{
  if (table == NULL)
    {
      return;
    }
  if (table->n_dir > 0)
    {
      qdata_group_table_clear (thread_p, table);
    }
  /* every group is back in the slab now */
  qdata_slab_destroy (thread_p, table->slab);
  table->slab = NULL;
  if (table->slots != NULL)
    {
      db_private_free_and_init (thread_p, table->slots);
    }
  if (table->packed != NULL)
    {
      db_private_free_and_init (thread_p, table->packed);
    }
  if (table->dir != NULL)
    {
      while (table->n_pieces > 0)
	{
	  db_private_free (thread_p, table->dir[--table->n_pieces]);
	}
      db_private_free_and_init (thread_p, table->dir);
    }
  db_private_free (thread_p, table);
}

/*
 * qdata_group_key_cell_same () - whether a group's cell equals a cell, as qdata_agg_hkey_compare () finds their values
 *   return: true when it does
 *   slab(in): the slab
 *   group(in): the group
 *   k(in): the key column
 *   cell(in): the cell
 */
static inline bool
qdata_group_key_cell_same (const agg_group_slab *slab, agg_group *group, int k, const agg_key_cell *cell)
{
  const agg_key_cell *mine = qdata_group_key_cell (slab, group, k);
  const bool same = qdata_key_cell_same (slab->keys[k].cell_type, mine, cell);
#if !defined (NDEBUG)
  DB_VALUE v1, v2;

  qdata_key_cell_get (slab->keys[k].cell_type, mine, &v1);
  qdata_key_cell_get (slab->keys[k].cell_type, cell, &v2);
  assert (same == (domain_compare_in_domain (slab->view_key.compares[k], &v1, &v2, 0, 1) == DB_EQ));
#endif

  return same;
}

/*
 * qdata_value_same_bytes () - whether two values have the same bytes, which makes them equal
 *   return: true when they have; equal values may differ in bytes, and only a few types are looked at
 *   v1(in), v2(in): the values
 */
static inline bool
qdata_value_same_bytes (const DB_VALUE *v1, const DB_VALUE *v2)
{
  if (DB_IS_NULL (v1) || DB_IS_NULL (v2) || DB_VALUE_DOMAIN_TYPE (v1) != DB_VALUE_DOMAIN_TYPE (v2))
    {
      return false;
    }
  switch (DB_VALUE_DOMAIN_TYPE (v1))
    {
    case DB_TYPE_CHAR:
    case DB_TYPE_VARCHAR:
      return (v1->data.ch.medium.size >= 0 && v1->data.ch.medium.size == v2->data.ch.medium.size
	      && memcmp (v1->data.ch.medium.buf, v2->data.ch.medium.buf, v1->data.ch.medium.size) == 0);
    case DB_TYPE_NUMERIC:
      return (v1->domain.numeric_info.scale == v2->domain.numeric_info.scale
	      && v1->domain.numeric_info.is_value_negative == v2->domain.numeric_info.is_value_negative
	      && memcmp (db_locate_numeric (v1), db_locate_numeric (v2), DB_NUMERIC_BUF_SIZE) == 0);
    default:
      return false;
    }
}

/*
 * qdata_group_key_value_same () - whether a group's key value equals a value, as qdata_agg_hkey_compare () finds them
 *   return: true when it does
 *   slab(in): the slab
 *   group(in): the group
 *   k(in): the key column
 *   value(in): the value
 */
static inline bool
qdata_group_key_value_same (const agg_group_slab *slab, agg_group *group, int k, const DB_VALUE *value)
{
  const DB_VALUE *mine = qdata_group_key_value (slab, group, k);

  if (qdata_value_same_bytes (mine, value))
    {
      assert (domain_compare_in_domain (slab->view_key.compares[k], mine, value, 0, 1) == DB_EQ);
      return true;
    }
  return domain_compare_in_domain (slab->view_key.compares[k], mine, value, 0, 1) == DB_EQ;
}

/*
 * qdata_key_column_string () - the value of a string column the record holds as it is
 *   return:
 *   col(in): the column
 *   value(out): the value; it points into the record
 */
static void
qdata_key_column_string (const agg_key_column *col, DB_VALUE *value)
{
  const tp_domain *domain = col->domain;

  if (col->type == DB_TYPE_CHAR)
    {
      db_make_char (value, domain->precision, col->str, col->size, TP_DOMAIN_CODESET (domain),
		    TP_DOMAIN_COLLATION (domain));
    }
  else
    {
      db_make_varchar (value, domain->precision, col->str, col->size, TP_DOMAIN_CODESET (domain),
		       TP_DOMAIN_COLLATION (domain));
    }
}

/*
 * qdata_group_key_string_same () - qdata_group_key_value_same () for a string column the record holds as it is
 *   return: true when the group's key value equals the string
 *   slab(in): the slab
 *   group(in): the group
 *   k(in): the key column
 *   col(in): the string's column
 */
static inline bool
qdata_group_key_string_same (const agg_group_slab *slab, agg_group *group, int k, const agg_key_column *col)
{
  const DB_VALUE *mine = qdata_group_key_value (slab, group, k);
  DB_VALUE value;

  assert (!col->stored);
#if defined (NDEBUG)
  if (!DB_IS_NULL (mine) && DB_VALUE_DOMAIN_TYPE (mine) == col->type && mine->data.ch.medium.size == col->size
      && memcmp (mine->data.ch.medium.buf, col->str, col->size) == 0)
    {
      return true;
    }
#endif
  /* a debug build makes the value for each row, and qdata_group_key_value_same () checks the bytes' answer */
  qdata_key_column_string (col, &value);
  return qdata_group_key_value_same (slab, group, k, &value);
}

/*
 * qdata_group_table_probe () - the newest group of a hash whose key a function takes
 *   return: the group, or NULL
 *   table(in): the table
 *   h(in): the hash
 *   same(in): bool (slab, group)
 */
template <typename SAME>
static inline agg_group *
qdata_group_table_probe (const agg_group_table *table, unsigned int h, const SAME &same)
{
  unsigned int i;

  for (i = h & table->mask; table->slots[i].gid1 != 0; i = (i + 1) & table->mask)
    {
      if (table->slots[i].hash == h)
	{
	  agg_group *group = qdata_group_table_at (table, table->slots[i].gid1 - 1);

	  if (same (table->slab, group))
	    {
	      return group;
	    }
	}
    }
  return NULL;
}

/*
 * qdata_group_table_find () - look a key up
 *   return: its group, or NULL
 *   table(in): the table
 *   key(in): the key, its hash set
 */
agg_group *
qdata_group_table_find (const agg_group_table *table, const aggregate_hash_key *key)
{
  /* a key that finds no memory for its text has another hash; the statement ends with that error */
  assert (key->hash == qdata_hash_agg_hkey (key) || er_errid () == ER_OUT_OF_VIRTUAL_MEMORY);
  return qdata_group_table_probe (table, key->hash, [key] (const agg_group_slab *slab, agg_group *group)
  {
    for (int k = 0; k < slab->n_keys; k++)
      {
	if (slab->keys[k].cell_type != DB_TYPE_NULL)
	  {
	    agg_key_cell cell;

	    qdata_key_cell_set (slab->keys[k].cell_type, key->values[k], &cell);
	    if (!qdata_group_key_cell_same (slab, group, k, &cell))
	      {
		return false;
	      }
	  }
	else if (!qdata_group_key_value_same (slab, group, k, key->values[k]))
	  {
	    return false;
	  }
      }
    return true;
  });
}

/*
 * qdata_group_table_find_columns () - look up a key the page batch read
 *   return: its group, or NULL
 *   table(in): the table
 *   cols(in): the key's columns
 *   hash(in): the key's hash
 */
agg_group *
qdata_group_table_find_columns (const agg_group_table *table, const agg_key_column *cols, unsigned int hash)
{
#if !defined (NDEBUG)
  if (table->slab != NULL)
    {
      UINT64 h = 0;

      for (int k = 0; k < table->slab->n_keys; k++)
	{
	  DB_VALUE value;
	  const DB_VALUE *v = &value;

	  assert (table->slab->keys[k].cell_type
		  == (qdata_key_type_in_cell (cols[k].type) ? cols[k].type : DB_TYPE_NULL));
	  if (table->slab->keys[k].cell_type != DB_TYPE_NULL)
	    {
	      qdata_key_cell_get (cols[k].type, &cols[k].cell, &value);
	    }
	  else if (cols[k].str != NULL)
	    {
	      qdata_key_column_string (&cols[k], &value);
	    }
	  else
	    {
	      v = &cols[k].value;
	    }
	  h = mht_combinehash64 (h, mht_valhash64 (v));
	}
      assert (hash == mht_foldhash64_to_32 (h));
    }
#endif
  return qdata_group_table_probe (table, hash, [cols] (const agg_group_slab *slab, agg_group *group)
  {
    for (int k = 0; k < slab->n_keys; k++)
      {
	if ((slab->keys[k].cell_type != DB_TYPE_NULL)
	    ? !qdata_group_key_cell_same (slab, group, k, &cols[k].cell)
	    : (cols[k].str != NULL)
	    ? !qdata_group_key_string_same (slab, group, k, &cols[k])
	    : !qdata_group_key_value_same (slab, group, k, &cols[k].value))
	  {
	    return false;
	  }
      }
    return true;
  });
}

/*
 * qdata_group_key_numeric_same () - whether a group's key value is the one a stored NUMERIC reads as
 *   return: false also for an equal value of another precision or scale
 *   mine(in): the group's key value
 *   col(in): the NUMERIC's column
 */
static inline bool
qdata_group_key_numeric_same (const DB_VALUE *mine, const agg_key_column *col)
{
  const unsigned char *header = (const unsigned char *) col->str;
  const int n = col->size - NUMERIC_HEADER_SIZE;
  const int scale = (header[1] & NUMERIC_HEADER_SCALE_SIGN_BIT_MASK) ? - (int) header[2] : (int) header[2];

  return !DB_IS_NULL (mine) && DB_VALUE_DOMAIN_TYPE (mine) == DB_TYPE_NUMERIC
	 && mine->domain.numeric_info.is_value_negative == ((header[0] & NUMERIC_VALUE_SIGN_BIT_MASK) != 0)
	 && mine->data.num.header.precision == (header[1] & 0x7F) && mine->data.num.header.scale == scale
	 && memcmp (mine->data.num.d.buf + DB_NUMERIC_BUF_SIZE - n, header + NUMERIC_HEADER_SIZE, n) == 0;
}

/*
 * qdata_group_table_packed_find () - look up a key with a stored column by its bytes in the record
 *   return: its group, or NULL when the key is to be looked up by its values
 *   table(in): the table
 *   cols(in): the key's columns
 *   hash(in): the hash of the columns as they are
 */
agg_group *
qdata_group_table_packed_find (const agg_group_table *table, const agg_key_column *cols, unsigned int hash)
{
  const agg_group_slab *slab = table->slab;
  const agg_slot *slot = NULL;
  agg_group *group;
  int i, k;

  if (table->packed == NULL)
    {
      return NULL;
    }
  for (i = 0; i < QDATA_PACKED_WAYS; i++)
    {
      slot = &table->packed[ (hash + i) & table->packed_mask];
      if (slot->gid1 == 0)
	{
	  return NULL;
	}
      if (slot->hash == hash)
	{
	  break;
	}
    }
  if (i == QDATA_PACKED_WAYS || slot->gid1 > table->n_dir)
    {
      return NULL;
    }
  group = qdata_group_table_at (table, slot->gid1 - 1);
  if (group == NULL)
    {
      return NULL;
    }
  for (k = 0; k < slab->n_keys; k++)
    {
      const agg_key_column *col = &cols[k];

      if (slab->keys[k].cell_type != DB_TYPE_NULL)
	{
	  if (!qdata_group_key_cell_same (slab, group, k, &col->cell))
	    {
	      return NULL;
	    }
	}
      else if (col->str == NULL)
	{
	  if (!qdata_group_key_value_same (slab, group, k, &col->value))
	    {
	      return NULL;
	    }
	}
      else if (!col->stored)
	{
	  if (!qdata_group_key_string_same (slab, group, k, col))
	    {
	      return NULL;
	    }
	}
      else if (col->type == DB_TYPE_NUMERIC)
	{
	  if (!qdata_group_key_numeric_same (qdata_group_key_value (slab, group, k), col))
	    {
	      return NULL;
	    }
	}
      else
	{
	  const DB_VALUE *mine = qdata_group_key_value (slab, group, k);

	  if (DB_IS_NULL (mine) || DB_VALUE_DOMAIN_TYPE (mine) != col->type
	      || mine->data.ch.medium.size != col->unpacked_size || mine->data.ch.medium.compressed_buf == NULL
	      || mine->data.ch.medium.compressed_size != col->size
	      || memcmp (mine->data.ch.medium.compressed_buf, col->str, col->size) != 0)
	    {
	      return NULL;
	    }
	}
    }
  return group;
}

static inline UINT64
qdata_group_table_packed_bytes (const agg_group_table *table)
{
  return (table->packed == NULL) ? 0 : ((UINT64) table->packed_mask + 1) * sizeof (agg_slot);
}

static void
qdata_group_table_packed_set (agg_group_table *table, const agg_slot &entry)
{
  agg_slot *slot;
  int i;

  for (i = 0; i < QDATA_PACKED_WAYS; i++)
    {
      slot = &table->packed[ (entry.hash + i) & table->packed_mask];
      if (slot->gid1 == 0 || slot->hash == entry.hash)
	{
	  break;
	}
    }
  if (i == QDATA_PACKED_WAYS)
    {
      slot = &table->packed[entry.hash & table->packed_mask];
    }
  *slot = entry;
}

/*
 * qdata_group_table_packed_grow () - make or enlarge the slots of the keys with a stored column for the groups there
 *				      are, as far as the budget has the room
 *   return: NO_ERROR, or an error
 *   thread_p(in): thread
 *   table(in): the table
 *   budget(in): the bytes the table may take
 */
static int
qdata_group_table_packed_grow (cubthread::entry *thread_p, agg_group_table *table, UINT64 budget)
{
  const UINT64 n_old = (table->packed == NULL) ? 0 : (UINT64) table->packed_mask + 1;
  const UINT64 most = MIN (budget / QDATA_PACKED_DIV / sizeof (agg_slot), (UINT64) 1 << 31);
  agg_slot *old = table->packed, *packed;
  UINT64 n = QDATA_PACKED_SLOTS, k;

  while (n < (UINT64) table->n_groups * QDATA_PACKED_PER_GROUP)
    {
      n *= 2;
    }
  while (n > most && n > QDATA_PACKED_WAYS)
    {
      n /= 2;
    }
  if (n <= n_old || qdata_group_table_bytes (table) + n * sizeof (agg_slot) > budget)
    {
      return NO_ERROR;
    }
  packed = (agg_slot *) db_private_alloc (thread_p, n * sizeof (agg_slot));
  if (packed == NULL)
    {
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  memset (packed, 0, n * sizeof (agg_slot));
  table->packed = packed;
  table->packed_mask = (unsigned int) (n - 1);
  if (old != NULL)
    {
      for (k = 0; k < n_old; k++)
	{
	  if (old[k].gid1 != 0)
	    {
	      qdata_group_table_packed_set (table, old[k]);
	    }
	}
      db_private_free (thread_p, old);
    }
  return NO_ERROR;
}

/*
 * qdata_group_table_packed_put () - have qdata_group_table_packed_find () find a group
 *   return: NO_ERROR, or an error
 *   thread_p(in): thread
 *   table(in): the table
 *   budget(in): the bytes the table may take
 *   hash(in): the hash of the bytes the group's key was looked up with
 *   group(in): the group
 */
int
qdata_group_table_packed_put (cubthread::entry *thread_p, agg_group_table *table, UINT64 budget, unsigned int hash,
			      const agg_group *group)
{
  if ((table->packed == NULL
       || (UINT64) table->n_groups * QDATA_PACKED_PER_GROUP > (UINT64) table->packed_mask + 1)
      && qdata_group_table_packed_bytes (table) * 2 <= budget / QDATA_PACKED_DIV
      && qdata_group_table_packed_grow (thread_p, table, budget) != NO_ERROR)
    {
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  if (table->packed != NULL)
    {
      const agg_slot entry = { hash, group->gid + 1 };

      qdata_group_table_packed_set (table, entry);
    }
  return NO_ERROR;
}

static inline bool
qdata_group_table_slots_full (const agg_group_table *table)
{
  return (UINT64) (table->n_groups + 1) * 4 > ((UINT64) table->mask + 1) * 3;
}

/*
 * qdata_group_table_held () - the memory the table holds of the heap: slots, directory, chunks and what the groups hold
 *			       outside their blocks
 *   return: bytes
 *   table(in): the table
 */
UINT64
qdata_group_table_held (const agg_group_table *table)
{
  return ((UINT64) table->mask + 1) * sizeof (agg_slot) + qdata_group_table_packed_bytes (table) + table->own_bytes
	 + (UINT64) table->n_pieces * AGG_GROUP_DIR_PIECE * sizeof (UINTPTR) + table->cap_pieces * sizeof (UINTPTR *)
	 + (table->slab != NULL ? table->slab->chunk_bytes : 0);
}

/*
 * qdata_group_table_bytes () - the memory the table uses: what it holds less the blocks of freed groups, which the
 *				next groups take
 *   return: bytes
 *   table(in): the table
 */
UINT64
qdata_group_table_bytes (const agg_group_table *table)
{
  return qdata_group_table_held (table) - (table->slab != NULL ? table->slab->n_freed * table->slab->block_size : 0);
}

/*
 * qdata_group_table_group_bytes () - the groups' part of the memory
 *   return: bytes
 *   table(in): the table
 */
UINT64
qdata_group_table_group_bytes (const agg_group_table *table)
{
  return (table->slab == NULL) ? 0 : (UINT64) table->n_groups * table->slab->block_size + table->own_bytes;
}

/*
 * qdata_group_table_growth () - the memory the table allocates to make one more group, what the group holds outside
 *				 its block aside
 *   return: bytes; the slots it outgrows stay until the new ones are filled, so those count whole
 *   table(in): the table
 *   budget(in): the bytes the table may take
 */
UINT64
qdata_group_table_growth (const agg_group_table *table, UINT64 budget)
{
  const agg_group_slab *slab = table->slab;
  UINT64 bytes = 0;

  if (slab != NULL)
    {
      if (slab->n_freed > 0)
	{
	  bytes += slab->block_size;
	}
      else if (slab->n_left == 0)
	{
	  bytes += qdata_slab_chunk_size (slab, qdata_slab_next_blocks (slab, budget)) + QDATA_ALLOC_HEADER;
	}
    }
  if (qdata_group_table_slots_full (table))
    {
      bytes += ((UINT64) table->mask + 1) * 2 * sizeof (agg_slot);
    }
  if (table->free_gid1 == 0 && table->n_dir == table->n_pieces * AGG_GROUP_DIR_PIECE)
    {
      bytes += AGG_GROUP_DIR_PIECE * sizeof (UINTPTR);
      if (table->n_pieces == table->cap_pieces)
	{
	  bytes += table->cap_pieces * 2 * sizeof (UINTPTR *);
	}
    }
  return bytes;
}

/*
 * qdata_group_table_count_own () - count what a group holds outside its block: its key, its values, its first tuple
 *   return:
 *   table(in): the table
 *   group(in): the group
 */
static void
qdata_group_table_count_own (agg_group_table *table, agg_group *group)
{
  const agg_group_slab *slab = table->slab;
  const DB_VALUE *vals = (DB_VALUE *) ((char *) group + slab->off_vals);
  int i, bytes = group->tuple_outside ? group->tuple_size + QDATA_ALLOC_HEADER : 0;

  for (i = 0; i < slab->n_keys; i++)
    {
      if (slab->keys[i].cell_type == DB_TYPE_NULL)
	{
	  bytes += qdata_value_own_bytes (qdata_group_key_value (slab, group, i));
	}
    }
  for (i = 0; i < slab->n_values; i++)
    {
      bytes += qdata_value_own_bytes (&vals[i]);
    }
  table->own_bytes += (INT64) bytes - group->own_bytes;
  group->own_bytes = bytes;
}

/*
 * qdata_group_table_measure () - count a group again after rows that may have changed its values
 *   return:
 *   table(in): the table
 *   group(in): the group
 */
void
qdata_group_table_measure (agg_group_table *table, agg_group *group)
{
  if (table->slab->n_values > 0)
    {
      qdata_group_table_count_own (table, group);
    }
}

/*
 * qdata_group_table_grow () - twice the slots
 *   return: NO_ERROR, or ER_OUT_OF_VIRTUAL_MEMORY
 *   thread_p(in): thread
 *   table(in): the table
 */
static int
qdata_group_table_grow (cubthread::entry *thread_p, agg_group_table *table)
{
  const size_t n = ((size_t) table->mask + 1) * 2;
  const unsigned int mask = (unsigned int) (n - 1);
  agg_slot *slots = (agg_slot *) db_private_alloc (thread_p, sizeof (agg_slot) * n);
  unsigned int start, k, i;

  if (slots == NULL)
    {
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  memset (slots, 0, sizeof (agg_slot) * n);
  /* from an empty slot on: a run that wraps around the end is moved in its own order, which keeps the newest group of
   * a hash first (qdata_group_table_put ()) */
  for (start = 0; table->slots[start].gid1 != 0; start++)
    {
      assert (start < table->mask);
    }
  for (k = 1; k <= table->mask; k++)
    {
      const agg_slot *slot = &table->slots[ (start + k) & table->mask];

      if (slot->gid1 == 0)
	{
	  continue;
	}
      for (i = slot->hash & mask; slots[i].gid1 != 0; i = (i + 1) & mask)
	;
      slots[i] = *slot;
    }
  db_private_free (thread_p, table->slots);
  table->slots = slots;
  table->mask = mask;
  return NO_ERROR;
}

/*
 * qdata_group_table_put () - add a group whose key the table does not have
 *   return: NO_ERROR, or ER_OUT_OF_VIRTUAL_MEMORY: the group stays the caller's
 *   thread_p(in): thread
 *   table(in): the table
 *   group(in): the group
 */
int
qdata_group_table_put (cubthread::entry *thread_p, agg_group_table *table, agg_group *group)
{
  unsigned int gid, gid1, i;

  assert (((UINTPTR) group & 1) == 0);
  if (qdata_group_table_slots_full (table) && qdata_group_table_grow (thread_p, table) != NO_ERROR)
    {
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  if (table->free_gid1 != 0)
    {
      gid = table->free_gid1 - 1;
      table->free_gid1 = (unsigned int) (*qdata_group_table_dir (table, gid) >> 1);
    }
  else
    {
      if (table->n_dir == table->n_pieces * AGG_GROUP_DIR_PIECE)
	{
	  UINTPTR *piece;

	  if (table->n_pieces == table->cap_pieces)
	    {
	      UINTPTR **dir = (UINTPTR **) db_private_realloc (thread_p, table->dir,
			      sizeof (UINTPTR *) * table->cap_pieces * 2);

	      if (dir == NULL)
		{
		  return ER_OUT_OF_VIRTUAL_MEMORY;
		}
	      table->dir = dir;
	      table->cap_pieces *= 2;
	    }
	  piece = (UINTPTR *) db_private_alloc (thread_p, sizeof (UINTPTR) * AGG_GROUP_DIR_PIECE);
	  if (piece == NULL)
	    {
	      return ER_OUT_OF_VIRTUAL_MEMORY;
	    }
	  table->dir[table->n_pieces++] = piece;
	}
      gid = table->n_dir++;
    }
  *qdata_group_table_dir (table, gid) = (UINTPTR) group;
  group->gid = gid;
  for (i = group->hash & table->mask, gid1 = gid + 1; table->slots[i].gid1 != 0; i = (i + 1) & table->mask)
    {
      /* a NUL makes a few collations compare without transitivity: of the groups of one hash, the newest is found */
      if (table->slots[i].hash == group->hash)
	{
	  std::swap (table->slots[i].gid1, gid1);
	}
    }
  table->slots[i].hash = group->hash;
  table->slots[i].gid1 = gid1;
  table->n_groups++;
  qdata_group_table_count_own (table, group);
  return NO_ERROR;
}

/*
 * qdata_group_table_remove () - take a group out of the table and free it
 *   return:
 *   thread_p(in): thread
 *   table(in): the table
 *   group(in): the group
 */
void
qdata_group_table_remove (cubthread::entry *thread_p, agg_group_table *table, agg_group *group)
{
  const unsigned int mask = table->mask, gid = group->gid;
  unsigned int i, j, home;

  for (i = group->hash & mask; table->slots[i].gid1 != gid + 1; i = (i + 1) & mask)
    {
      assert (table->slots[i].gid1 != 0);
    }
  /* no tombstones: the later slots of the run move back where their home allows */
  for (j = (i + 1) & mask; table->slots[j].gid1 != 0; j = (j + 1) & mask)
    {
      home = table->slots[j].hash & mask;
      if (((j - home) & mask) >= ((j - i) & mask))
	{
	  table->slots[i] = table->slots[j];
	  i = j;
	}
    }
  table->slots[i].gid1 = 0;
  *qdata_group_table_dir (table, gid) = ((UINTPTR) table->free_gid1 << 1) | 1;
  table->free_gid1 = gid + 1;
  table->n_groups--;
  table->own_bytes -= group->own_bytes;
  qdata_slab_free_group (thread_p, table->slab, group);
}

/*
 * qdata_group_table_packed_trim () - free the slots of the keys with a stored column when they are over their part of a
 *				      budget that became smaller; they come back at the size it allows
 *   return:
 *   thread_p(in): thread
 *   table(in): the table
 *   budget(in): the bytes the table may take
 */
void
qdata_group_table_packed_trim (cubthread::entry *thread_p, agg_group_table *table, UINT64 budget)
{
  if (table->packed != NULL && qdata_group_table_packed_bytes (table) > budget / QDATA_PACKED_DIV)
    {
      db_private_free_and_init (thread_p, table->packed);
    }
}

/*
 * qdata_group_table_outgrown () - whether evicting some groups does not bring the table back within its budget
 *   return: true when it is to be emptied and shrunk (qdata_group_table_shrink ())
 *   table(in): the table
 *   budget(in): the bytes the table may take
 */
bool
qdata_group_table_outgrown (const agg_group_table *table, UINT64 budget)
{
  const UINT64 held = qdata_group_table_held (table);
  UINT64 idle = held - table->own_bytes;

  if (table->slab != NULL)
    {
      idle -= table->slab->chunk_bytes - table->slab->n_left * table->slab->block_size;
    }
  /* a freed block stays the slab's, and the slots stay as many: only a shrink gives them back */
  return held > budget + budget / 4 || idle > budget / 2;
}

/*
 * qdata_group_table_shrink () - bring a table without groups back to the size it was made with
 *   return: NO_ERROR, or ER_OUT_OF_VIRTUAL_MEMORY
 *   thread_p(in): thread
 *   table(in): the table
 */
int
qdata_group_table_shrink (cubthread::entry *thread_p, agg_group_table *table)
{
  agg_slot *slots = (agg_slot *) db_private_alloc (thread_p, sizeof (agg_slot) * QDATA_GROUP_TABLE_SLOTS);

  assert (table->n_groups == 0);
  if (slots == NULL)
    {
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  memset (slots, 0, sizeof (agg_slot) * QDATA_GROUP_TABLE_SLOTS);
  db_private_free (thread_p, table->slots);
  table->slots = slots;
  table->mask = QDATA_GROUP_TABLE_SLOTS - 1;
  if (table->packed != NULL)
    {
      db_private_free_and_init (thread_p, table->packed);
    }
  if (table->slab != NULL)
    {
      qdata_slab_free_chunks (thread_p, table->slab);
    }
  while (table->n_pieces > 0)
    {
      db_private_free (thread_p, table->dir[--table->n_pieces]);
    }
  table->n_dir = 0;
  table->free_gid1 = 0;
  table->hand = 0;
  return NO_ERROR;
}

/*
 * qdata_load_agg_hvalue_in_agg_list () - load hash value in aggregate list
 *   return: NO_ERROR, or with copy_vals the error of a value that could not be copied
 *   value(in): aggregate hash value
 *   agg_list(in): aggregate list
 *   copy_vals(in): true for deep copy of DB_VALUES, false for shallow copy
 */
int
qdata_load_agg_hvalue_in_agg_list (aggregate_hash_value *value, cubxasl::aggregate_list_node *agg_list,
				   bool copy_vals)
{
  int i = 0;

  if (value == NULL)
    {
      assert (false);
      return ER_FAILED;
    }

  if (value->func_count != 0 && agg_list == NULL)
    {
      assert (false);
      return ER_FAILED;
    }

  while (agg_list != NULL)
    {
      if (i >= value->func_count)
	{
	  /* should not get here */
	  assert (false);
	  break;
	}

      if (agg_list->function != PT_GROUPBY_NUM)
	{
	  /* Restore the group's word accumulator and its sharing link from the
	   * hash entry. Finalize and propagation read them from this list. */
	  agg_list->accumulator.sum_acc = value->accumulators[i].sum_acc;
	  agg_list->accumulator.shared_from = value->accumulators[i].shared_from;

	  if (copy_vals)
	    {
	      /* set tuple count */
	      agg_list->accumulator.curr_cnt = value->accumulators[i].curr_cnt;

	      /* copy */
	      int error = pr_clone_value (value->accumulators[i].value, agg_list->accumulator.value);
	      if (error == NO_ERROR)
		{
		  error = pr_clone_value (value->accumulators[i].value2, agg_list->accumulator.value2);
		}
	      if (error != NO_ERROR)
		{
		  return error;
		}
	    }
	  else
	    {
	      /* set tuple count */
	      agg_list->accumulator.curr_cnt = value->accumulators[i].curr_cnt;

	      /*
	       * shallow, fast copy dbval. This may be unsafe. Internally, value->accumulators[i].value and
	       * agg_list->accumulator.value values keeps the same pointer to a buffer. If a value is cleared, the other
	       * value refer a invalid memory. Probably a safety way would be to use clone.
	       */
	      * (agg_list->accumulator.value) = * (value->accumulators[i].value);
	      * (agg_list->accumulator.value2) = * (value->accumulators[i].value2);

	      /* reset accumulator values. */
	      value->accumulators[i].value->need_clear = false;
	      if (TP_IS_CHAR_TYPE (DB_VALUE_DOMAIN_TYPE (value->accumulators[i].value))
		  || DB_VALUE_DOMAIN_TYPE (value->accumulators[i].value) == DB_TYPE_CLOB)
		{
		  value->accumulators[i].value->data.ch.info.compressed_need_clear = false;
		}

	      value->accumulators[i].value2->need_clear = false;
	      if (TP_IS_CHAR_TYPE (DB_VALUE_DOMAIN_TYPE (value->accumulators[i].value2))
		  || DB_VALUE_DOMAIN_TYPE (value->accumulators[i].value2) == DB_TYPE_CLOB)
		{
		  value->accumulators[i].value2->data.ch.info.compressed_need_clear = false;
		}
	    }
	}

      /* next */
      agg_list = agg_list->next;
      i++;
    }

  assert (i == value->func_count);

  return NO_ERROR;
}

/*
 * qdata_save_agg_hentry_to_list () - save key/value pair in list file
 *   returns: error code or NO_ERROR
 *   thread_p(in): thread
 *   key(in): group key
 *   value(in): accumulators
 *   temp_dbval_array(in): array of temporary values used for holding counters
 *   list_id(in): target list file
 */
int
qdata_save_agg_hentry_to_list (cubthread::entry *thread_p, aggregate_hash_key *key, aggregate_hash_value *value,
			       DB_VALUE *temp_dbval_array, qfile_list_id *list_id, const unsigned int *key_hash)
{
  DB_VALUE tuple_count, hash_val;
  int tuple_size;
  int col = 0, i;
  QFILE_TUPLE_RECORD tplrec = QFILE_TUPLE_RECORD_INITIALIZER;
  int error = NO_ERROR;

  /* the key's hash first, when the list carries it (qdata_agg_hentry_tuple_hash ()) */
  if (key_hash != NULL)
    {
      db_make_int (&hash_val, (int) *key_hash);
      list_id->tpl_descr.f_valp[col++] = &hash_val;
    }

  /* build tuple descriptor */
  for (i = 0; i < key->val_count; i++)
    {
      list_id->tpl_descr.f_valp[col++] = key->values[i];
    }

  /* Propagate shared sums before flattening, exactly like
   * qdata_propagate_shared_accumulators () does before finalization. */
  for (i = 0; i < value->func_count; i++)
    {
      int acc_owner = value->accumulators[i].shared_from - 1;

      if (acc_owner < 0 || acc_owner >= value->func_count)
	{
	  continue;
	}

      value->accumulators[i].curr_cnt = value->accumulators[acc_owner].curr_cnt;
      value->accumulators[i].sum_acc = value->accumulators[acc_owner].sum_acc;
      if (!value->accumulators[acc_owner].sum_acc.is_active)
	{
	  pr_clear_value (value->accumulators[i].value);
	  if (pr_clone_value (value->accumulators[acc_owner].value, value->accumulators[i].value) != NO_ERROR)
	    {
	      return ER_FAILED;
	    }
	}
    }

  for (i = 0; i < value->func_count; i++)
    {
      /* A spilled partial travels as a plain DB_VALUE. Flatten the word
       * accumulator into it first (this rounds once at the spill boundary). */
      if (value->accumulators[i].sum_acc.is_active)
	{
	  if (qdata_sum_acc_flatten_for_spill (&value->accumulators[i].sum_acc, value->accumulators[i].value) != NO_ERROR)
	    {
	      return ER_FAILED;
	    }
	}

      list_id->tpl_descr.f_valp[col++] = value->accumulators[i].value;
      list_id->tpl_descr.f_valp[col++] = value->accumulators[i].value2;

      /* BIGINT: a group's rows past 2^31 in one partial result must not wrap (CBRD-28749) */
      db_make_bigint (&temp_dbval_array[i], value->accumulators[i].curr_cnt);
      list_id->tpl_descr.f_valp[col++] = &temp_dbval_array[i];
    }

  db_make_bigint (&tuple_count, value->tuple_count);
  list_id->tpl_descr.f_valp[col++] = &tuple_count;
  list_id->tpl_descr.f_cnt = col;

  tuple_size = qfile_tuple_size_from_values (&list_id->type_list, list_id->tpl_descr.f_valp, list_id->tpl_descr.f_len,
	       col, &list_id->tpl_descr.has_null);
  if (tuple_size < 0)
    {
      return ER_FAILED;
    }
  list_id->tpl_descr.tpl_size = tuple_size;

  /* add to list file */
  if (tuple_size <= QFILE_MAX_TUPLE_SIZE_IN_PAGE)
    {
      /* a page that cannot be had fails the entry: a parallel merge pairs a group's tuple and its partial entry by
       * their order in two lists (qexec_gby_px_finish ()), so a lost entry would shift every group after it */
      error = qfile_generate_tuple_into_list (thread_p, list_id, T_NORMAL);
    }
  else
    {
      error = qfile_copy_tuple_descr_to_tuple (thread_p, &list_id->type_list, &list_id->tpl_descr, &tplrec);
      if (error != NO_ERROR)
	{
	  goto cleanup;
	}
      error = qfile_add_tuple_to_list (thread_p, list_id, tplrec.tpl);
      if (error != NO_ERROR)
	{
	  goto cleanup;
	}
    }

cleanup:
  if (tplrec.tpl != NULL)
    {
      db_private_free (thread_p, tplrec.tpl);
    }

  /* all ok */
  return error;
}

/*
 * qdata_load_agg_hentry_from_tuple () - load key/value pair from list file
 *   returns: error code or NO_ERROR
 *   thread_p(in): thread
 *   tuple(in): tuple to load from
 *   key(out): group key
 *   value(out): accumulators
 *   list_id(in): list file
 *   key_dom(in): key domains
 *   acc_dom(in): accumulator domains
 */
int
qdata_load_agg_hentry_from_tuple (cubthread::entry *thread_p, QFILE_TUPLE tuple, int hdr_size, aggregate_hash_key *key,
				  aggregate_hash_value *value, tp_domain **key_dom,
				  cubxasl::aggregate_accumulator_domain **acc_dom, unsigned int *key_hash)
{
  DB_VALUE int_val, count_val;
  QFILE_TUPLE_WALK walk;
  bool is_null;
  int i, rc = NO_ERROR;

  /* domain-driven walk: (the key's hash,) key columns, then value/value2/count per function, then the tuple count */
  db_make_int (&int_val, 0);
  db_make_bigint (&count_val, 0);
  qfile_tuple_walk_init (&walk, tuple, hdr_size, (key_hash != NULL ? 1 : 0) + key->val_count + 3 * value->func_count
			 + 1);
  if (key_hash != NULL)
    {
      rc = qfile_tuple_walk_read_value (&walk, &tp_Integer_domain, &int_val, false, &is_null);
      if (rc != NO_ERROR || is_null)
	{
	  return (rc != NO_ERROR) ? rc : ER_FAILED;
	}
      *key_hash = (unsigned int) int_val.data.i;
    }

  /* read key */
  for (i = 0; i < key->val_count; i++)
    {
      (void) pr_clear_value (key->values[i]);
      rc = qfile_tuple_walk_read_value (&walk, key_dom[i], key->values[i], true, &is_null);
      if (rc != NO_ERROR)
	{
	  goto end;
	}
      if (is_null)
	{
	  db_make_null (key->values[i]);
	}
    }

  /* read value */
  for (i = 0; i < value->func_count; i++)
    {
      /* read value */
      (void) pr_clear_value (value->accumulators[i].value);
      rc = qfile_tuple_walk_read_value (&walk, acc_dom[i]->value_dom, value->accumulators[i].value, true, &is_null);
      if (rc != NO_ERROR)
	{
	  goto end;
	}
      if (is_null)
	{
	  db_make_null (value->accumulators[i].value);
	}

      /* read value2 */
      (void) pr_clear_value (value->accumulators[i].value2);
      rc = qfile_tuple_walk_read_value (&walk, acc_dom[i]->value2_dom, value->accumulators[i].value2, true, &is_null);
      if (rc != NO_ERROR)
	{
	  goto end;
	}
      if (is_null)
	{
	  db_make_null (value->accumulators[i].value2);
	}

      /* read the accumulator's count, a BIGINT (qdata_save_agg_hentry_to_list ()) */
      rc = qfile_tuple_walk_read_value (&walk, &tp_Bigint_domain, &count_val, true, &is_null);
      if (rc != NO_ERROR)
	{
	  goto end;
	}
      if (is_null)
	{
	  /* should not happen */
	  rc = ER_FAILED;
	  goto end;
	}
      value->accumulators[i].curr_cnt = db_get_bigint (&count_val);
    }

  /* read tuple count */
  rc = qfile_tuple_walk_read_value (&walk, &tp_Bigint_domain, &count_val, true, &is_null);
  if (rc != NO_ERROR)
    {
      goto end;
    }
  if (is_null)
    {
      /* should not happen */
      rc = ER_FAILED;
      goto end;
    }
  value->tuple_count = db_get_bigint (&count_val);

end:
  return rc;
}

/*
 * qdata_agg_hentry_tuple_hash () - the key's hash a partial entry carries as its first column (a spilled partition's
 *                                  layout, qdata_save_agg_hentry_to_list () with key_hash)
 *   returns: the hash
 *   tuple(in): the entry
 *   hdr_size(in): the list's tuple header size
 *   type_cnt(in): the list's column count
 */
unsigned int
qdata_agg_hentry_tuple_hash (QFILE_TUPLE tuple, int hdr_size, int type_cnt)
{
  QFILE_TUPLE_WALK walk;
  DB_VALUE v;
  bool is_null = true;

  db_make_int (&v, 0);
  qfile_tuple_walk_init (&walk, tuple, hdr_size, type_cnt);
  (void) qfile_tuple_walk_read_value (&walk, &tp_Integer_domain, &v, false, &is_null);
  assert (!is_null);
  return (unsigned int) db_get_int (&v);
}

/*
 * qdata_load_agg_hkey_from_tuple () - load the group key of a partial entry
 *   returns: error code or NO_ERROR
 *   thread_p(in): thread
 *   tuple(in): the entry
 *   hdr_size(in): the list's tuple header size
 *   type_cnt(in): the list's column count
 *   key(out): group key
 *   key_dom(in): key domains
 *   copy(in): the values are copied, or point into the tuple
 */
int
qdata_load_agg_hkey_from_tuple (cubthread::entry *thread_p, QFILE_TUPLE tuple, int hdr_size, int type_cnt,
				aggregate_hash_key *key, tp_domain **key_dom, bool copy)
{
  QFILE_TUPLE_WALK walk;
  bool is_null;
  int i, rc = NO_ERROR;

  /* copy false: the values point into the tuple and last as long as it stays fixed -- enough for a key that is only
   * hashed (a split choosing the key's partition); a key kept past the tuple is copied.
   * The walk sizes the NULL bitmap by the tuple's column count -- the list's type_cnt (key columns, three per
   * aggregate, the tuple count), not the key's: past 32 columns the bitmap takes another word and the key
   * columns sit further in */
  qfile_tuple_walk_init (&walk, tuple, hdr_size, type_cnt);
  for (i = 0; i < key->val_count; i++)
    {
      (void) pr_clear_value (key->values[i]);
      rc = qfile_tuple_walk_read_value (&walk, key_dom[i], key->values[i], copy, &is_null);
      if (rc != NO_ERROR)
	{
	  return rc;
	}
      if (is_null)
	{
	  db_make_null (key->values[i]);
	}
    }
  return NO_ERROR;
}

/*
 * qdata_load_agg_hentry_from_list () - load key/value pair from list file
 *   returns: error code or NO_ERROR
 *   thread_p(in): thread
 *   list_scan_id(in): list scan
 *   key(out): group key
 *   value(out): accumulators
 *   key_dom(in): key domains
 *   acc_dom(in): accumulator domains
 */
SCAN_CODE
qdata_load_agg_hentry_from_list (cubthread::entry *thread_p, qfile_list_scan_id *list_scan_id,
				 aggregate_hash_key *key, aggregate_hash_value *value, tp_domain **key_dom,
				 cubxasl::aggregate_accumulator_domain **acc_dom)
{
  SCAN_CODE sc;
  QFILE_TUPLE_RECORD tuple_rec;

  sc = qfile_scan_list_next (thread_p, list_scan_id, &tuple_rec, PEEK);
  if (sc == S_SUCCESS)
    {
      if (qdata_load_agg_hentry_from_tuple (thread_p, tuple_rec.tpl, list_scan_id->list_id.type_list.hdr_size, key,
					    value, key_dom, acc_dom) != NO_ERROR)
	{
	  return S_ERROR;
	}
    }

  return sc;
}

/*
 * qdata_save_agg_htable_to_list () - save aggregate hash table to list file
 *   returns: error code or NO_ERROR
 *   thread_p(in): thread
 *   hash_table(in): the table
 *   tuple_list_id(in): list file containing unsorted tuples
 *   partial_list_id(in): list file containing partial accumulators
 *   temp_dbval_array(in): array of temporary values used for holding counters
 *
 * NOTE: This function will clear the hash table!
 */
int
qdata_save_agg_htable_to_list (cubthread::entry *thread_p, agg_group_table *hash_table, qfile_list_id *tuple_list_id,
			       qfile_list_id *partial_list_id, db_value *temp_dbval_array)
{
  aggregate_hash_value *value;
  aggregate_hash_key *key;
  agg_group *group;
  unsigned int gid;
  int rc;

  /* check nulls */
  if (hash_table == NULL || tuple_list_id == NULL || partial_list_id == NULL)
    {
      return ER_FAILED;
    }

  for (gid = 0; gid < hash_table->n_dir; gid++)
    {
      group = qdata_group_table_at (hash_table, gid);
      if (group == NULL)
	{
	  continue;
	}
      value = qdata_group_view (hash_table->slab, group, &tuple_list_id->type_list, &key);

      /* dump first tuple to unsorted list */
      if (value->first_tuple.tpl != NULL)
	{
	  rc = qfile_add_tuple_to_list (thread_p, tuple_list_id, value->first_tuple.tpl);
	  if (rc != NO_ERROR)
	    {
	      return rc;
	    }
	}

      if (value->tuple_count > 0)
	{
	  /* dump accumulators to partial list */
	  rc = qdata_save_agg_hentry_to_list (thread_p, key, value, temp_dbval_array, partial_list_id);
	  if (rc != NO_ERROR)
	    {
	      return rc;
	    }
	}
    }

  /* clear hash table; memory will no longer be used */
  qdata_group_table_clear (thread_p, hash_table);

  /* all ok */
  return NO_ERROR;
}

/*
 * qdata_aggregate_list_domain () - the domain an aggregate's DISTINCT or sorted list opens with
 *   return: a MEDIAN / PERCENTILE's list domain, which its key sorts (pt_set_interpolation_list_domain); the
 *	     argument's for any other aggregate
 */
tp_domain *
qdata_aggregate_list_domain (const VAL_DESCR *vd, const cubxasl::aggregate_list_node *agg_p)
{
  return QPROC_IS_INTERPOLATION_FUNC (agg_p) ? agg_p->sort_list->pos_descr.dom : agg_p->operands->value.domain;
}

/*
 * qdata_update_agg_interpolation_func_value_and_domain () - a MEDIAN / PERCENTILE value converted to the function's
 *   domain before it goes into the function's list
 *   return: NO_ERROR, or ER_ARG_CAN_NOT_BE_CASTED_TO_DESIRED_DOMAIN for any value the function's type does not take
 *	     (a CBRD-27583 specification change)
 *   agg_p(in): the function; XASL generation decided its domain and its list's
 *   dbval(in/out): the value, replaced by its conversion
 *
 * The function's domain is DOUBLE for a number or a string, a date or time type's own, or any number for
 * PERCENTILE_DISC; the list holds that type (pt_set_interpolation_list_domain).
 */
int
qdata_update_agg_interpolation_func_value_and_domain (const VAL_DESCR *vd, cubxasl::aggregate_list_node *agg_p,
    DB_VALUE *dbval)
{
  assert (dbval != NULL && agg_p != NULL && QPROC_IS_INTERPOLATION_FUNC (agg_p) && agg_p->sort_list != NULL
	  && agg_p->list_id != NULL && agg_p->list_id->type_list.type_cnt == 1);

  if (DB_IS_NULL (dbval))
    {
      return NO_ERROR;
    }

  TP_DOMAIN *domain = agg_p->domain;
  assert (TP_DOMAIN_TYPE (agg_p->list_id->type_list.domp[0]) == TP_DOMAIN_TYPE (domain));
  /* the converter the compiler planned (domain_plan_aggregate_accumulator); none for an argument of the function's
   * type */
  const TP_VALUE_CONVERTER conv = agg_p->accumulator_domain.operand_coercion.conv[1];
  if (conv == NULL)
    {
      return NO_ERROR;
    }
  DB_VALUE converted;
  if (tp_value_convert (conv, domain, dbval, &converted) != DOMAIN_COMPATIBLE)
    {
      pr_clear_value (&converted);
      er_clear ();
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_ARG_CAN_NOT_BE_CASTED_TO_DESIRED_DOMAIN, 2,
	      fcode_get_uppercase_name (agg_p->function), pr_type_name (TP_DOMAIN_TYPE (domain)));
      return ER_ARG_CAN_NOT_BE_CASTED_TO_DESIRED_DOMAIN;
    }
  pr_clear_value (dbval);
  *dbval = converted;
  return NO_ERROR;
}

/*
 * qdata_group_concat_argument_type () - CBRD-27583: the type of a GROUP_CONCAT's argument, which the compiler
 *   planned the cast of a value into the function's domain for (accumulator_domain.operand_coercion.conv[1],
 *   domain_plan_aggregate_accumulator)
 */
static DB_TYPE
qdata_group_concat_argument_type (const AGGREGATE_TYPE *agg_p)
{
  const REGU_VARIABLE *operand = &agg_p->operands->value;
  const TP_DOMAIN *argument = operand->type == TYPE_INARITH || operand->type == TYPE_OUTARITH
			      ? operand->value.arithptr->domain : operand->domain;
  return argument != NULL ? TP_DOMAIN_TYPE (argument) : DB_TYPE_NULL;
}

/*
 * qdata_group_concat_capacity () - CBRD-27926: the byte capacity of the GROUP_CONCAT accumulator's buffer, which
 *   counts only while the accumulator still holds the buffer it was recorded for; 0 = unknown
 */
static int *
qdata_group_concat_capacity (AGGREGATE_TYPE *agg_p)
{
  if (agg_p->info.group_concat.buf != db_get_string (agg_p->accumulator.value))
    {
      agg_p->info.group_concat.capacity = 0;
    }
  return &agg_p->info.group_concat.capacity;
}

/*
 * qdata_group_concat_first_value() - concatenates the first value
 *   return: NO_ERROR, or ER_code
 *   thread_p(in) :
 *   agg_p(in)	  : GROUP_CONCAT aggregate
 *   dbvalue(in)  : current value
 */
int
qdata_group_concat_first_value (THREAD_ENTRY *thread_p, const VAL_DESCR *vd, AGGREGATE_TYPE *agg_p, DB_VALUE *dbvalue)
{
  TP_DOMAIN *domain = agg_p->domain;
  TP_DOMAIN *result_domain;
  DB_TYPE agg_type;
  int max_allowed_size;
  int error_code = NO_ERROR;

  agg_type = DB_VALUE_DOMAIN_TYPE (agg_p->accumulator.value);
  /* init the aggregate value domain */
  error_code = db_value_domain_init (agg_p->accumulator.value, agg_type, DB_DEFAULT_PRECISION, DB_DEFAULT_SCALE);
  if (error_code != NO_ERROR)
    {
      ASSERT_ERROR ();
      /* dbvalue is caller-owned (a copy in serial, a peeked value in parallel); the caller clears it. */
      return error_code;
    }

  error_code = db_string_make_empty_typed_string (agg_p->accumulator.value, agg_type, DB_DEFAULT_PRECISION,
	       TP_DOMAIN_CODESET (domain),
	       TP_DOMAIN_COLLATION (domain));
  if (error_code != NO_ERROR)
    {
      ASSERT_ERROR ();
      return error_code;
    }

  if (prm_get_bool_value (PRM_ID_ORACLE_STYLE_EMPTY_STRING) == true)
    {
      agg_p->accumulator.value->domain.general_info.is_null = 0;
    }
  /* a new group starts a new buffer: a freed buffer's address may come back */
  agg_p->info.group_concat.capacity = 0;

  /* concat the first value: CBRD-27583: a value that is not a string casts into the function's domain, which
   * its accumulator keeps (qdata_concatenate_dbval) */
  result_domain = domain;

  max_allowed_size = (int) prm_get_bigint_value (PRM_ID_GROUP_CONCAT_MAX_LEN);

  error_code = qdata_concatenate_dbval (thread_p, agg_p->accumulator.value, dbvalue,
					qdata_group_concat_capacity (agg_p), result_domain, max_allowed_size,
					"GROUP_CONCAT()", qdata_group_concat_argument_type (agg_p),
					agg_p->accumulator_domain.operand_coercion.conv[1]);
  agg_p->info.group_concat.buf = db_get_string (agg_p->accumulator.value);
  if (error_code != NO_ERROR)
    {
      ASSERT_ERROR ();
      /* dbvalue is caller-owned; the caller clears it. */
      return error_code;
    }

  return NO_ERROR;
}

/*
 * qdata_group_concat_value() - concatenates a value
 *   return: NO_ERROR, or ER_code
 *   thread_p(in) :
 *   agg_p(in)	  : GROUP_CONCAT aggregate
 *   dbvalue(in)  : current value
 */
int
qdata_group_concat_value (THREAD_ENTRY *thread_p, const VAL_DESCR *vd, AGGREGATE_TYPE *agg_p, DB_VALUE *dbvalue)
{
  TP_DOMAIN *domain = agg_p->domain;
  TP_DOMAIN *result_domain;
  DB_TYPE agg_type;
  int max_allowed_size;
  int error_code;

  agg_type = DB_VALUE_DOMAIN_TYPE (agg_p->accumulator.value);

  /* CBRD-27583: a value that is not a string casts into the function's domain (qdata_concatenate_dbval) */
  result_domain = domain;

  max_allowed_size = (int) prm_get_bigint_value (PRM_ID_GROUP_CONCAT_MAX_LEN);

  /* add separator if specified (it may be the case for bit string) */
  if (!DB_IS_NULL (agg_p->accumulator.value2))
    {
      /* the separator is a string, which casts nothing */
      error_code = qdata_concatenate_dbval (thread_p, agg_p->accumulator.value, agg_p->accumulator.value2,
					    qdata_group_concat_capacity (agg_p), result_domain, max_allowed_size,
					    "GROUP_CONCAT()", DB_TYPE_NULL, NULL);
      agg_p->info.group_concat.buf = db_get_string (agg_p->accumulator.value);
      if (error_code != NO_ERROR)
	{
	  return ER_FAILED;
	}
    }
  else
    {
      /* a bit string takes no default separator; oracle_style_empty_string makes SEPARATOR '' NULL, which adds
       * nothing as an empty one would. value2 is never filled here: a parallel scan's merge would allocate it on
       * heap 0 and the coordinator would free it on its own heap. */
      assert (agg_type == DB_TYPE_VARBIT || agg_type == DB_TYPE_BIT
	      || prm_get_bool_value (PRM_ID_ORACLE_STYLE_EMPTY_STRING));
    }

  error_code = qdata_concatenate_dbval (thread_p, agg_p->accumulator.value, dbvalue,
					qdata_group_concat_capacity (agg_p), result_domain, max_allowed_size,
					"GROUP_CONCAT()", qdata_group_concat_argument_type (agg_p),
					agg_p->accumulator_domain.operand_coercion.conv[1]);
  agg_p->info.group_concat.buf = db_get_string (agg_p->accumulator.value);
  if (error_code != NO_ERROR)
    {
      /* dbvalue is caller-owned; the caller clears it. */
      return ER_FAILED;
    }

  return NO_ERROR;
}

static int
qdata_aggregate_interpolation (cubthread::entry *thread_p, const VAL_DESCR *vd, cubxasl::aggregate_list_node *agg_p,
			       QFILE_LIST_SCAN_ID *scan_id)
{
  int error = NO_ERROR;
  INT64 tuple_count;
  double row_num_d, f_row_num_d, c_row_num_d, percentile_d;
  FUNC_CODE function;
  double cur_group_percentile;

  assert (agg_p != NULL && scan_id != NULL && scan_id->status == S_OPENED);
  assert (QPROC_IS_INTERPOLATION_FUNC (agg_p));

  function = agg_p->function;
  cur_group_percentile = agg_p->info.percentile.cur_group_percentile;

  tuple_count = scan_id->list_id.tuple_cnt;
  if (tuple_count < 1)
    {
      return NO_ERROR;
    }

  if (function == PT_MEDIAN)
    {
      percentile_d = 0.5;
    }
  else
    {
      percentile_d = cur_group_percentile;

      if (function == PT_PERCENTILE_DISC)
	{
	  percentile_d = ceil (percentile_d * tuple_count) / tuple_count;
	}
    }

  row_num_d = ((double) (tuple_count - 1)) * percentile_d;
  f_row_num_d = floor (row_num_d);

  if (function == PT_PERCENTILE_DISC)
    {
      c_row_num_d = f_row_num_d;
    }
  else
    {
      c_row_num_d = ceil (row_num_d);
    }

  /* the list holds the function's type, so the interpolation keeps the decided domain */
  TP_DOMAIN *domain = agg_p->domain;
  error =
	  qdata_get_interpolation_function_result (thread_p, scan_id, scan_id->list_id.type_list.domp[0], 0, row_num_d,
	      f_row_num_d, c_row_num_d, agg_p->accumulator.value, &domain,
	      agg_p->function);
  assert (error != NO_ERROR || domain == agg_p->domain);

  return error;
}
