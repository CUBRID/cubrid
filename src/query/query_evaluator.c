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
 * query_evaluator.c - Predicate evaluator
 */

#ident "$Id$"

#include "config.h"

#include <stdio.h>
#include <string.h>

#include "system_parameter.h"
#include "error_manager.h"
#include "heap_file.h"
#include "fetch.h"
#include "list_file.h"
#include "qfile_tuple_layout.h"
#include "object_primitive.h"
#include "object_representation.h"
#include "regu_var.hpp"
#include "set_object.h"
#include "xasl.h"
#include "dbtype.h"
#include "query_executor.h"
#include "query_opfunc.h"
#include "expr_compile.h"
#include "dbtype.h"
#include "language_support.h"
#include "memory_context.h"
#include "string_opfunc.h"
#include "thread_entry.hpp"
#include "xasl_predicate.hpp"

// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

#define UNKNOWN_CARD   -2	/* Unknown cardinality of a set member */

/* What an ALL/SOME term compares its item with: a collection's elements by `element`, the row's cell of their one key,
 * else by their keys in the item's row of the type pair comparison table (`row`), else `each` for every element;
 * `all` for every value of a list or a right side that is no collection. */
struct EVAL_ELEMENTS
{
  const DOMAIN_COMPARE *all;
  const DOMAIN_COMPARE *each;
  int row;			/* -1: none */
  const DOMAIN_COMPARE *element;	/* NULL: none */
};

static DB_LOGICAL eval_negative (DB_LOGICAL res);
static DB_LOGICAL eval_logical_result (DB_LOGICAL res1, DB_LOGICAL res2);
static DB_LOGICAL eval_value_rel_cmp (THREAD_ENTRY * thread_p, DB_VALUE * dbval1, DB_VALUE * dbval2,
				      REL_OP rel_operator, const COMP_EVAL_TERM * et_comp, const val_descr * vd,
				      const DOMAIN_COMPARE * compare);
static DB_LOGICAL eval_some_eval (THREAD_ENTRY * thread_p, DB_VALUE * item, DB_SET * set, REL_OP rel_operator,
				  const EVAL_ELEMENTS * elements, const val_descr * vd);
static DB_LOGICAL eval_all_eval (THREAD_ENTRY * thread_p, DB_VALUE * item, DB_SET * set, REL_OP rel_operator,
				 const EVAL_ELEMENTS * elements, const val_descr * vd);
static int eval_item_card_set (THREAD_ENTRY * thread_p, DB_VALUE * item, DB_SET * set, REL_OP rel_operator);
static DB_LOGICAL eval_some_list_eval (THREAD_ENTRY * thread_p, DB_VALUE * item, QFILE_LIST_ID * list_id,
				       REL_OP rel_operator, const DOMAIN_COMPARE * compare, const val_descr * vd);
static DB_LOGICAL eval_all_list_eval (THREAD_ENTRY * thread_p, DB_VALUE * item, QFILE_LIST_ID * list_id,
				      REL_OP rel_operator, const DOMAIN_COMPARE * compare, const val_descr * vd);
static int eval_item_card_sort_list (THREAD_ENTRY * thread_p, DB_VALUE * item, QFILE_LIST_ID * list_id);
static DB_LOGICAL eval_sub_multi_set_to_sort_list (THREAD_ENTRY * thread_p, DB_SET * set1, QFILE_LIST_ID * list_id);
static DB_LOGICAL eval_sub_sort_list_to_multi_set (THREAD_ENTRY * thread_p, QFILE_LIST_ID * list_id, DB_SET * set);
static DB_LOGICAL eval_sub_sort_list_to_sort_list (THREAD_ENTRY * thread_p, QFILE_LIST_ID * list_id1,
						   QFILE_LIST_ID * list_id2);
static DB_LOGICAL eval_eq_multi_set_to_sort_list (THREAD_ENTRY * thread_p, DB_SET * set, QFILE_LIST_ID * list_id);
static DB_LOGICAL eval_ne_multi_set_to_sort_list (THREAD_ENTRY * thread_p, DB_SET * set, QFILE_LIST_ID * list_id);
static DB_LOGICAL eval_le_multi_set_to_sort_list (THREAD_ENTRY * thread_p, DB_SET * set, QFILE_LIST_ID * list_id);
static DB_LOGICAL eval_lt_multi_set_to_sort_list (THREAD_ENTRY * thread_p, DB_SET * set, QFILE_LIST_ID * list_id);
static DB_LOGICAL eval_le_sort_list_to_multi_set (THREAD_ENTRY * thread_p, QFILE_LIST_ID * list_id, DB_SET * set);
static DB_LOGICAL eval_lt_sort_list_to_multi_set (THREAD_ENTRY * thread_p, QFILE_LIST_ID * list_id, DB_SET * set);
static DB_LOGICAL eval_eq_sort_list_to_sort_list (THREAD_ENTRY * thread_p, QFILE_LIST_ID * list_id1,
						  QFILE_LIST_ID * list_id2);
static DB_LOGICAL eval_ne_sort_list_to_sort_list (THREAD_ENTRY * thread_p, QFILE_LIST_ID * list_id1,
						  QFILE_LIST_ID * list_id2);
static DB_LOGICAL eval_le_sort_list_to_sort_list (THREAD_ENTRY * thread_p, QFILE_LIST_ID * list_id1,
						  QFILE_LIST_ID * list_id2);
static DB_LOGICAL eval_lt_sort_list_to_sort_list (THREAD_ENTRY * thread_p, QFILE_LIST_ID * list_id1,
						  QFILE_LIST_ID * list_id2);
static DB_LOGICAL eval_multi_set_to_sort_list (THREAD_ENTRY * thread_p, DB_SET * set, QFILE_LIST_ID * list_id,
					       REL_OP rel_operator);
static DB_LOGICAL eval_sort_list_to_multi_set (THREAD_ENTRY * thread_p, QFILE_LIST_ID * list_id, DB_SET * set,
					       REL_OP rel_operator);
static DB_LOGICAL eval_sort_list_to_sort_list (THREAD_ENTRY * thread_p, QFILE_LIST_ID * list_id1,
					       QFILE_LIST_ID * list_id2, REL_OP rel_operator);
static DB_LOGICAL eval_set_list_cmp (THREAD_ENTRY * thread_p, const COMP_EVAL_TERM * et_comp, val_descr * vd,
				     DB_VALUE * dbval1, DB_VALUE * dbval2);

/*
 * eval_negative () - negate the result
 *   return: DB_LOGICAL (V_TRUE, V_FALSE, V_UNKNOWN or V_ERROR)
 *   res(in): result
 */
static DB_LOGICAL
eval_negative (DB_LOGICAL res)
{
  /* negate the result */
  if (res == V_TRUE)
    {
      return V_FALSE;
    }
  else if (res == V_FALSE)
    {
      return V_TRUE;
    }

  /* V_ERROR, V_UNKNOWN */
  return res;
}

/*
 * eval_logical_result () - evaluate the given two results
 *   return: DB_LOGICAL (V_TRUE, V_FALSE, V_UNKNOWN or V_ERROR)
 *   res1(in): first result
 *   res2(in): second result
 */
static DB_LOGICAL
eval_logical_result (DB_LOGICAL res1, DB_LOGICAL res2)
{
  if (res1 == V_ERROR || res2 == V_ERROR)
    {
      return V_ERROR;
    }

  if (res1 == V_TRUE && res2 == V_TRUE)
    {
      return V_TRUE;
    }
  else if (res1 == V_FALSE || res2 == V_FALSE)
    {
      return V_FALSE;
    }

  return V_UNKNOWN;
}

/*
 * Predicate Evaluation
 */

/*
 * Planned comparisons
 *
 * A comparison term's resolved comparison holds the comparison tp_value_compare_with_error makes between its sides'
 * values, decided by the unpack from the compiled domains: the converters in the order that function runs them, the
 * type whose cmpval compares, the collation, and its outcome when a conversion fails. The row runs them; it resolves
 * nothing.
 */

/* tp_value_compare_with_error on the values (comparison method VALUES): a NULL element, or a side whose domain leaves
 * its values' type or collation to the data; constant-initialized */
static constexpr DOMAIN_COMPARE
eval_values_comparison ()
{
  DOMAIN_COMPARE compare = DOMAIN_COMPARE ();
  compare.method = DOMAIN_COMPARE_VALUES;
  compare.codeset_side = -1;
  return compare;
}

static constexpr DOMAIN_COMPARE eval_Compare_values = eval_values_comparison ();

/* The element comparisons of a set or list comparison: the collections' elements are their data, so the comparison
 * reads the key pair table by the two values' keys. */
static constexpr DOMAIN_COMPARE
eval_keys_comparison (void)
{
  DOMAIN_COMPARE compare = eval_values_comparison ();
  compare.method = DOMAIN_COMPARE_KEYS;
  return compare;
}

static constexpr DOMAIN_COMPARE eval_Compare_elements = eval_keys_comparison ();

/* The comparison a term makes: the unpack's decision, carried by the term itself; none leaves it to the values. */
static inline const DOMAIN_COMPARE *
eval_resolved_compare (const COMP_EVAL_TERM * et_comp)
{
  return et_comp->compare != NULL ? et_comp->compare : &eval_Compare_values;
}

/* A computed collection's elements against the item's row of the type pair comparison table; an item whose key has no
 * row (domain_compare_key_row) compares each element by the two values' keys. */
static inline void
eval_element_row (int row, EVAL_ELEMENTS * elements)
{
  elements->row = row;
  if (row < 0)
    {
      elements->each = &eval_Compare_elements;
    }
}

/* What an ALL/SOME term compares its item with: the unpack's decision (ALSM_EVAL_TERM.compare, compare_row). */
static inline void
eval_resolved_elements (const ALSM_EVAL_TERM * et_alsm, EVAL_ELEMENTS * elements)
{
  elements->all = elements->each = &eval_Compare_values;
  elements->row = -1;
  elements->element = et_alsm->compare_each;
  if (et_alsm->compare != NULL)
    {
      elements->all = et_alsm->compare;
      if (elements->all->method == DOMAIN_COMPARE_KEYS)
	{
	  /* the key pair table holds for any value the right side has */
	  elements->each = elements->all;
	}
      return;
    }
  eval_element_row (et_alsm->compare_row, elements);
}

/* Whether an element compares as the set holds it: set_get_element's copy changes an OID and a value without its data
 * (setobj_get_element), and nothing else. */
static bool
eval_element_as_held (const DB_VALUE * element)
{
  const DB_TYPE type = DB_VALUE_TYPE (element);
  switch (type)
    {
    case DB_TYPE_OID:
      return false;
    case DB_TYPE_STRING:
      return db_get_string (element) != NULL;
    case DB_TYPE_OBJECT:
      return db_get_object (element) != NULL;
    case DB_TYPE_BLOB:
    case DB_TYPE_CLOB:
    case DB_TYPE_ELO:
      return db_get_elo (element) != NULL;
    default:
      return !TP_IS_SET_TYPE (type) || db_get_set (element) != NULL;
    }
}

/* The resolution an item's row holds for an element: by its type and, for a string or an ENUM, its collation. */
static inline const DOMAIN_COMPARE *
eval_element_compare (int row, const DB_VALUE * element)
{
  const DOMAIN_COMPARE *compare = domain_compare_row_entry (row, element);
  return compare != NULL ? compare : &eval_Compare_values;
}

/*
 * eval_compare_resolved () - a comparison decided before any row: tp_value_compare_with_error's NULL rule, then the
 *			     comparison method the decided comparison names, on the row's values
 */
static DB_VALUE_COMPARE_RESULT
eval_compare_resolved (THREAD_ENTRY * thread_p, const DOMAIN_COMPARE * compare, const val_descr * vd,
		       const DB_VALUE * dbval1, const DB_VALUE * dbval2, int total_order, bool * can_compare)
{
  const DB_VALUE *value[2] = { dbval1, dbval2 };
  if (DB_IS_NULL (value[0]))
    {
      return DB_IS_NULL (value[1]) ? (total_order ? DB_EQ : DB_UNK) : (total_order ? DB_LT : DB_UNK);
    }
  if (DB_IS_NULL (value[1]))
    {
      return total_order ? DB_GT : DB_UNK;
    }
  /* one switch on the comparison method the resolved comparison names */
  switch (compare->method)
    {
    case DOMAIN_COMPARE_DIRECT:
      return compare->cmp->cmpval ((DB_VALUE *) value[0], (DB_VALUE *) value[1], compare->coercion, total_order, NULL,
				   compare->collation);

    case DOMAIN_COMPARE_CONVERT:
      return domain_compare_converted (compare, value[0], value[1], total_order, can_compare);

    case DOMAIN_COMPARE_OBJECT:
    case DOMAIN_COMPARE_KEYS:
      /* an object side meets OIDs on the server, and a collection's elements are its data: the key pair table's
       * comparison of the two values' keys */
      return domain_compare_by_type_pair (value[0], value[1], 1, total_order, can_compare);

    default:
      /* RANK, COLLATIONS */
      return domain_compare_values (compare, value[0], value[1], total_order, can_compare);
    }
}

#if !defined (NDEBUG)
/* The debug cross-checks' report of a resolved comparison and its values (optdebug), before they assert. */
static void
eval_report_resolved_compare (const char *what, const DOMAIN_COMPARE * compare, const DB_VALUE * dbval1,
			      const DB_VALUE * dbval2, const COMP_EVAL_TERM * et_comp, const val_descr * vd)
{
  const DB_VALUE *values[2] = { dbval1, dbval2 };
  char sides[2][96];
  for (int i = 0; i < 2; i++)
    {
      const DB_TYPE type = DB_IS_NULL (values[i]) ? DB_TYPE_NULL : DB_VALUE_DOMAIN_TYPE (values[i]);
      const int collation = TP_IS_CHAR_TYPE (type) ? db_get_string_collation (values[i])
	: type == DB_TYPE_ENUMERATION ? db_get_enum_collation (values[i]) : -1;
      const int codeset = TP_IS_CHAR_TYPE (type) ? db_get_string_codeset (values[i])
	: type == DB_TYPE_ENUMERATION ? db_get_enum_codeset (values[i]) : -1;
      snprintf (sides[i], sizeof (sides[i]), "type=%d collation=%d codeset=%d", (int) type, collation, codeset);
    }
  fprintf (stderr, "planned comparison %s: kernel=%d first=%d source=%d,%d converted_first=%d "
	   "collation=%d codeset_side=%d | lhs %s | rhs %s\n", what, (int) compare->method,
	   (int) compare->first, (int) compare->source[0], (int) compare->source[1],
	   (int) compare->converted_first, compare->collation, compare->codeset_side, sides[0], sides[1]);
}

/* the side's value has the type its converters were resolved for: a VARCHAR value bound to a CHAR(n) position keeps
 * its own type (do_cast_host_variables_to_expected_domain); a CHAR and a VARCHAR source differ only in their string
 * targets' converters, and a string compared with a string is DIRECT, without a converter */
static bool
eval_value_is_source (const DB_VALUE * value, int source)
{
  const DB_TYPE type = DB_VALUE_DOMAIN_TYPE (value);
  return type == (DB_TYPE) source || (TP_IS_CHAR_TYPE (type) && TP_IS_CHAR_TYPE ((DB_TYPE) source));
}

/*
 * eval_assert_resolved_sides () - debug cross-check before the comparison method: a side read from the row has the type
 *				  its converters and cmpval were decided for
 */
static void
eval_assert_resolved_sides (const DOMAIN_COMPARE * compare, const DB_VALUE * dbval1, const DB_VALUE * dbval2,
			    const COMP_EVAL_TERM * et_comp, const val_descr * vd)
{
  if (compare->method == DOMAIN_COMPARE_OBJECT || compare->method == DOMAIN_COMPARE_KEYS)
    {
      /* the key pair table reads the values' own keys */
      if (compare->method == DOMAIN_COMPARE_KEYS && et_comp != NULL)
	{
	  /* CBRD-27583: a side of a filter or function index stream (stored in the catalog; its comparisons are decided
	   * at unpack) has values of its regu domain's type */
	  const REGU_VARIABLE *regu[2] = { et_comp->lhs, et_comp->rhs };
	  const DB_VALUE *value[2] = { dbval1, dbval2 };
	  for (int side = 0; side < 2; side++)
	    {
	      assert (regu[side] == NULL || regu[side]->domain == NULL || domain_is_variable (regu[side]->domain)
		      || DB_IS_NULL (value[side])
		      || eval_value_is_source (value[side], TP_DOMAIN_TYPE (regu[side]->domain)));
	    }
	}
      return;
    }
  const bool lhs = DB_IS_NULL (dbval1) || eval_value_is_source (dbval1, compare->source[0]);
  const bool rhs = DB_IS_NULL (dbval2) || eval_value_is_source (dbval2, compare->source[1]);
  if (!lhs || !rhs)
    {
      eval_report_resolved_compare ("side type", compare, dbval1, dbval2, et_comp, vd);
    }
  assert (lhs && rhs);
}
#endif

/*
 * eval_compare_by_values () - comparison method VALUES, the exception to deciding before the rows: a NULL answers by
 *			      tp_value_compare_with_error's NULL rule, which decides nothing, and two values by their
 *			      types
 */
static DB_VALUE_COMPARE_RESULT
eval_compare_by_values (const DB_VALUE * value1, const DB_VALUE * value2, int total_order, bool * can_compare)
{
  if (DB_IS_NULL (value1))
    {
      return DB_IS_NULL (value2) ? (total_order ? DB_EQ : DB_UNK) : (total_order ? DB_LT : DB_UNK);
    }
  if (DB_IS_NULL (value2))
    {
      return total_order ? DB_GT : DB_UNK;
    }
  return tp_value_compare_with_error (value1, value2, 1, total_order, can_compare);
}

/*
 * eval_compare_values_with () - a comparison of two values decided before any row outside a predicate term:
 *				tp_value_compare_with_error's NULL rule and the comparison method it names
 *   return: the result; *can_compare false with tp_value_compare_with_error's error where the values do not compare
 *   compare(in): the comparison; method VALUES leaves it to the values
 *   can_compare(out): NULL for tp_value_compare's contract, which asks nothing: values that do not compare answer by
 *		       their rank without an error
 */
static DB_VALUE_COMPARE_RESULT
eval_compare_values_with (THREAD_ENTRY * thread_p, const DOMAIN_COMPARE * compare, const val_descr * vd,
			  const DB_VALUE * value1, const DB_VALUE * value2, int total_order, bool * can_compare)
{
  if (can_compare != NULL)
    {
      *can_compare = true;
    }
  if (compare->method != DOMAIN_COMPARE_VALUES)
    {
#if !defined (NDEBUG)
      eval_assert_resolved_sides (compare, value1, value2, NULL, vd);
#endif
      return eval_compare_resolved (thread_p, compare, vd, value1, value2, total_order, can_compare);
    }
  return eval_compare_by_values (value1, value2, total_order, can_compare);
}

/*
 * eval_compare_values_resolved () - eval_compare_values_with over a comparison unpack decided: a merge column pair, a
 *				    LIMIT, an instnum bound, FIELD, NULLIF, LEAST and GREATEST
 *   compare(in): the decided comparison; unpack decides one for every such pair
 */
DB_VALUE_COMPARE_RESULT
eval_compare_values_resolved (THREAD_ENTRY * thread_p, const DOMAIN_COMPARE * compare, const val_descr * vd,
			      const DB_VALUE * value1, const DB_VALUE * value2, int total_order, bool * can_compare)
{
  assert (compare != NULL);
  return eval_compare_values_with (thread_p, compare, vd, value1, value2, total_order, can_compare);
}

/* a comparison's result as its relational operator reads it (eval_value_rel_cmp and the operator functions) */
STATIC_INLINE DB_LOGICAL eval_rel_result (REL_OP rel_operator, int result, const DB_VALUE * dbval1,
					  const DB_VALUE * dbval2) __attribute__ ((ALWAYS_INLINE));

/*
 * eval_value_rel_cmp () - Compare two db_values according to the given
 *                       relational operator
 *   return: DB_LOGICAL (V_TRUE, V_FALSE, V_UNKNOWN or V_ERROR)
 *   dbval1(in): first db_value
 *   dbval2(in): second db_value
 *   rel_operator(in): Relational operator
 *   et_comp(in): compound evaluation term
 *   vd(in): value descriptor of the term's execution
 *   compare(in): the decision of an element comparison, or the term's decision its caller read (eval_compare_term);
 *		  NULL: the term's
 */
static DB_LOGICAL
eval_value_rel_cmp (THREAD_ENTRY * thread_p, DB_VALUE * dbval1, DB_VALUE * dbval2, REL_OP rel_operator,
		    const COMP_EVAL_TERM * et_comp, const val_descr * vd, const DOMAIN_COMPARE * compare)
{
  int result;
  bool comparable = true;

  /*
   * we get here for either an ordinal comparison or a set comparison.
   * Set comparisons are R_SUBSET, R_SUBSETEQ, R_SUPERSET, R_SUPSERSETEQ.
   * All others are ordinal comparisons.
   */

  /* tp_value_compare_with_error () does coercion */
  switch (rel_operator)
    {
    case R_SUBSET:
    case R_SUBSETEQ:
    case R_SUPERSET:
    case R_SUPERSETEQ:
      /* do set comparison */
      result = tp_set_compare (dbval1, dbval2, 1, 0);
      break;

    default:
      {
	/* R_EQ_TORDER compares in total order; the others compare ordinally, and NULL's still yield UNKNOWN */
	const int total_order = rel_operator == R_EQ_TORDER;
	if (compare == NULL)
	  {
	    compare = et_comp != NULL ? eval_resolved_compare (et_comp) : &eval_Compare_values;
	  }
	if (compare->method != DOMAIN_COMPARE_VALUES)
	  {
	    /* the comparison the unpack decided */
#if !defined (NDEBUG)
	    eval_assert_resolved_sides (compare, dbval1, dbval2, et_comp, vd);
#endif
	    result = eval_compare_resolved (thread_p, compare, vd, dbval1, dbval2, total_order, &comparable);
	  }
	else
	  {
	    /* a term compares as the unpack decided; VALUES here only answers a NULL */
	    assert (DB_IS_NULL (dbval1) || DB_IS_NULL (dbval2));
	    result = eval_compare_by_values (dbval1, dbval2, total_order, &comparable);
	  }
      }
      break;
    }

  if (!comparable)
    {
      return V_ERROR;
    }

  return eval_rel_result (rel_operator, result, dbval1, dbval2);
}

/*
 * eval_rel_result () - a comparison's result as its relational operator reads it: an unknown result is V_UNKNOWN,
 *			except for R_NULLSAFE_EQ, whose own rule reads the two values
 *   return: DB_LOGICAL (V_TRUE, V_FALSE, V_UNKNOWN or V_ERROR)
 *   result(in): DB_VALUE_COMPARE_RESULT of the comparison
 *   dbval1(in), dbval2(in): the values the comparison was given
 */
STATIC_INLINE DB_LOGICAL
eval_rel_result (REL_OP rel_operator, int result, const DB_VALUE * dbval1, const DB_VALUE * dbval2)
{
  if (result == DB_UNK && rel_operator != R_NULLSAFE_EQ)
    {
      return V_UNKNOWN;
    }

  switch (rel_operator)
    {
    case R_EQ:
      return ((result == DB_EQ) ? V_TRUE : V_FALSE);
    case R_EQ_TORDER:
      return ((result == DB_EQ) ? V_TRUE : V_FALSE);
    case R_LT:
      return ((result == DB_LT) ? V_TRUE : V_FALSE);
    case R_LE:
      return (((result == DB_LT) || (result == DB_EQ)) ? V_TRUE : V_FALSE);
    case R_GT:
      return ((result == DB_GT) ? V_TRUE : V_FALSE);
    case R_GE:
      return (((result == DB_GT) || (result == DB_EQ)) ? V_TRUE : V_FALSE);
    case R_NE:
      return ((result != DB_EQ) ? V_TRUE : V_FALSE);
    case R_SUBSET:
      return ((result == DB_SUBSET) ? V_TRUE : V_FALSE);
    case R_SUBSETEQ:
      return (((result == DB_SUBSET) || (result == DB_EQ)) ? V_TRUE : V_FALSE);
    case R_SUPERSET:
      return ((result == DB_SUPERSET) ? V_TRUE : V_FALSE);
    case R_SUPERSETEQ:
      return (((result == DB_SUPERSET) || (result == DB_EQ)) ? V_TRUE : V_FALSE);
    case R_NULLSAFE_EQ:
      if (result == DB_EQ)
	{
	  return V_TRUE;
	}
      else
	{
	  if (DB_IS_NULL (dbval1))
	    {
	      if (DB_IS_NULL (dbval2))
		{
		  return V_TRUE;
		}
	      else
		{
		  return V_FALSE;
		}
	    }
	  else
	    {
	      return V_FALSE;
	    }
	}
      break;
    default:
      return V_ERROR;
    }
}

/*
 * Comparison term leaves
 *
 * A comparison term's resolved comparison names the functions its row runs for its comparison method, one for each
 * relational operator, when the unpack decides it: a decision of comparison method DIRECT compares
 * its sides by cmpval and reads the result by the operator its function was made for, with no comparison method or
 * operator switch at the row. The row takes the function of its term's operator at the row: qexec_eval_instnum_pred
 * evaluates inst_num () <= n as < first, so the operator is not always the compiled one. Any other decision's row
 * is eval_value_rel_cmp's.
 */

/*
 * eval_operator_function_direct () - a comparison term's row over a resolution of comparison method DIRECT, for one
 *			 relational operator: the sides the resolved comparison names, eval_compare_resolved's NULL
 *			 rule, cmpval under the resolved collation, and the operator's reading of
 *			 the result (eval_rel_result)
 *   return: DB_LOGICAL (V_TRUE, V_FALSE or V_UNKNOWN)
 *   dbval1(in), dbval2(in): the values the term fetched
 */
/* *INDENT-OFF* */
template <REL_OP rel_operator>
static DB_LOGICAL
eval_operator_function_direct (const DOMAIN_COMPARE * compare, const val_descr * vd, DB_VALUE * dbval1,
			       DB_VALUE * dbval2)
{
  const int total_order = rel_operator == R_EQ_TORDER;
  const DB_VALUE *value1 = dbval1;
  const DB_VALUE *value2 = dbval2;
  int result;
  if (DB_IS_NULL (value1))
    {
      result = DB_IS_NULL (value2) ? (total_order ? DB_EQ : DB_UNK) : (total_order ? DB_LT : DB_UNK);
    }
  else if (DB_IS_NULL (value2))
    {
      result = total_order ? DB_GT : DB_UNK;
    }
  else
    {
      result = compare->cmp->cmpval ((DB_VALUE *) value1, (DB_VALUE *) value2, compare->coercion, total_order, NULL,
				     compare->collation);
    }
  return eval_rel_result (rel_operator, result, dbval1, dbval2);
}

/* Comparison method DIRECT's operator functions by REL_OP (R_NULLSAFE_EQ is the last): the operators eval_value_rel_cmp
 * reads ordinally; none for a set comparison and the operators no comparison term evaluates here. */
struct EVAL_DIRECT_OPERATOR_FUNCTIONS
{
  DOMAIN_COMPARE_OPERATOR_FUNCTION by_operator[R_NULLSAFE_EQ + 1];
};

static constexpr EVAL_DIRECT_OPERATOR_FUNCTIONS
eval_direct_operator_functions (void)
{
  EVAL_DIRECT_OPERATOR_FUNCTIONS operator_functions = EVAL_DIRECT_OPERATOR_FUNCTIONS ();
  operator_functions.by_operator[R_EQ] = eval_operator_function_direct<R_EQ>;
  operator_functions.by_operator[R_NE] = eval_operator_function_direct<R_NE>;
  operator_functions.by_operator[R_GT] = eval_operator_function_direct<R_GT>;
  operator_functions.by_operator[R_GE] = eval_operator_function_direct<R_GE>;
  operator_functions.by_operator[R_LT] = eval_operator_function_direct<R_LT>;
  operator_functions.by_operator[R_LE] = eval_operator_function_direct<R_LE>;
  operator_functions.by_operator[R_EQ_TORDER] = eval_operator_function_direct<R_EQ_TORDER>;
  operator_functions.by_operator[R_NULLSAFE_EQ] = eval_operator_function_direct<R_NULLSAFE_EQ>;
  return operator_functions;
}

static constexpr EVAL_DIRECT_OPERATOR_FUNCTIONS eval_Direct_operator_functions = eval_direct_operator_functions ();
/* *INDENT-ON* */

/* domain_compare_set_operator_functions () - declared with DOMAIN_COMPARE (domain_rules.h); the unpack calls it where
 * it decides a term's comparison, and the operator functions it names are these */
void
domain_compare_set_operator_functions (DOMAIN_COMPARE * compare)
{
  compare->operator_functions =
    compare->method == DOMAIN_COMPARE_DIRECT ? eval_Direct_operator_functions.by_operator : NULL;
}

#if !defined (NDEBUG)
/*
 * eval_assert_operator_function () - debug cross-check of a term's operator function: eval_value_rel_cmp's evaluation
 *			 of the term, the path the function takes the place of, gives the function's answer
 */
static void
eval_assert_operator_function (THREAD_ENTRY * thread_p, const COMP_EVAL_TERM * et_comp, const val_descr * vd,
			       const DOMAIN_COMPARE * compare, DB_VALUE * dbval1, DB_VALUE * dbval2, DB_LOGICAL leaf)
{
  const DB_LOGICAL result = eval_value_rel_cmp (thread_p, dbval1, dbval2, et_comp->rel_op, et_comp, vd, NULL);
  if (result != leaf)
    {
      eval_report_resolved_compare ("leaf", compare, dbval1, dbval2, et_comp, vd);
      fprintf (stderr, "planned comparison leaf: rel_op=%d leaf=%d eval_value_rel_cmp=%d\n", (int) et_comp->rel_op,
	       (int) leaf, (int) result);
    }
  assert (result == leaf);
}
#endif /* !NDEBUG */

STATIC_INLINE DB_LOGICAL eval_compare_term (THREAD_ENTRY * thread_p, const COMP_EVAL_TERM * et_comp, val_descr * vd,
					    DB_VALUE * dbval1, DB_VALUE * dbval2) __attribute__ ((ALWAYS_INLINE));

/*
 * eval_compare_term () - a comparison term's row on the values it fetched: the operator function its resolved
 *			  comparison in this execution names for the term's operator, or eval_value_rel_cmp on that
 *			  resolution
 *   return: DB_LOGICAL (V_TRUE, V_FALSE, V_UNKNOWN or V_ERROR)
 */
STATIC_INLINE DB_LOGICAL
eval_compare_term (THREAD_ENTRY * thread_p, const COMP_EVAL_TERM * et_comp, val_descr * vd, DB_VALUE * dbval1,
		   DB_VALUE * dbval2)
{
  const DOMAIN_COMPARE *compare = eval_resolved_compare (et_comp);
  const DOMAIN_COMPARE_OPERATOR_FUNCTION leaf =
    compare->operator_functions != NULL ? compare->operator_functions[et_comp->rel_op] : NULL;
  if (leaf == NULL)
    {
      return eval_value_rel_cmp (thread_p, dbval1, dbval2, et_comp->rel_op, et_comp, vd, compare);
    }
  const DB_LOGICAL result = leaf (compare, vd, dbval1, dbval2);
#if !defined (NDEBUG)
  eval_assert_operator_function (thread_p, et_comp, vd, compare, dbval1, dbval2, result);
#endif /* !NDEBUG */
  return result;
}

/*
 * eval_some_eval () -
 *   return: DB_LOGICAL (V_TRUE, V_FALSE, V_UNKNOWN, V_ERROR)
 *   item(in): db_value item
 *   set(in): collection of elements
 *   rel_operator(in): relational comparison operator
 *   elements(in): the element comparisons resolved for this execution
 *   vd(in): value descriptor of the term's execution
 */

static DB_LOGICAL
eval_some_eval (THREAD_ENTRY * thread_p, DB_VALUE * item, DB_SET * set, REL_OP rel_operator,
		const EVAL_ELEMENTS * elements, const val_descr * vd)
{
  int i;
  DB_LOGICAL res, t_res;
  DB_VALUE elem_val;
  COL *col;

  PRIM_SET_NULL (&elem_val);

  res = V_FALSE;

  if (set_get_setobj (set, &col, 0) != NO_ERROR)
    {
      return V_ERROR;
    }
  const int size = set_size (set);
  for (i = 0; i < size; i++)
    {
      DB_VALUE *element = NULL;
      if (col != NULL && setobj_get_element_ptr (col, i, &element) != NO_ERROR)
	{
	  return V_ERROR;
	}
      if (element == NULL || !eval_element_as_held (element))
	{
	  /* set_get_element's copy, which swizzles an OID and makes a value without its data NULL */
	  if (set_get_element (set, i, &elem_val) != NO_ERROR)
	    {
	      return V_ERROR;
	    }
	  element = &elem_val;
	}
      /* 2-7: elements carry their type - an element's comparison is the cell of the elements' one key, or is looked up
       * by its value (the item's row, or the two values' keys) */
      const DOMAIN_COMPARE *compare = DB_IS_NULL (element) ? &eval_Compare_values
	: elements->element != NULL ? elements->element
	: elements->row >= 0 ? eval_element_compare (elements->row, element) : elements->each;
      /* the compiler's claim: the elements' values are of their one key */
      assert (elements->element == NULL || DB_IS_NULL (element)
	      || compare == eval_element_compare (elements->row, element));

      t_res = eval_value_rel_cmp (thread_p, item, element, rel_operator, NULL, vd, compare);
      pr_clear_value (&elem_val);
      if (t_res == V_TRUE)
	{
	  return V_TRUE;
	}
      else if (t_res == V_ERROR)
	{
	  return V_ERROR;
	}
      else if (t_res == V_UNKNOWN)
	{
	  res = V_UNKNOWN;	/* never returns here. we should proceed */
	}
    }

  return res;
}

/*
 * eval_all_eval () -
 *   return: DB_LOGICAL (V_TRUE, V_FALSE, V_UNKNOWN, V_ERROR)
 *   item(in): db_value item
 *   set(in): collection of elements
 *   rel_operator(in): relational comparison operator
 *   elements(in): the element comparisons resolved for this execution
 *   vd(in): value descriptor of the term's execution
 *
 * Note: This routine tries to determine whether a specific relation
 *              as determined by the relational operator rel_operator holds between
 *              the given bound item value and all the members of the
 *              given set of elements. The set can be a basic set, multi_set
 *              or sequence. It returns V_TRUE, V_FALSE, V_UNKNOWN using the
 *              following reasoning:
 *
 *              V_TRUE:     - if all the values in the set are determined
 *                            to hold the relationship, or
 *                          - the set is empty
 *              V_FALSE:    - if there exists a value in the set which is
 *                            determined not hold the relationship.
 *              V_UNKNOWN:  - set is homogeneous and set element type is not
 *                            comparable with the item type
 *                          - set has no value determined to fail to hold the
 *                            rel. and at least one value which can not be
 *                            determined to hold the relationship.
 *              V_ERROR:    - an error occurred.
 *
 */
static DB_LOGICAL
eval_all_eval (THREAD_ENTRY * thread_p, DB_VALUE * item, DB_SET * set, REL_OP rel_operator,
	       const EVAL_ELEMENTS * elements, const val_descr * vd)
{
  DB_LOGICAL some_res;

  /*
   * use the some quantifier first on a negated relational operator
   * then find the result boolean value for the all quantifier
   */
  switch (rel_operator)
    {
    case R_LT:
      rel_operator = R_GE;
      break;

    case R_LE:
      rel_operator = R_GT;
      break;

    case R_GT:
      rel_operator = R_LE;
      break;

    case R_GE:
      rel_operator = R_LT;
      break;

    case R_EQ:
    case R_EQ_TORDER:
      rel_operator = R_NE;
      break;

    case R_NE:
      rel_operator = R_EQ;
      break;

    default:
      return V_ERROR;
    }

  some_res = eval_some_eval (thread_p, item, set, rel_operator, elements, vd);
  /* negate the some result */
  return eval_negative (some_res);
}

/*
 * eval_item_card_set () -
 *   return: int (cardinality)
 *           >= 0 : normal cardinality
 *           ER_FAILED : ERROR
 *           UNKNOWN_CARD : unknown cardinality value
 *   item(in): db_value item
 *   set(in): collection of elements
 *   rel_operator(in): relational comparison operator
 *
 * Note: This routine returns the number of set elements (cardinality)
 *              which are determined to hold the given relationship with the
 *              specified item value. If the relationship is the equality
 *              relationship, the returned value means the cardinality of the
 *              given element in the set and must always be less than equal
 *              to 1 for the case of basic sets.
 */
static int
eval_item_card_set (THREAD_ENTRY * thread_p, DB_VALUE * item, DB_SET * set, REL_OP rel_operator)
{
  int num, i;
  DB_LOGICAL res;
  DB_VALUE elem_val;

  PRIM_SET_NULL (&elem_val);

  num = 0;

  for (i = 0; i < set_size (set); i++)
    {
      if (set_get_element (set, i, &elem_val) != NO_ERROR)
	{
	  return ER_FAILED;
	}
      if (db_value_is_null (&elem_val))
	{
	  pr_clear_value (&elem_val);
	  return UNKNOWN_CARD;
	}

      res = eval_value_rel_cmp (thread_p, item, &elem_val, rel_operator, NULL, NULL, &eval_Compare_elements);
      pr_clear_value (&elem_val);

      if (res == V_ERROR)
	{
	  return ER_FAILED;
	}

      if (res == V_TRUE)
	{
	  num++;
	}
    }

  return num;
}

/*
 * List File Related Evaluation
 */

/*
 * eval_some_list_eval () -
 *   return: DB_LOGICAL (V_TRUE, V_FALSE, V_UNKNOWN, V_ERROR)
 *   item(in): db_value item
 *   list_id(in): list file identifier
 *   rel_operator(in): relational comparison operator
 *   compare(in): the comparison of the item with the list's column resolved for this execution
 *   vd(in): value descriptor of the term's execution
 *
 * Note: This routine tries to determine whether a specific relation
 *              as determined by the relational operator rel_operator holds between
 *              the given bound item value and at least one member of the
 *              given list of elements. It returns V_TRUE, V_FALSE,
 *              V_UNKNOWN, V_ERROR using the following reasoning:
 *
 *              V_TRUE:     - there exists a value in the list that is
 *                            determined to hold the relationship.
 *              V_FALSE:    - all the values in the list are determined not
 *                            to hold the relationship, or
 *                          - the list is empty
 *              V_UNKNOWN:  - list has no value determined to hold the rel.
 *                            and at least one value which can not be
 *                            determined to fail to hold the relationship.
 *              V_ERROR:    - an error occurred.
 *
 *  Note: The IN relationship can be stated as item has the equality rel. with
 *        one of the list elements.
 */
static DB_LOGICAL
eval_some_list_eval (THREAD_ENTRY * thread_p, DB_VALUE * item, QFILE_LIST_ID * list_id, REL_OP rel_operator,
		     const DOMAIN_COMPARE * compare, const val_descr * vd)
{
  DB_LOGICAL res, t_res;
  QFILE_LIST_SCAN_ID s_id;
  QFILE_TUPLE_RECORD tplrec = QFILE_TUPLE_RECORD_INITIALIZER;
  DB_VALUE list_val;
  SCAN_CODE qp_scan;
  const PR_TYPE *pr_type;
  bool is_null;

  /* assert */
  if (list_id->type_list.domp == NULL)
    {
      return V_ERROR;
    }

  PRIM_SET_NULL (&list_val);

  if (list_id->tuple_cnt == 0)
    {
      return V_FALSE;		/* empty set */
    }

  if (qfile_open_list_scan (list_id, &s_id) != NO_ERROR)
    {
      return V_ERROR;
    }

  pr_type = list_id->type_list.domp[0]->type;
  if (pr_type == NULL)
    {
      qfile_close_scan (thread_p, &s_id);
      return V_ERROR;
    }

  res = V_FALSE;
  while ((qp_scan = qfile_scan_list_next (thread_p, &s_id, &tplrec, PEEK)) == S_SUCCESS)
    {
      if (qfile_slot_read_column_value (&tplrec, 0, list_id->type_list.domp[0], &list_val, true, &is_null) != NO_ERROR)
	{
	  qfile_close_scan (thread_p, &s_id);
	  return V_ERROR;
	}
      if (is_null)
	{
	  res = V_UNKNOWN;
	}
      else
	{

	  t_res = eval_value_rel_cmp (thread_p, item, &list_val, rel_operator, NULL, vd, compare);
	  if (t_res == V_TRUE || t_res == V_ERROR)
	    {
	      pr_clear_value (&list_val);
	      qfile_close_scan (thread_p, &s_id);
	      return t_res;
	    }
	  else if (t_res == V_UNKNOWN)
	    {
	      res = V_UNKNOWN;
	    }
	  pr_clear_value (&list_val);
	}
    }

  qfile_close_scan (thread_p, &s_id);

  return (qp_scan == S_END) ? res : V_ERROR;
}

/*
 * eval_all_list_eval () -
 *   return: DB_LOGICAL (V_TRUE, V_FALSE, V_UNKNOWN, V_ERROR)
 *   item(in): db_value
 *   list_id(in): list file identifier
 *   rel_operator(in): relational comparison operator
 *   compare(in): the comparison of the item with the list's column resolved for this execution
 *   vd(in): value descriptor of the term's execution
 *
 * Note: This routine tries to determine whether a specific relation
 *              as determined by the relational operator rel_operator holds between
 *              the given db_value and all the members of the
 *              given list of elements. It returns V_TRUE, V_FALSE, V_UNKNOWN
 *              or V_ERROR using following reasoning:
 *
 *              V_TRUE:     - if all the values in the list are determined
 *                            to hold the relationship, or
 *                          - the list is empty
 *              V_FALSE:    - if there exists a value in the list which is
 *                            determined not hold the relationship.
 *              V_UNKNOWN:  - list has no value determined to fail to hold the
 *                            rel. and at least one value which can not be
 *                            determined to hold the relationship.
 *              V_ERROR:    - an error occurred.
 *
 */
static DB_LOGICAL
eval_all_list_eval (THREAD_ENTRY * thread_p, DB_VALUE * item, QFILE_LIST_ID * list_id, REL_OP rel_operator,
		    const DOMAIN_COMPARE * compare, const val_descr * vd)
{
  DB_LOGICAL some_res;

  /* first use some quantifier on a negated relational operator */
  switch (rel_operator)
    {
    case R_LT:
      rel_operator = R_GE;
      break;
    case R_LE:
      rel_operator = R_GT;
      break;
    case R_GT:
      rel_operator = R_LE;
      break;
    case R_GE:
      rel_operator = R_LT;
      break;
    case R_EQ:
    case R_EQ_TORDER:
      rel_operator = R_NE;
      break;
    case R_NE:
      rel_operator = R_EQ;
      break;
    default:
      return V_ERROR;
    }

  some_res = eval_some_list_eval (thread_p, item, list_id, rel_operator, compare, vd);
  /* negate the result */
  return eval_negative (some_res);
}

/*
 * eval_item_card_sort_list () -
 *   return: int (cardinality, UNKNOWN_CARD, ER_FAILED for error cases)
 *   item(in): db_value item
 *   list_id(in): list file identifier
 *
 * Note: This routine returns the number of set elements (cardinality)
 *              which are determined to hold the equality relationship with
 *              specified item value. The list file values must have already
 *              been sorted.
 */
static int
eval_item_card_sort_list (THREAD_ENTRY * thread_p, DB_VALUE * item, QFILE_LIST_ID * list_id)
{
  QFILE_LIST_SCAN_ID s_id;
  QFILE_TUPLE_RECORD tplrec = QFILE_TUPLE_RECORD_INITIALIZER;
  DB_VALUE list_val;
  SCAN_CODE qp_scan;
  const PR_TYPE *pr_type;
  DB_LOGICAL rc;
  int card;
  bool is_null;

  /* assert */
  if (list_id->type_list.domp == NULL)
    {
      return ER_FAILED;
    }

  PRIM_SET_NULL (&list_val);
  card = 0;

  if (qfile_open_list_scan (list_id, &s_id) != NO_ERROR)
    {
      return ER_FAILED;
    }

  pr_type = list_id->type_list.domp[0]->type;
  if (pr_type == NULL)
    {
      qfile_close_scan (thread_p, &s_id);
      return ER_FAILED;
    }

  while ((qp_scan = qfile_scan_list_next (thread_p, &s_id, &tplrec, PEEK)) == S_SUCCESS)
    {
      if (qfile_slot_read_column_value (&tplrec, 0, list_id->type_list.domp[0], &list_val, true, &is_null) != NO_ERROR)
	{
	  qfile_close_scan (thread_p, &s_id);
	  return ER_FAILED;
	}
      if (is_null)
	{
	  qfile_close_scan (thread_p, &s_id);
	  return UNKNOWN_CARD;
	}

      rc = eval_value_rel_cmp (thread_p, item, &list_val, R_LT, NULL, NULL, &eval_Compare_elements);
      if (rc == V_ERROR)
	{
	  pr_clear_value (&list_val);
	  qfile_close_scan (thread_p, &s_id);
	  return ER_FAILED;
	}
      else if (rc == V_TRUE)
	{
	  pr_clear_value (&list_val);
	  continue;
	}

      rc = eval_value_rel_cmp (thread_p, item, &list_val, R_EQ, NULL, NULL, &eval_Compare_elements);
      pr_clear_value (&list_val);

      if (rc == V_ERROR)
	{
	  qfile_close_scan (thread_p, &s_id);
	  return ER_FAILED;
	}
      else if (rc == V_TRUE)
	{
	  card++;
	}
      else
	{
	  break;
	}
    }

  qfile_close_scan (thread_p, &s_id);

  return (qp_scan == S_END) ? card : ER_FAILED;
}

/*
 * eval_sub_multi_set_to_sort_list () -
 *   return: DB_LOGICAL (V_TRUE, V_FALSE, V_UNKNOWN or V_ERROR)
 *   set1(in): DB_SET representation
 * 	 list_id(in): Sorted LIST FILE identifier
 *
 * Note: Find if given multi_set is a subset of the given list file.
 *              The list file must be of one column and treated like a
 *              multi_set. The routine uses the same semantics of finding
 *              subset relationship between two multi_sets.
 *
 * Note: in a sorted list file of one column , ALL the NULL values, tuples
 *       appear at the beginning of the list file.
 */
static DB_LOGICAL
eval_sub_multi_set_to_sort_list (THREAD_ENTRY * thread_p, DB_SET * set1, QFILE_LIST_ID * list_id)
{
  int i, k, card, card1, card2;
  DB_LOGICAL res;
  DB_LOGICAL rc;
  DB_VALUE elem_val, elem_val2;
  int found;

  PRIM_SET_NULL (&elem_val);
  PRIM_SET_NULL (&elem_val2);

  card = set_size (set1);
  if (card == 0)
    {
      return V_TRUE;		/* empty set */
    }

  res = V_TRUE;
  for (i = 0; i < card; i++)
    {
      if (set_get_element (set1, i, &elem_val) != NO_ERROR)
	{
	  return V_ERROR;
	}
      if (db_value_is_null (&elem_val))
	{
	  return V_UNKNOWN;
	}

      /* search for the value to see if value has already been considered */
      found = false;
      for (k = 0; !found && k < i; k++)
	{
	  if (set_get_element (set1, k, &elem_val2) != NO_ERROR)
	    {
	      pr_clear_value (&elem_val);
	      return V_ERROR;
	    }
	  if (db_value_is_null (&elem_val2))
	    {
	      pr_clear_value (&elem_val2);
	      continue;
	    }

	  rc = eval_value_rel_cmp (thread_p, &elem_val, &elem_val2, R_EQ, NULL, NULL, &eval_Compare_elements);
	  if (rc == V_ERROR)
	    {
	      pr_clear_value (&elem_val);
	      pr_clear_value (&elem_val2);
	      return V_ERROR;
	    }
	  else if (rc == V_TRUE)
	    {
	      found = true;
	    }
	  pr_clear_value (&elem_val2);
	}

      if (found)
	{
	  pr_clear_value (&elem_val);
	  continue;
	}

      card1 = eval_item_card_set (thread_p, &elem_val, set1, R_EQ);
      if (card1 == ER_FAILED)
	{
	  pr_clear_value (&elem_val);
	  return V_ERROR;
	}
      else if (card1 == UNKNOWN_CARD)
	{
	  pr_clear_value (&elem_val);
	  return V_UNKNOWN;
	}

      card2 = eval_item_card_sort_list (thread_p, &elem_val, list_id);
      if (card2 == ER_FAILED)
	{
	  pr_clear_value (&elem_val);
	  return V_ERROR;
	}
      else if (card2 == UNKNOWN_CARD)
	{
	  pr_clear_value (&elem_val);
	  return V_UNKNOWN;
	}

      if (card1 > card2)
	{
	  pr_clear_value (&elem_val);
	  return V_FALSE;
	}
    }

  pr_clear_value (&elem_val);
  return res;
}

/*
 * eval_sub_sort_list_to_multi_set () -
 *   return: DB_LOGICAL (V_TRUE, V_FALSE, V_UNKNOWN or V_ERROR)
 * 	 list_id(in): Sorted LIST FILE identifier
 * 	 set(in): DB_SETrepresentation
 *
 * Note: Find if the given list file is a subset of the given multi_set
 *              The list file must be of one column and treated like a
 *              multi_set. The routine uses the same semantics of finding
 *              subset relationship between two multi_sets.
 *
 * Note: in a sorted list file of one column , ALL the NULL values, tuples
 *       appear at the beginning of the list file.
 */
static DB_LOGICAL
eval_sub_sort_list_to_multi_set (THREAD_ENTRY * thread_p, QFILE_LIST_ID * list_id, DB_SET * set)
{
  int card1, card2;
  DB_LOGICAL res, rc;
  DB_VALUE list_val, list_val2;
  QFILE_LIST_SCAN_ID s_id;
  QFILE_TUPLE_RECORD tplrec, p_tplrec;
  SCAN_CODE qp_scan;
  bool list_on;
  int tpl_len;
  bool is_null;

  /* assert */
  if (list_id->type_list.domp == NULL)
    {
      return V_ERROR;
    }

  PRIM_SET_NULL (&list_val);
  PRIM_SET_NULL (&list_val2);

  if (list_id->tuple_cnt == 0)
    {
      return V_TRUE;		/* empty set */
    }

  if (qfile_open_list_scan (list_id, &s_id) != NO_ERROR)
    {
      return V_ERROR;
    }

  res = V_TRUE;

  tplrec = QFILE_TUPLE_RECORD_INITIALIZER;
  p_tplrec.size = DB_PAGESIZE;
  p_tplrec.tpl = (QFILE_TUPLE) db_private_alloc (thread_p, DB_PAGESIZE);
  if (p_tplrec.tpl == NULL)
    {
      qfile_close_scan (thread_p, &s_id);
      return V_ERROR;
    }

  list_on = false;
  card1 = 0;
  while ((qp_scan = qfile_scan_list_next (thread_p, &s_id, &tplrec, PEEK)) == S_SUCCESS)
    {
      pr_clear_value (&list_val);

      if (qfile_slot_read_column_value (&tplrec, 0, list_id->type_list.domp[0], &list_val, true, &is_null) != NO_ERROR)
	{
	  res = V_ERROR;
	  goto end;
	}
      if (is_null)
	{
	  res = V_UNKNOWN;
	  goto end;
	}

      if (list_on == true)
	{
	  /* private copy of the previous tuple: bind + reset the slot before reading it */
	  qfile_slot_set_tuple_ptr_and_layout (&p_tplrec, p_tplrec.tpl, p_tplrec.size, tplrec.type_list);
	  if (qfile_slot_read_column_value (&p_tplrec, 0, list_id->type_list.domp[0], &list_val2, true, &is_null) !=
	      NO_ERROR || is_null)
	    {
	      res = V_ERROR;
	      goto end;
	    }

	  rc = eval_value_rel_cmp (thread_p, &list_val, &list_val2, R_EQ, NULL, NULL, &eval_Compare_elements);
	  if (rc == V_ERROR)
	    {
	      res = V_ERROR;
	      goto end;
	    }
	  else if (rc != V_TRUE)
	    {
	      card2 = eval_item_card_set (thread_p, &list_val2, set, R_EQ);
	      if (card2 == ER_FAILED)
		{
		  res = V_ERROR;
		  goto end;
		}
	      else if (card2 == UNKNOWN_CARD)
		{
		  res = V_UNKNOWN;
		  goto end;
		}

	      if (card1 > card2)
		{
		  res = V_FALSE;
		  goto end;
		}
	      card1 = 0;
	    }
	  pr_clear_value (&list_val2);
	}

      tpl_len = QFILE_GET_TUPLE_LENGTH (tplrec.tpl);
      if (p_tplrec.size < tpl_len)
	{
	  p_tplrec.size = tpl_len;
	  p_tplrec.tpl = (QFILE_TUPLE) db_private_realloc (thread_p, p_tplrec.tpl, tpl_len);
	  if (p_tplrec.tpl == NULL)
	    {
	      res = V_ERROR;
	      goto end;
	    }
	}
      memcpy (p_tplrec.tpl, tplrec.tpl, tpl_len);
      list_on = true;
      card1++;
    }

  if (qp_scan != S_END)
    {
      res = V_ERROR;
      goto end;
    }

  if (list_on == true)
    {
      /* private copy of the last tuple (no unbound value): bind + reset the slot before reading it */
      qfile_slot_set_tuple_ptr_and_layout (&p_tplrec, p_tplrec.tpl, p_tplrec.size, &s_id.list_id.type_list);
      if (qfile_slot_read_column_value (&p_tplrec, 0, list_id->type_list.domp[0], &list_val2, true, &is_null) !=
	  NO_ERROR || is_null)
	{
	  res = V_ERROR;
	  goto end;
	}

      card2 = eval_item_card_set (thread_p, &list_val2, set, R_EQ);
      if (card2 == ER_FAILED)
	{
	  res = V_ERROR;
	  goto end;
	}
      else if (card2 == UNKNOWN_CARD)
	{
	  res = V_UNKNOWN;
	  goto end;
	}
      else if (card1 > card2)
	{
	  res = V_FALSE;
	  goto end;
	}
    }

end:
  pr_clear_value (&list_val);
  pr_clear_value (&list_val2);
  qfile_close_scan (thread_p, &s_id);
  if (p_tplrec.tpl != NULL)
    {
      db_private_free_and_init (thread_p, p_tplrec.tpl);
    }
  return res;
}

/*
 * eval_sub_sort_list_to_sort_list () -
 *   return: DB_LOGICAL (V_TRUE, V_FALSE, V_UNKNOWN or V_ERROR)
 * 	 list_id1(in): First Sorted LIST FILE identifier
 * 	 list_id2(in): Second Sorted LIST FILE identifier
 *
 * Note: Find if the first list file is a subset of the second list
 *              file. The list files must be of one column and treated like
 *              a multi_set. The routine uses the same semantics of finding
 *              subset relationship between two multi_sets.
 *
 * Note: in a sorted list file of one column , ALL the NULL values, tuples
 *       appear at the beginning of the list file.
 */
static DB_LOGICAL
eval_sub_sort_list_to_sort_list (THREAD_ENTRY * thread_p, QFILE_LIST_ID * list_id1, QFILE_LIST_ID * list_id2)
{
  int card1, card2;
  DB_LOGICAL res, rc;
  DB_VALUE list_val, list_val2;
  QFILE_LIST_SCAN_ID s_id;
  QFILE_TUPLE_RECORD tplrec, p_tplrec;
  SCAN_CODE qp_scan;
  bool list_on;
  int tpl_len;
  bool is_null;

  /* assert */
  if (list_id1->type_list.domp == NULL)
    {
      return V_ERROR;
    }

  PRIM_SET_NULL (&list_val);
  PRIM_SET_NULL (&list_val2);

  if (list_id1->tuple_cnt == 0)
    {
      return V_TRUE;		/* empty set */
    }

  if (qfile_open_list_scan (list_id1, &s_id) != NO_ERROR)
    {
      return V_ERROR;
    }

  res = V_TRUE;

  tplrec = QFILE_TUPLE_RECORD_INITIALIZER;
  p_tplrec.size = DB_PAGESIZE;
  p_tplrec.tpl = (QFILE_TUPLE) db_private_alloc (thread_p, DB_PAGESIZE);
  if (p_tplrec.tpl == NULL)
    {
      qfile_close_scan (thread_p, &s_id);
      return V_ERROR;
    }

  list_on = false;
  card1 = 0;
  while ((qp_scan = qfile_scan_list_next (thread_p, &s_id, &tplrec, PEEK)) == S_SUCCESS)
    {
      pr_clear_value (&list_val);

      if (qfile_slot_read_column_value (&tplrec, 0, list_id1->type_list.domp[0], &list_val, true, &is_null) != NO_ERROR)
	{
	  res = V_ERROR;
	  goto end;
	}
      if (is_null)
	{
	  res = V_UNKNOWN;
	  goto end;
	}

      if (list_on == true)
	{
	  /* private copy of the previous tuple: bind + reset the slot before reading it */
	  qfile_slot_set_tuple_ptr_and_layout (&p_tplrec, p_tplrec.tpl, p_tplrec.size, tplrec.type_list);
	  if (qfile_slot_read_column_value (&p_tplrec, 0, list_id1->type_list.domp[0], &list_val2, true, &is_null) !=
	      NO_ERROR || is_null)
	    {
	      res = V_ERROR;
	      goto end;
	    }

	  rc = eval_value_rel_cmp (thread_p, &list_val, &list_val2, R_EQ, NULL, NULL, &eval_Compare_elements);

	  if (rc == V_ERROR)
	    {
	      res = V_ERROR;
	      goto end;
	    }
	  else if (rc != V_TRUE)
	    {
	      card2 = eval_item_card_sort_list (thread_p, &list_val2, list_id2);
	      if (card2 == ER_FAILED)
		{
		  res = V_ERROR;
		  goto end;
		}
	      else if (card2 == UNKNOWN_CARD)
		{
		  res = V_UNKNOWN;
		  goto end;
		}

	      if (card1 > card2)
		{
		  res = V_FALSE;
		  goto end;
		}
	      card1 = 0;
	    }
	  pr_clear_value (&list_val2);
	}

      tpl_len = QFILE_GET_TUPLE_LENGTH (tplrec.tpl);
      if (p_tplrec.size < tpl_len)
	{
	  p_tplrec.size = tpl_len;
	  p_tplrec.tpl = (QFILE_TUPLE) db_private_realloc (thread_p, p_tplrec.tpl, tpl_len);
	  if (p_tplrec.tpl == NULL)
	    {
	      res = V_ERROR;
	      goto end;
	    }
	}
      memcpy (p_tplrec.tpl, tplrec.tpl, tpl_len);
      list_on = true;
      card1++;
    }

  if (qp_scan != S_END)
    {
      res = V_ERROR;
      goto end;
    }

  if (list_on == true)
    {
      /* private copy of the last tuple (no unbound value): bind + reset the slot before reading it */
      qfile_slot_set_tuple_ptr_and_layout (&p_tplrec, p_tplrec.tpl, p_tplrec.size, &s_id.list_id.type_list);
      if (qfile_slot_read_column_value (&p_tplrec, 0, list_id1->type_list.domp[0], &list_val2, true, &is_null) !=
	  NO_ERROR || is_null)
	{
	  res = V_ERROR;
	  goto end;
	}

      card2 = eval_item_card_sort_list (thread_p, &list_val2, list_id2);
      if (card2 == ER_FAILED)
	{
	  res = V_ERROR;
	  goto end;
	}
      else if (card2 == UNKNOWN_CARD)
	{
	  res = V_UNKNOWN;
	  goto end;
	}
      else if (card1 > card2)
	{
	  res = V_FALSE;
	  goto end;
	}
    }

end:
  pr_clear_value (&list_val);
  pr_clear_value (&list_val2);
  qfile_close_scan (thread_p, &s_id);
  if (p_tplrec.tpl != NULL)
    {
      db_private_free_and_init (thread_p, p_tplrec.tpl);
    }

  return res;
}

/*
 * eval_eq_multi_set_to_sort_list () -
 *   return: DB_LOGICAL (V_TRUE, V_FALSE, V_UNKNOWN or V_ERROR)
 *   set(in): DB_SET representation
 *   list_id(in): Sorted LIST FILE identifier
 *
 * Note: Find if given multi_set is equal to the given list file.
 *              The routine uses the same semantics of finding equality
 *              relationship between two multi_sets.
 */
static DB_LOGICAL
eval_eq_multi_set_to_sort_list (THREAD_ENTRY * thread_p, DB_SET * set, QFILE_LIST_ID * list_id)
{
  DB_LOGICAL res1, res2;

  res1 = eval_sub_multi_set_to_sort_list (thread_p, set, list_id);
  res2 = eval_sub_sort_list_to_multi_set (thread_p, list_id, set);

  return eval_logical_result (res1, res2);
}

/*
 * eval_ne_multi_set_to_sort_list () -
 *   return: DB_LOGICAL (V_TRUE, V_FALSE, V_UNKNOWN or V_ERROR)
 *   set(in): DB_SET representation
 *   list_id(in): Sorted LIST FILE identifier
 *
 * Note: Find if given multi_set is not equal to the given list file.
 */
static DB_LOGICAL
eval_ne_multi_set_to_sort_list (THREAD_ENTRY * thread_p, DB_SET * set, QFILE_LIST_ID * list_id)
{
  DB_LOGICAL res;

  res = eval_eq_multi_set_to_sort_list (thread_p, set, list_id);
  /* negate the result */
  return eval_negative (res);
}

/*
 * eval_le_multi_set_to_sort_list () -
 *   return: DB_LOGICAL (V_TRUE, V_FALSE, V_UNKNOWN or V_ERROR)
 *   set(in): DB_SET representation
 *   list_id(in): Sorted LIST FILE identifier
 *
 * Note: Find if given multi_set is a subset of the given list file.
 */
static DB_LOGICAL
eval_le_multi_set_to_sort_list (THREAD_ENTRY * thread_p, DB_SET * set, QFILE_LIST_ID * list_id)
{
  return eval_sub_multi_set_to_sort_list (thread_p, set, list_id);
}

/*
 * eval_lt_multi_set_to_sort_list () -
 *   return: DB_LOGICAL (V_TRUE, V_FALSE, V_UNKNOWN or V_ERROR)
 *   set(in): DB_SET representation
 *   list_id(in): Sorted LIST FILE identifier
 *
 * Note: Find if given multi_set is a proper subset of the given list file.
 */
static DB_LOGICAL
eval_lt_multi_set_to_sort_list (THREAD_ENTRY * thread_p, DB_SET * set, QFILE_LIST_ID * list_id)
{
  DB_LOGICAL res1, res2;

  res1 = eval_sub_multi_set_to_sort_list (thread_p, set, list_id);
  res2 = eval_ne_multi_set_to_sort_list (thread_p, set, list_id);

  return eval_logical_result (res1, res2);
}

/*
 * eval_le_sort_list_to_multi_set () -
 *   return: DB_LOGICAL (V_TRUE, V_FALSE, V_UNKNOWN or V_ERROR)
 *   list_id(in): Sorted LIST FILE identifier
 *   set(in): Multi_set disk representation
 *
 * Note: Find if given list file is a subset of the multi_set.
 */
static DB_LOGICAL
eval_le_sort_list_to_multi_set (THREAD_ENTRY * thread_p, QFILE_LIST_ID * list_id, DB_SET * set)
{
  return eval_sub_sort_list_to_multi_set (thread_p, list_id, set);
}

/*
 * eval_lt_sort_list_to_multi_set () -
 *   return: DB_LOGICAL (V_TRUE, V_FALSE, V_UNKNOWN or V_ERROR)
 *   list_id(in): Sorted LIST FILE identifier
 *   set(in): DB_SET representation
 *
 * Note: Find if given list file is a proper subset of the multi_set.
 */
static DB_LOGICAL
eval_lt_sort_list_to_multi_set (THREAD_ENTRY * thread_p, QFILE_LIST_ID * list_id, DB_SET * set)
{
  DB_LOGICAL res1, res2;

  res1 = eval_sub_sort_list_to_multi_set (thread_p, list_id, set);
  res2 = eval_ne_multi_set_to_sort_list (thread_p, set, list_id);

  return eval_logical_result (res1, res2);
}

/*
 * eval_eq_sort_list_to_sort_list () -
 *   return: DB_LOGICAL (V_TRUE, V_FALSE, V_UNKNOWN or V_ERROR)
 *   list_id1(in): First Sorted LIST FILE identifier
 *   list_id2(in): Second Sorted LIST FILE identifier
 *
 * Note: Find if the first list file is equal to the second list file.
 *              The list files must be of one column and treated like
 *              multi_sets. The routine uses the same semantics of finding
 *              equality relationship between two multi_sets.
 */
static DB_LOGICAL
eval_eq_sort_list_to_sort_list (THREAD_ENTRY * thread_p, QFILE_LIST_ID * list_id1, QFILE_LIST_ID * list_id2)
{
  DB_LOGICAL res1, res2;

  res1 = eval_sub_sort_list_to_sort_list (thread_p, list_id1, list_id2);
  res2 = eval_sub_sort_list_to_sort_list (thread_p, list_id2, list_id1);

  return eval_logical_result (res1, res2);
}

/*
 * eval_ne_sort_list_to_sort_list () -
 *   return: DB_LOGICAL (V_TRUE, V_FALSE, V_UNKNOWN or V_ERROR)
 *   list_id1(in): First Sorted LIST FILE identifier
 *   list_id2(in): Second Sorted LIST FILE identifier
 *
 * Note: Find if the first list file is not equal to the second one.
 */
static DB_LOGICAL
eval_ne_sort_list_to_sort_list (THREAD_ENTRY * thread_p, QFILE_LIST_ID * list_id1, QFILE_LIST_ID * list_id2)
{
  DB_LOGICAL res;

  res = eval_eq_sort_list_to_sort_list (thread_p, list_id1, list_id2);
  /* negate the result */
  return eval_negative (res);
}

/*
 * eval_le_sort_list_to_sort_list () -
 *   return: DB_LOGICAL (V_TRUE, V_FALSE, V_UNKNOWN or V_ERROR)
 *   list_id1(in): First Sorted LIST FILE identifier
 *   list_id2(in): Second Sorted LIST FILE identifier
 *
 * Note: Find if the first list file is a subset if the second one.
 */
static DB_LOGICAL
eval_le_sort_list_to_sort_list (THREAD_ENTRY * thread_p, QFILE_LIST_ID * list_id1, QFILE_LIST_ID * list_id2)
{
  return eval_sub_sort_list_to_sort_list (thread_p, list_id1, list_id2);
}

/*
 * eval_lt_sort_list_to_sort_list () -
 *   return: DB_LOGICAL (V_TRUE, V_FALSE, V_UNKNOWN or V_ERROR)
 *   list_id1(in): First Sorted LIST FILE identifier
 *   list_id2(in): Second Sorted LIST FILE identifier
 *
 * Note: Find if the first list file is a proper subset if the second
 *       list file.
 */
static DB_LOGICAL
eval_lt_sort_list_to_sort_list (THREAD_ENTRY * thread_p, QFILE_LIST_ID * list_id1, QFILE_LIST_ID * list_id2)
{
  DB_LOGICAL res1, res2;

  res1 = eval_sub_sort_list_to_sort_list (thread_p, list_id1, list_id2);
  res2 = eval_ne_sort_list_to_sort_list (thread_p, list_id1, list_id2);

  return eval_logical_result (res1, res2);
}

/*
 * eval_multi_set_to_sort_list () -
 *   return: DB_LOGICAL (V_TRUE, V_FALSE, V_UNKNOWN or V_ERROR)
 *   set(in): DB_SET representation
 *   list_id(in): Sorted LIST FILE identifier
 *   rel_operator(in): Relational Operator
 *
 * Note: Find if given multi_set and the list file satisfy the
 *              relationship indicated by the relational operator. The list
 *              file must be of one column, sorted and is treated like a
 *              multi_set.
 */
static DB_LOGICAL
eval_multi_set_to_sort_list (THREAD_ENTRY * thread_p, DB_SET * set, QFILE_LIST_ID * list_id, REL_OP rel_operator)
{
  switch (rel_operator)
    {
    case R_LT:
      return eval_lt_multi_set_to_sort_list (thread_p, set, list_id);
    case R_LE:
      return eval_le_multi_set_to_sort_list (thread_p, set, list_id);
    case R_GT:
      return eval_lt_sort_list_to_multi_set (thread_p, list_id, set);
    case R_GE:
      return eval_le_sort_list_to_multi_set (thread_p, list_id, set);
    case R_EQ:
      return eval_eq_multi_set_to_sort_list (thread_p, set, list_id);
    case R_NE:
      return eval_ne_multi_set_to_sort_list (thread_p, set, list_id);
    default:
      return V_ERROR;
    }
}

/*
 * eval_sort_list_to_multi_set () -
 *   return: DB_LOGICAL (V_TRUE, V_FALSE, V_UNKNOWN or V_ERROR)
 *   list_id(in): Sorted LIST FILE identifier
 *   set(in): DB_SET representation
 *   rel_operator(in): Relational Operator
 *
 * Note: Find if given list file and the multi_set satisfy the
 *              relationship indicated by the relational operator. The list
 *              file must be of one column, sorted and is treated like a
 *              multi_set.
 */
static DB_LOGICAL
eval_sort_list_to_multi_set (THREAD_ENTRY * thread_p, QFILE_LIST_ID * list_id, DB_SET * set, REL_OP rel_operator)
{
  switch (rel_operator)
    {
    case R_LT:
      return eval_lt_sort_list_to_multi_set (thread_p, list_id, set);
    case R_LE:
      return eval_le_sort_list_to_multi_set (thread_p, list_id, set);
    case R_GT:
      return eval_lt_multi_set_to_sort_list (thread_p, set, list_id);
    case R_GE:
      return eval_le_multi_set_to_sort_list (thread_p, set, list_id);
    case R_EQ:
      return eval_eq_multi_set_to_sort_list (thread_p, set, list_id);
    case R_NE:
      return eval_ne_multi_set_to_sort_list (thread_p, set, list_id);
    default:
      return V_ERROR;
    }
}

/*
 * eval_sort_list_to_sort_list () -
 *   return: DB_LOGICAL (V_TRUE, V_FALSE, V_UNKNOWN or V_ERROR)
 *   list_id1(in): First Sorted LIST FILE identifier
 *   list_id2(in): Second Sorted LIST FILE identifier
 *   rel_operator(in): Relational Operator
 *
 * Note: Find if first list file and the second list file satisfy the
 *              relationship indicated by the relational operator. The list
 *              files must be of one column, sorted and are treated like
 *              multi_sets.
 */
static DB_LOGICAL
eval_sort_list_to_sort_list (THREAD_ENTRY * thread_p, QFILE_LIST_ID * list_id1, QFILE_LIST_ID * list_id2,
			     REL_OP rel_operator)
{
  switch (rel_operator)
    {
    case R_LT:
      return eval_lt_sort_list_to_sort_list (thread_p, list_id1, list_id2);
    case R_LE:
      return eval_le_sort_list_to_sort_list (thread_p, list_id1, list_id2);
    case R_GT:
      return eval_lt_sort_list_to_sort_list (thread_p, list_id2, list_id1);
    case R_GE:
      return eval_le_sort_list_to_sort_list (thread_p, list_id2, list_id1);
    case R_EQ:
      return eval_eq_sort_list_to_sort_list (thread_p, list_id1, list_id2);
    case R_NE:
      return eval_ne_sort_list_to_sort_list (thread_p, list_id1, list_id2);
    default:
      return V_ERROR;
    }
}

/*
 * eval_set_list_cmp () -
 *   return: DB_LOGICAL (V_TRUE, V_FALSE, V_UNKNOWN or V_ERROR)
 *   et_comp(in): compound evaluation term
 *   vd(in):
 *   dbval1(in): lhs db_value, if lhs is a set.
 *   dbval2(in): rhs db_value, if rhs is a set.
 *
 * Note: Perform set/set, set/list, and list/list comparisons.
 */
static DB_LOGICAL
eval_set_list_cmp (THREAD_ENTRY * thread_p, const COMP_EVAL_TERM * et_comp, val_descr * vd, DB_VALUE * dbval1,
		   DB_VALUE * dbval2)
{
  QFILE_LIST_ID *t_list_id;
  QFILE_SORTED_LIST_ID *lhs_srlist_id, *rhs_srlist_id;

  if (et_comp->lhs->type == TYPE_LIST_ID)
    {
      /* execute linked query */
      EXECUTE_REGU_VARIABLE_XASL (thread_p, et_comp->lhs, vd);
      if (CHECK_REGU_VARIABLE_XASL_STATUS (et_comp->lhs) != XASL_SUCCESS)
	{
	  return V_ERROR;
	}

      /*
       * lhs value refers to a list file. for efficiency reasons
       * first sort the list file
       */
      lhs_srlist_id = et_comp->lhs->value.srlist_id;
      if (lhs_srlist_id->sorted == false)
	{
	  if (lhs_srlist_id->list_id->tuple_cnt > 1)
	    {
	      t_list_id = qfile_sort_list (thread_p, lhs_srlist_id->list_id, NULL, Q_ALL, true);
	      if (t_list_id == NULL)
		{
		  return V_ERROR;
		}
	    }
	  lhs_srlist_id->sorted = true;
	}

      /* rhs value can only be either a set or a list file */
      if (et_comp->rhs->type == TYPE_LIST_ID)
	{
	  /* execute linked query */
	  EXECUTE_REGU_VARIABLE_XASL (thread_p, et_comp->rhs, vd);
	  if (CHECK_REGU_VARIABLE_XASL_STATUS (et_comp->rhs) != XASL_SUCCESS)
	    {
	      return V_ERROR;
	    }

	  /*
	   * rhs value refers to a list file. for efficiency reasons
	   * first sort the list file
	   */
	  rhs_srlist_id = et_comp->rhs->value.srlist_id;
	  if (rhs_srlist_id->sorted == false)
	    {
	      if (rhs_srlist_id->list_id->tuple_cnt > 1)
		{
		  t_list_id = qfile_sort_list (thread_p, rhs_srlist_id->list_id, NULL, Q_ALL, true);
		  if (t_list_id == NULL)
		    {
		      return V_ERROR;
		    }
		}
	      rhs_srlist_id->sorted = true;
	    }

	  /* compare two list files */
	  return eval_sort_list_to_sort_list (thread_p, lhs_srlist_id->list_id, rhs_srlist_id->list_id,
					      et_comp->rel_op);
	}
      else
	{
	  /* compare list file and set */
	  return eval_sort_list_to_multi_set (thread_p, lhs_srlist_id->list_id, db_get_set (dbval2), et_comp->rel_op);
	}
    }
  else if (et_comp->rhs->type == TYPE_LIST_ID)
    {
      /* execute linked query */
      EXECUTE_REGU_VARIABLE_XASL (thread_p, et_comp->rhs, vd);
      if (CHECK_REGU_VARIABLE_XASL_STATUS (et_comp->rhs) != XASL_SUCCESS)
	{
	  return V_ERROR;
	}

      /*
       * rhs value refers to a list file. for efficiency reasons
       * first sort the list file
       */
      rhs_srlist_id = et_comp->rhs->value.srlist_id;
      if (rhs_srlist_id->sorted == false)
	{
	  if (rhs_srlist_id->list_id->tuple_cnt > 1)
	    {
	      t_list_id = qfile_sort_list (thread_p, rhs_srlist_id->list_id, NULL, Q_ALL, true);
	      if (t_list_id == NULL)
		{
		  return V_ERROR;
		}
	    }
	  rhs_srlist_id->sorted = true;
	}

      /* lhs must be a set value, compare set and list */
      return eval_multi_set_to_sort_list (thread_p, db_get_set (dbval1), rhs_srlist_id->list_id, et_comp->rel_op);
    }

  return V_UNKNOWN;
}

/*
 * Main Predicate Evaluation Routines
 */

/*
 * eval_pred () -
 *   return: DB_LOGICAL (V_TRUE, V_FALSE, V_UNKNOWN or V_ERROR)
 *   pr(in): Predicate Expression Tree
 *   vd(in): Value descriptor for positional values (optional)
 *   obj_oid(in): Object Identifier
 *
 * Note: This is the main predicate expression evalution routine. It
 *              evaluates the given predicate predicate expression on the
 *              specified evaluation item to see if the evaluation item
 *              satisfies the indicate predicate. It uses a 3-valued logic
 *              and returns V_TRUE, V_FALSE or V_UNKNOWN. If an error occurs,
 *              necessary error code is set and V_ERROR is returned.
 */
DB_LOGICAL
eval_pred (THREAD_ENTRY * thread_p, const PRED_EXPR * pr, val_descr * vd, OID * obj_oid)
{
  const COMP_EVAL_TERM *et_comp;
  const ALSM_EVAL_TERM *et_alsm;
  const LIKE_EVAL_TERM *et_like;
  DB_VALUE *peek_val1, *peek_val2, *peek_val3;
  DB_LOGICAL result = V_UNKNOWN;
  int regexp_res;
  const PRED_EXPR *t_pr;
  QFILE_SORTED_LIST_ID *srlist_id;
  static int max_recursion_sql_depth = prm_get_integer_value (PRM_ID_MAX_RECURSION_SQL_DEPTH);

  peek_val1 = NULL;
  peek_val2 = NULL;
  peek_val3 = NULL;

  if (thread_get_recursion_depth (thread_p) > max_recursion_sql_depth)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_MAX_RECURSION_SQL_DEPTH, 1, max_recursion_sql_depth);

      return V_ERROR;
    }

  thread_inc_recursion_depth (thread_p);

  switch (pr->type)
    {
    case T_PRED:
      switch (pr->pe.m_pred.bool_op)
	{
	case B_AND:
	  /* 'pt_to_pred_expr()' will generate right-linear tree */
	  result = V_TRUE;
	  for (t_pr = pr; result == V_TRUE && t_pr->type == T_PRED && t_pr->pe.m_pred.bool_op == B_AND;
	       t_pr = t_pr->pe.m_pred.rhs)
	    {
	      if (result == V_UNKNOWN)
		{
		  result = eval_pred (thread_p, t_pr->pe.m_pred.lhs, vd, obj_oid);
		  result = (result == V_TRUE) ? V_UNKNOWN : result;
		}
	      else
		{
		  result = eval_pred (thread_p, t_pr->pe.m_pred.lhs, vd, obj_oid);
		}

	      if (result == V_FALSE || result == V_ERROR)
		{
		  goto exit;
		}
	    }

	  if (result == V_UNKNOWN)
	    {
	      result = eval_pred (thread_p, t_pr, vd, obj_oid);
	      result = (result == V_TRUE) ? V_UNKNOWN : result;
	    }
	  else
	    {
	      result = eval_pred (thread_p, t_pr, vd, obj_oid);
	    }
	  break;

	case B_OR:
	  /* 'pt_to_pred_expr()' will generate right-linear tree */
	  result = V_FALSE;
	  for (t_pr = pr; result == V_FALSE && t_pr->type == T_PRED && t_pr->pe.m_pred.bool_op == B_OR;
	       t_pr = t_pr->pe.m_pred.rhs)
	    {
	      if (result == V_UNKNOWN)
		{
		  result = eval_pred (thread_p, t_pr->pe.m_pred.lhs, vd, obj_oid);
		  result = (result == V_FALSE) ? V_UNKNOWN : result;
		}
	      else
		{
		  result = eval_pred (thread_p, t_pr->pe.m_pred.lhs, vd, obj_oid);
		}

	      if (result == V_TRUE || result == V_ERROR)
		{
		  goto exit;
		}
	    }

	  if (result == V_UNKNOWN)
	    {
	      result = eval_pred (thread_p, t_pr, vd, obj_oid);
	      result = (result == V_FALSE) ? V_UNKNOWN : result;
	    }
	  else
	    {
	      result = eval_pred (thread_p, t_pr, vd, obj_oid);
	    }
	  break;

	case B_XOR:
	  {
	    DB_LOGICAL result_lhs, result_rhs;

	    result_lhs = eval_pred (thread_p, pr->pe.m_pred.lhs, vd, obj_oid);
	    result_rhs = eval_pred (thread_p, pr->pe.m_pred.rhs, vd, obj_oid);

	    if (result_lhs == V_ERROR || result_rhs == V_ERROR)
	      {
		result = V_ERROR;
	      }
	    else if (result_lhs == V_UNKNOWN || result_rhs == V_UNKNOWN)
	      {
		result = V_UNKNOWN;
	      }
	    else if (result_lhs == result_rhs)
	      {
		result = V_FALSE;
	      }
	    else
	      {
		result = V_TRUE;
	      }
	  }
	  break;

	case B_IS:
	case B_IS_NOT:
	  {
	    DB_LOGICAL result_lhs, result_rhs;

	    result_lhs = eval_pred (thread_p, pr->pe.m_pred.lhs, vd, obj_oid);
	    result_rhs = eval_pred (thread_p, pr->pe.m_pred.rhs, vd, obj_oid);

	    if (result_lhs == V_ERROR || result_rhs == V_ERROR)
	      {
		result = V_ERROR;
	      }
	    else if (result_lhs == result_rhs)
	      {
		result = (pr->pe.m_pred.bool_op == B_IS) ? V_TRUE : V_FALSE;
	      }
	    else
	      {
		result = (pr->pe.m_pred.bool_op == B_IS) ? V_FALSE : V_TRUE;
	      }
	  }
	  break;

	default:
	  result = V_ERROR;
	  break;
	}
      break;

    case T_EVAL_TERM:
      switch (pr->pe.m_eval_term.et_type)
	{
	case T_COMP_EVAL_TERM:
	  /*
	   * compound evaluation terms are used to test relationships
	   * such as equality, greater than etc. between two items
	   * Each datatype defines its own meaning of relationship
	   * indicated by one of the relational operators.
	   */
	  et_comp = &pr->pe.m_eval_term.et.et_comp;

	  /* evaluate NULL predicate, if specified */
	  if (et_comp->rel_op == R_NULL)
	    {
	      result = eval_pred_comp1 (thread_p, pr, vd, obj_oid);
	      if (result == V_ERROR)
		{
		  goto exit;
		}
	      break;
	    }

	  /* evaluate EXISTS predicate, if specified */
	  if (et_comp->rel_op == R_EXISTS)
	    {
	      /* leaf node should refer to either a set or list file */
	      if (et_comp->lhs->type == TYPE_LIST_ID)
		{
		  /* execute linked query */
		  REGU_VARIABLE *regu_var = et_comp->lhs;
		  XASL_NODE *xasl = regu_var->xasl;
		  if (xasl && XASL_IS_FLAGED (xasl, XASL_USES_SQ_CACHE)
		      && !(SQ_CACHE_HT (xasl) && !SQ_CACHE_ENABLED (xasl)))
		    {
		      if (!sq_get (thread_p, SQ_CACHE_KEY_STRUCT (xasl), xasl, regu_var))
			{
			  SQ_KEY *key;
			  /* execute linked query */
			  EXECUTE_REGU_VARIABLE_XASL (thread_p, regu_var, vd);
			  if (CHECK_REGU_VARIABLE_XASL_STATUS (regu_var) != XASL_SUCCESS)
			    {
			      result = V_ERROR;
			      goto exit;
			    }
			  if ((key = sq_make_key (thread_p, xasl)) == NULL)
			    {
			      XASL_CLEAR_FLAG (xasl, XASL_USES_SQ_CACHE);
			      result = V_ERROR;
			      goto exit;
			    }
			  if (sq_put (thread_p, key, xasl, regu_var) == ER_FAILED)
			    {
			      sq_free_key (thread_p, key);
			    }
			}
		      else
			{
			  /* FOUND */
			  xasl->status = XASL_SUCCESS;
			}
		    }
		  else
		    {
		      EXECUTE_REGU_VARIABLE_XASL (thread_p, regu_var, vd);
		      if (CHECK_REGU_VARIABLE_XASL_STATUS (regu_var) != XASL_SUCCESS)
			{
			  result = V_ERROR;
			  goto exit;
			}
		    }

		  srlist_id = et_comp->lhs->value.srlist_id;
		  result = ((srlist_id->list_id->tuple_cnt > 0) ? V_TRUE : V_FALSE);
		}
	      else
		{
		  /* must be a set */
		  if (fetch_peek_dbval (thread_p, et_comp->lhs, vd, NULL, obj_oid, NULL, &peek_val1) != NO_ERROR)
		    {
		      result = V_ERROR;
		      goto exit;
		    }
		  else if (db_value_is_null (peek_val1))
		    {
		      result = V_UNKNOWN;
		      goto exit;
		    }
		  else if (!TP_IS_SET_TYPE (DB_VALUE_DOMAIN_TYPE (peek_val1)))
		    {
		      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_INVALID_DATATYPE, 0);
		      result = V_ERROR;
		      goto exit;
		    }

		  result = ((db_set_size (db_get_set (peek_val1)) > 0) ? V_TRUE : V_FALSE);
		}
	      break;
	    }

	  /*
	   * fetch left hand size and right hand size values, if one of
	   * values are unbound, result = V_UNKNOWN
	   */
	  if (et_comp->lhs->type != TYPE_LIST_ID)
	    {
	      if (fetch_peek_dbval (thread_p, et_comp->lhs, vd, NULL, obj_oid, NULL, &peek_val1) != NO_ERROR)
		{
		  result = V_ERROR;
		  goto exit;
		}
	      else if (db_value_is_null (peek_val1))
		{
		  if (et_comp->rel_op != R_EQ_TORDER && et_comp->rel_op != R_NULLSAFE_EQ)
		    {
		      result = V_UNKNOWN;
		      goto exit;
		    }
		}
	    }

	  if (et_comp->rhs->type != TYPE_LIST_ID)
	    {
	      if (fetch_peek_dbval (thread_p, et_comp->rhs, vd, NULL, obj_oid, NULL, &peek_val2) != NO_ERROR)
		{
		  result = V_ERROR;
		  goto exit;
		}
	      else if (db_value_is_null (peek_val2))
		{
		  if (et_comp->rel_op != R_EQ_TORDER && et_comp->rel_op != R_NULLSAFE_EQ)
		    {
		      result = V_UNKNOWN;
		      goto exit;
		    }
		}
	    }

	  if (et_comp->lhs->type == TYPE_LIST_ID || et_comp->rhs->type == TYPE_LIST_ID)
	    {
	      result = eval_set_list_cmp (thread_p, et_comp, vd, peek_val1, peek_val2);
	    }
	  else
	    {
	      /* general case: compare values as the term's comparison was resolved before any row */
	      result = eval_compare_term (thread_p, et_comp, vd, peek_val1, peek_val2);
	    }
	  break;

	case T_ALSM_EVAL_TERM:
	  {
	    DB_TYPE rhs_type = DB_TYPE_UNKNOWN;
	    bool rhs_is_set = false;

	    et_alsm = &pr->pe.m_eval_term.et.et_alsm;

	    /*
	     * Note: According to ANSI, if the set or list file is empty,
	     * the result of comparison is true/false for ALL/SOME,
	     * regardless of whether lhs value is bound or not.
	     */
	    if (et_alsm->elemset->type != TYPE_LIST_ID)
	      {
		/* fetch rhs value */
		if (fetch_peek_dbval (thread_p, et_alsm->elemset, vd, NULL, obj_oid, NULL, &peek_val2) != NO_ERROR)
		  {
		    result = V_ERROR;
		    goto exit;
		  }
		else if (db_value_is_null (peek_val2))
		  {
		    result = V_UNKNOWN;
		    goto exit;
		  }

		rhs_type = DB_VALUE_TYPE (peek_val2);
		rhs_is_set = TP_IS_SET_TYPE (rhs_type);
		if (rhs_is_set && set_size (db_get_set (peek_val2)) == 0)
		  {
		    /* empty set */
		    result = (et_alsm->eq_flag == F_ALL) ? V_TRUE : V_FALSE;
		    goto exit;
		  }
	      }
	    else
	      {
		/* execute linked query */
		EXECUTE_REGU_VARIABLE_XASL (thread_p, et_alsm->elemset, vd);
		if (CHECK_REGU_VARIABLE_XASL_STATUS (et_alsm->elemset) != XASL_SUCCESS)
		  {
		    result = V_ERROR;
		    goto exit;
		  }
		else
		  {
		    /* check of empty list file */
		    srlist_id = et_alsm->elemset->value.srlist_id;
		    if (srlist_id->list_id->tuple_cnt == 0)
		      {
			result = (et_alsm->eq_flag == F_ALL) ? V_TRUE : V_FALSE;
			goto exit;
		      }
		  }
	      }

	    /* fetch lhs value */
	    if (fetch_peek_dbval (thread_p, et_alsm->elem, vd, NULL, obj_oid, NULL, &peek_val1) != NO_ERROR)
	      {
		result = V_ERROR;
		goto exit;
	      }
	    else if (db_value_is_null (peek_val1))
	      {
		result = V_UNKNOWN;
		goto exit;
	      }

	    EVAL_ELEMENTS elements;
	    eval_resolved_elements (et_alsm, &elements);
	    if (et_alsm->elemset->type == TYPE_LIST_ID)
	      {
		/* rhs value is a list, use list evaluation routines */
		srlist_id = et_alsm->elemset->value.srlist_id;
		if (et_alsm->eq_flag == F_ALL)
		  {
		    result = eval_all_list_eval (thread_p, peek_val1, srlist_id->list_id, et_alsm->rel_op,
						 elements.all, vd);
		  }
		else
		  {
		    result = eval_some_list_eval (thread_p, peek_val1, srlist_id->list_id, et_alsm->rel_op,
						  elements.all, vd);
		  }
	      }
	    else if (rhs_is_set)
	      {
		/* rhs value is a set, use set evaluation routines */
		if (et_alsm->eq_flag == F_ALL)
		  {
		    result =
		      eval_all_eval (thread_p, peek_val1, db_get_set (peek_val2), et_alsm->rel_op, &elements, vd);
		  }
		else
		  {
		    result =
		      eval_some_eval (thread_p, peek_val1, db_get_set (peek_val2), et_alsm->rel_op, &elements, vd);
		  }
	      }
	    else
	      {
		/* other cases, use general evaluation routines */
		result = eval_value_rel_cmp (thread_p, peek_val1, peek_val2, et_alsm->rel_op, NULL, vd, elements.all);
	      }
	  }
	  break;

	case T_LIKE_EVAL_TERM:
	  et_like = &pr->pe.m_eval_term.et.et_like;

	  /* fetch source text expression */
	  if (fetch_peek_dbval (thread_p, et_like->src, vd, NULL, obj_oid, NULL, &peek_val1) != NO_ERROR)
	    {
	      result = V_ERROR;
	      goto exit;
	    }
	  else if (db_value_is_null (peek_val1))
	    {
	      result = V_UNKNOWN;
	      goto exit;
	    }

	  /* fetch pattern regular expression */
	  if (fetch_peek_dbval (thread_p, et_like->pattern, vd, NULL, obj_oid, NULL, &peek_val2) != NO_ERROR)
	    {
	      result = V_ERROR;
	      goto exit;
	    }
	  else if (db_value_is_null (peek_val2))
	    {
	      result = V_UNKNOWN;
	      goto exit;
	    }

	  if (et_like->esc_char)
	    {
	      /* fetch escape regular expression */
	      if (fetch_peek_dbval (thread_p, et_like->esc_char, vd, NULL, obj_oid, NULL, &peek_val3) != NO_ERROR)
		{
		  result = V_ERROR;
		  goto exit;
		}
	    }
	  /* evaluate regular expression match */
	  /* Note: Currently only STRING type is supported */
	  db_string_like (peek_val1, peek_val2, peek_val3, &regexp_res);
	  result = (DB_LOGICAL) regexp_res;
	  break;

	case T_RLIKE_EVAL_TERM:
	  /* evaluate rlike */
	  result = eval_pred_rlike7 (thread_p, pr, vd, obj_oid);
	  break;

	default:
	  result = V_ERROR;
	  break;
	}
      break;

    case T_NOT_TERM:
      result = eval_pred (thread_p, pr->pe.m_not_term, vd, obj_oid);
      /* negate the result */
      result = eval_negative (result);
      break;

    default:
      result = V_ERROR;
    }

exit:

  thread_dec_recursion_depth (thread_p);

  return result;
}

/*
 * eval_pred_comp0 () -
 *   return: DB_LOGICAL (V_TRUE, V_FALSE, V_UNKNOWN or V_ERROR)
 *   pr(in): Predicate Expression Tree
 *   vd(in): Value descriptor for positional values (optional)
 *   obj_oid(in): Object Identifier
 *
 * Note: single node regular comparison predicate
 */
DB_LOGICAL
eval_pred_comp0 (THREAD_ENTRY * thread_p, const PRED_EXPR * pr, val_descr * vd, OID * obj_oid)
{
  const COMP_EVAL_TERM *et_comp;
  DB_VALUE *peek_val1, *peek_val2;

  peek_val1 = NULL;
  peek_val2 = NULL;

  et_comp = &pr->pe.m_eval_term.et.et_comp;

  /*
   * fetch left hand size and right hand size values, if one of
   * values are unbound, return V_UNKNOWN
   */
  if (fetch_peek_dbval (thread_p, et_comp->lhs, vd, NULL, obj_oid, NULL, &peek_val1) != NO_ERROR)
    {
      return V_ERROR;
    }
  else if (db_value_is_null (peek_val1) && et_comp->rel_op != R_NULLSAFE_EQ)
    {
      return V_UNKNOWN;
    }

  if (fetch_peek_dbval (thread_p, et_comp->rhs, vd, NULL, obj_oid, NULL, &peek_val2) != NO_ERROR)
    {
      return V_ERROR;
    }
  else if (db_value_is_null (peek_val2) && et_comp->rel_op != R_NULLSAFE_EQ)
    {
      return V_UNKNOWN;
    }

  /* general case: compare values as the term's comparison was resolved before any row */
  return eval_compare_term (thread_p, et_comp, vd, peek_val1, peek_val2);
}

/*
 * eval_pred_comp1 () -
 *   return: DB_LOGICAL (V_TRUE, V_FALSE, V_UNKNOWN or V_ERROR)
 *   pr(in): Predicate Expression Tree
 *   vd(in): Value descriptor for positional values (optional)
 *   obj_oid(in): Object Identifier
 *
 * Note: single leaf node NULL predicate
 */
DB_LOGICAL
eval_pred_comp1 (THREAD_ENTRY * thread_p, const PRED_EXPR * pr, val_descr * vd, OID * obj_oid)
{
  const COMP_EVAL_TERM *et_comp;
  DB_VALUE *peek_val1;

  peek_val1 = NULL;

  et_comp = &pr->pe.m_eval_term.et.et_comp;

  if (fetch_peek_dbval (thread_p, et_comp->lhs, vd, NULL, obj_oid, NULL, &peek_val1) != NO_ERROR)
    {
      return V_ERROR;
    }
  else if (db_value_is_null (peek_val1))
    {
      return V_TRUE;
    }

  if (DB_VALUE_DOMAIN_TYPE (peek_val1) == DB_TYPE_OID
      && !heap_is_object_not_null (thread_p, (OID *) NULL, db_get_oid (peek_val1)))
    {
      return V_TRUE;
    }
  else
    {
      return V_FALSE;
    }
}

/*
 * eval_pred_comp2 () -
 *   return: DB_LOGICAL (V_TRUE, V_FALSE, V_UNKNOWN or V_ERROR)
 *   pr(in): Predicate Expression Tree
 *   vd(in): Value descriptor for positional values (optional)
 *   obj_oid(in): Object Identifier
 *
 * Note: single node EXIST predicate
 */
DB_LOGICAL
eval_pred_comp2 (THREAD_ENTRY * thread_p, const PRED_EXPR * pr, val_descr * vd, OID * obj_oid)
{
  const COMP_EVAL_TERM *et_comp;
  DB_VALUE *peek_val1;

  peek_val1 = NULL;

  et_comp = &pr->pe.m_eval_term.et.et_comp;

  /* evaluate EXISTS predicate, if specified */
  /* leaf node should refer to either a set or list file */
  if (et_comp->lhs->type == TYPE_LIST_ID)
    {
      /* execute linked query */
      EXECUTE_REGU_VARIABLE_XASL (thread_p, et_comp->lhs, vd);
      if (CHECK_REGU_VARIABLE_XASL_STATUS (et_comp->lhs) != XASL_SUCCESS)
	{
	  return V_ERROR;
	}
      else
	{
	  QFILE_SORTED_LIST_ID *srlist_id;

	  srlist_id = et_comp->lhs->value.srlist_id;
	  return (srlist_id->list_id->tuple_cnt > 0) ? V_TRUE : V_FALSE;
	}
    }
  else
    {
      if (fetch_peek_dbval (thread_p, et_comp->lhs, vd, NULL, obj_oid, NULL, &peek_val1) != NO_ERROR)
	{
	  return V_ERROR;
	}
      else if (db_value_is_null (peek_val1))
	{
	  return V_UNKNOWN;
	}
      else if (!TP_IS_SET_TYPE (DB_VALUE_DOMAIN_TYPE (peek_val1)))
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_INVALID_DATATYPE, 0);
	  return V_ERROR;
	}

      return (set_size (db_get_set (peek_val1)) > 0) ? V_TRUE : V_FALSE;
    }
}

/*
 * eval_pred_comp3 () -
 *   return: DB_LOGICAL (V_TRUE, V_FALSE, V_UNKNOWN or V_ERROR)
 *   pr(in): Predicate Expression Tree
 *   vd(in): Value descriptor for positional values (optional)
 *   obj_oid(in): Object Identifier
 *
 * Note: single node lhs or rhs list file predicate
 */
DB_LOGICAL
eval_pred_comp3 (THREAD_ENTRY * thread_p, const PRED_EXPR * pr, val_descr * vd, OID * obj_oid)
{
  const COMP_EVAL_TERM *et_comp;
  DB_VALUE *peek_val1, *peek_val2;

  peek_val1 = NULL;
  peek_val2 = NULL;

  et_comp = &pr->pe.m_eval_term.et.et_comp;

  /*
   * fetch left hand size and right hand size values, if one of
   * values are unbound, result = V_UNKNOWN
   */
  if (et_comp->lhs->type != TYPE_LIST_ID)
    {
      if (fetch_peek_dbval (thread_p, et_comp->lhs, vd, NULL, obj_oid, NULL, &peek_val1) != NO_ERROR)
	{
	  return V_ERROR;
	}
      else if (db_value_is_null (peek_val1))
	{
	  return V_UNKNOWN;
	}
    }

  if (et_comp->rhs->type != TYPE_LIST_ID)
    {
      if (fetch_peek_dbval (thread_p, et_comp->rhs, vd, NULL, obj_oid, NULL, &peek_val2) != NO_ERROR)
	{
	  return V_ERROR;
	}
      else if (db_value_is_null (peek_val2))
	{
	  return V_UNKNOWN;
	}
    }

  if (et_comp->lhs->type == TYPE_LIST_ID || et_comp->rhs->type == TYPE_LIST_ID)
    {
      return eval_set_list_cmp (thread_p, et_comp, vd, peek_val1, peek_val2);
    }
  else
    {
      return V_UNKNOWN;
    }
}

/*
 * eval_pred_alsm4 () -
 *   return: DB_LOGICAL (V_TRUE, V_FALSE, V_UNKNOWN or V_ERROR)
 *   pr(in): Predicate Expression Tree
 *   vd(in): Value descriptor for positional values (optional)
 *   obj_oid(in): Object Identifier
 *
 * Note: single node all/some predicate with a set
 */
DB_LOGICAL
eval_pred_alsm4 (THREAD_ENTRY * thread_p, const PRED_EXPR * pr, val_descr * vd, OID * obj_oid)
{
  const ALSM_EVAL_TERM *et_alsm;
  DB_VALUE *peek_val1, *peek_val2;

  peek_val1 = NULL;
  peek_val2 = NULL;

  et_alsm = &pr->pe.m_eval_term.et.et_alsm;

  /*
   * Note: According to ANSI, if the set or list file is empty,
   *       the result of comparison is true/false for ALL/SOME,
   *       regardles of whether lhs value is bound or not.
   */
  if (fetch_peek_dbval (thread_p, et_alsm->elemset, vd, NULL, obj_oid, NULL, &peek_val2) != NO_ERROR)
    {
      return V_ERROR;
    }
  else if (db_value_is_null (peek_val2))
    {
      return V_UNKNOWN;
    }
  else if (!TP_IS_SET_TYPE (DB_VALUE_DOMAIN_TYPE (peek_val2)))
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_INVALID_DATATYPE, 0);
      return V_ERROR;
    }

  if (set_size (db_get_set (peek_val2)) == 0)
    {
      /* empty set */
      return ((et_alsm->eq_flag == F_ALL) ? V_TRUE : V_FALSE);
    }

  /* fetch item value */
  if (fetch_peek_dbval (thread_p, et_alsm->elem, vd, NULL, obj_oid, NULL, &peek_val1) != NO_ERROR)
    {
      return V_ERROR;
    }
  else if (db_value_is_null (peek_val1))
    {
      return V_UNKNOWN;
    }

  /* rhs value is a set, use set evaluation routines */
  EVAL_ELEMENTS elements;
  eval_resolved_elements (et_alsm, &elements);
  if (et_alsm->eq_flag == F_ALL)
    {
      return eval_all_eval (thread_p, peek_val1, db_get_set (peek_val2), et_alsm->rel_op, &elements, vd);
    }
  else
    {
      return eval_some_eval (thread_p, peek_val1, db_get_set (peek_val2), et_alsm->rel_op, &elements, vd);
    }
}

/*
 * eval_pred_alsm5 () -
 *   return: DB_LOGICAL (V_TRUE, V_FALSE, V_UNKNOWN or V_ERROR)
 *   pr(in): Predicate Expression Tree
 *   vd(in): Value descriptor for positional values (optional)
 *   obj_oid(in): Object Identifier
 *
 * Note: single node all/some  predicate with a list file
 */
DB_LOGICAL
eval_pred_alsm5 (THREAD_ENTRY * thread_p, const PRED_EXPR * pr, val_descr * vd, OID * obj_oid)
{
  const ALSM_EVAL_TERM *et_alsm;
  DB_VALUE *peek_val1;
  QFILE_SORTED_LIST_ID *srlist_id;

  peek_val1 = NULL;

  et_alsm = &pr->pe.m_eval_term.et.et_alsm;

  /* execute linked query */
  EXECUTE_REGU_VARIABLE_XASL (thread_p, et_alsm->elemset, vd);
  if (CHECK_REGU_VARIABLE_XASL_STATUS (et_alsm->elemset) != XASL_SUCCESS)
    {
      return V_ERROR;
    }

  /*
   * Note: According to ANSI, if the set or list file is empty,
   *       the result of comparison is true/false for ALL/SOME,
   *       regardless of whether lhs value is bound or not.
   */
  srlist_id = et_alsm->elemset->value.srlist_id;
  if (srlist_id->list_id->tuple_cnt == 0)
    {
      return (et_alsm->eq_flag == F_ALL) ? V_TRUE : V_FALSE;
    }

  /* fetch item value */
  if (fetch_peek_dbval (thread_p, et_alsm->elem, vd, NULL, obj_oid, NULL, &peek_val1) != NO_ERROR)
    {
      return V_ERROR;
    }
  else if (db_value_is_null (peek_val1))
    {
      return V_UNKNOWN;
    }

  EVAL_ELEMENTS elements;
  eval_resolved_elements (et_alsm, &elements);
  if (et_alsm->eq_flag == F_ALL)
    {
      return eval_all_list_eval (thread_p, peek_val1, srlist_id->list_id, et_alsm->rel_op, elements.all, vd);
    }
  else
    {
      return eval_some_list_eval (thread_p, peek_val1, srlist_id->list_id, et_alsm->rel_op, elements.all, vd);
    }
}

/*
 * eval_pred_like6 () -
 *   return: DB_LOGICAL (V_TRUE, V_FALSE, V_UNKNOWN or V_ERROR)
 *   pr(in): Predicate Expression Tree
 *   vd(in): Value descriptor for positional values (optional)
 *   obj_oid(in): Object Identifier
 *
 * Note: single node like predicate
 */
DB_LOGICAL
eval_pred_like6 (THREAD_ENTRY * thread_p, const PRED_EXPR * pr, val_descr * vd, OID * obj_oid)
{
  const LIKE_EVAL_TERM *et_like;
  DB_VALUE *peek_val1, *peek_val2, *peek_val3;
  int regexp_res;

  peek_val1 = NULL;
  peek_val2 = NULL;
  peek_val3 = NULL;

  et_like = &pr->pe.m_eval_term.et.et_like;

  /* fetch source text expression */
  if (fetch_peek_dbval (thread_p, et_like->src, vd, NULL, obj_oid, NULL, &peek_val1) != NO_ERROR)
    {
      return V_ERROR;
    }
  else if (db_value_is_null (peek_val1))
    {
      return V_UNKNOWN;
    }

  /* fetch pattern regular expression */
  if (fetch_peek_dbval (thread_p, et_like->pattern, vd, NULL, obj_oid, NULL, &peek_val2) != NO_ERROR)
    {
      return V_ERROR;
    }
  else if (db_value_is_null (peek_val2))
    {
      return V_UNKNOWN;
    }

  if (et_like->esc_char)
    {
      /* fetch escape regular expression */
      if (fetch_peek_dbval (thread_p, et_like->esc_char, vd, NULL, obj_oid, NULL, &peek_val3) != NO_ERROR)
	{
	  return V_ERROR;
	}
    }

  /* evaluate regular expression match */
  /* Note: Currently only STRING type is supported */
  db_string_like (peek_val1, peek_val2, peek_val3, &regexp_res);

  return (DB_LOGICAL) regexp_res;
}

/*
 * eval_pred_rlike7 () -
 *   return: DB_LOGICAL (V_TRUE, V_FALSE, V_UNKNOWN or V_ERROR)
 *   pr(in): Predicate Expression Tree
 *   vd(in): Value descriptor for positional values (optional)
 *   obj_oid(in): Object Identifier
 *
 * Note: single node like predicate
 */
DB_LOGICAL
eval_pred_rlike7 (THREAD_ENTRY * thread_p, const PRED_EXPR * pr, val_descr * vd, OID * obj_oid)
{
  const RLIKE_EVAL_TERM *et_rlike;
  DB_VALUE *peek_val1, *peek_val2, *peek_val3;
  int regexp_res;

  peek_val1 = NULL;
  peek_val2 = NULL;
  peek_val3 = NULL;

  et_rlike = &pr->pe.m_eval_term.et.et_rlike;

  /* fetch source text expression */
  if (fetch_peek_dbval (thread_p, et_rlike->src, vd, NULL, obj_oid, NULL, &peek_val1) != NO_ERROR)
    {
      return V_ERROR;
    }
  else if (db_value_is_null (peek_val1))
    {
      return V_UNKNOWN;
    }

  /* fetch pattern */
  if (fetch_peek_dbval (thread_p, et_rlike->pattern, vd, NULL, obj_oid, NULL, &peek_val2) != NO_ERROR)
    {
      return V_ERROR;
    }
  else if (db_value_is_null (peek_val2))
    {
      return V_UNKNOWN;
    }

  /* fetch case sensitiveness */
  if (fetch_peek_dbval (thread_p, et_rlike->case_sensitive, vd, NULL, obj_oid, NULL, &peek_val3) != NO_ERROR)
    {
      return V_ERROR;
    }
  else if (db_value_is_null (peek_val3))
    {
      return V_UNKNOWN;
    }

  /* evaluate regular expression match */
  db_string_rlike (peek_val1, peek_val2, peek_val3, &et_rlike->compiled_regex, &regexp_res);

  return (DB_LOGICAL) regexp_res;
}

/*
 * eval_fnc () -
 *   return:
 *   pr(in): Predicate Expression Tree
 *   single_node_type(in):
 */
PR_EVAL_FNC
eval_fnc (THREAD_ENTRY * thread_p, const PRED_EXPR * pr, DB_TYPE * single_node_type)
{
  // todo - thread_p is never used

  const COMP_EVAL_TERM *et_comp;
  const ALSM_EVAL_TERM *et_alsm;

  *single_node_type = DB_TYPE_NULL;
  if (pr == NULL)
    {
      return NULL;
    }

  if (pr->type == T_EVAL_TERM)
    {
      switch (pr->pe.m_eval_term.et_type)
	{
	case T_COMP_EVAL_TERM:
	  et_comp = &pr->pe.m_eval_term.et.et_comp;

	  /*
	   * et_comp->type can be DB_TYPE_NULL,
	   * in the case of positional variables
	   */
	  *single_node_type = et_comp->type;

	  if (et_comp->rel_op == R_NULL)
	    {
	      return (PR_EVAL_FNC) eval_pred_comp1;
	    }
	  else if (et_comp->rel_op == R_EXISTS)
	    {
	      return (PR_EVAL_FNC) eval_pred_comp2;
	    }

	  if (et_comp->lhs->type == TYPE_LIST_ID || et_comp->rhs->type == TYPE_LIST_ID)
	    {
	      return (PR_EVAL_FNC) eval_pred_comp3;
	    }

	  return (PR_EVAL_FNC) eval_pred_comp0;

	case T_ALSM_EVAL_TERM:
	  et_alsm = &pr->pe.m_eval_term.et.et_alsm;

	  /*
	   * et_alsm->item_type can be DB_TYPE_NULL,
	   * in the case of positional variables
	   */
	  *single_node_type = et_alsm->item_type;

	  return ((et_alsm->elemset->type != TYPE_LIST_ID)
		  ? (PR_EVAL_FNC) eval_pred_alsm4 : (PR_EVAL_FNC) eval_pred_alsm5);

	case T_LIKE_EVAL_TERM:
	  return (PR_EVAL_FNC) eval_pred_like6;

	case T_RLIKE_EVAL_TERM:
	  return (PR_EVAL_FNC) eval_pred_rlike7;

	default:
	  return NULL;
	}
    }

  /* general case */
  return (PR_EVAL_FNC) eval_pred;
}

/*
 * update_logical_result () - checks DB_LOGICAL value and qualification
 *   return: new DB_LOGICAL value and qualification (if needed)
 *   thread_p(in):
 *   ev_res(in): logical value to be checked
 *   qualification(in/out): a pointer to the qualification to be used in logical
 *			    value check. This member can be modified.
 */
DB_LOGICAL
update_logical_result (THREAD_ENTRY * thread_p, DB_LOGICAL ev_res, int *qualification)
{
  int q;

  if (ev_res == V_ERROR)
    {
      return ev_res;
    }

  if (qualification != NULL)
    {
      q = *qualification;
      if (q == QPROC_QUALIFIED)
	{
	  if (ev_res != V_TRUE)	/* V_FALSE || V_UNKNOWN */
	    {
	      return V_FALSE;	/* not qualified, continue to the next tuple */
	    }
	}
      else if (q == QPROC_NOT_QUALIFIED)
	{
	  if (ev_res != V_FALSE)	/* V_TRUE || V_UNKNOWN */
	    {
	      return V_FALSE;	/* qualified, continue to the next tuple */
	    }
	}
      else if (q == QPROC_QUALIFIED_OR_NOT)
	{
	  if (ev_res == V_TRUE)
	    {
	      *qualification = QPROC_QUALIFIED;
	    }
	  else if (ev_res == V_FALSE)
	    {
	      *qualification = QPROC_NOT_QUALIFIED;
	    }
	  else			/* V_UNKNOWN */
	    {
	      /* nop */
	      ;
	    }
	}
      else
	{			/* invalid value; the same as QPROC_QUALIFIED */
	  if (ev_res != V_TRUE)	/* V_FALSE || V_UNKNOWN */
	    {
	      return V_FALSE;	/* not qualified, continue to the next tuple */
	    }
	}
    }

  assert (ev_res != V_ERROR);
  if (ev_res == V_TRUE)
    {
      return V_TRUE;
    }
  else
    {
      /* V_FALSE || V_UNKNOWN */
      return V_FALSE;		/* not qualified, continue to the next tuple */
    }
}

/*
 * eval_mark_lazy_always_eager_regu () - if regu (recursively, through arithmetic / function operands)
 *   references an attribute of attr_cache, flag its value slot to be read eagerly even in lazy mode.
 */
static void
eval_mark_lazy_always_eager_regu (const REGU_VARIABLE * regu, HEAP_CACHE_ATTRINFO * attr_cache)
{
  REGU_VARIABLE_LIST operand;
  int i;

  if (regu == NULL)
    {
      return;
    }

  switch (regu->type)
    {
    case TYPE_ATTR_ID:
    case TYPE_SHARED_ATTR_ID:
    case TYPE_CLASS_ATTR_ID:
      if (regu->value.attr_descr.cache_attrinfo == attr_cache)
	{
	  for (i = 0; i < attr_cache->num_values; i++)
	    {
	      if (attr_cache->values[i].attrid == regu->value.attr_descr.id)
		{
		  attr_cache->values[i].lazy_always_eager = true;
		  break;
		}
	    }
	}
      break;

    case TYPE_INARITH:
    case TYPE_OUTARITH:
      if (regu->value.arithptr != NULL)
	{
	  eval_mark_lazy_always_eager_regu (regu->value.arithptr->leftptr, attr_cache);
	  eval_mark_lazy_always_eager_regu (regu->value.arithptr->rightptr, attr_cache);
	  eval_mark_lazy_always_eager_regu (regu->value.arithptr->thirdptr, attr_cache);
	}
      break;

    case TYPE_FUNC:
      if (regu->value.funcp != NULL)
	{
	  for (operand = regu->value.funcp->operand; operand != NULL; operand = operand->next)
	    {
	      eval_mark_lazy_always_eager_regu (&operand->value, attr_cache);
	    }
	}
      break;

    default:
      break;
    }
}

/*
 * eval_mark_first_term_attrs () - find the terms eval_pred () evaluates for EVERY row: it walks the
 *   right-linear AND/OR chains left to right with short-circuit, so their leftmost term always runs, and
 *   B_XOR / B_IS / B_IS_NOT have no short-circuit, so both of their sides always run. The lazy read cannot
 *   skip those terms' attributes; it would only pay the fetch_peek_dbval_slow () dispatch on them. Flag
 *   their slots to stay on the eager path (heap_attrinfo_read_dbvalues_lazy () reads them now).
 *   return: none
 *   pr(in): data filter predicate
 *   attr_cache(in/out): predicate attribute cache
 */
void
eval_mark_first_term_attrs (const PRED_EXPR * pr, HEAP_CACHE_ATTRINFO * attr_cache)
{
  while (pr != NULL)
    {
      if (pr->type == T_PRED)
	{
	  if (pr->pe.m_pred.bool_op == B_AND || pr->pe.m_pred.bool_op == B_OR)
	    {
	      /* short-circuit: only the leftmost term is evaluated on every row */
	      pr = pr->pe.m_pred.lhs;
	    }
	  else
	    {
	      /* B_XOR / B_IS / B_IS_NOT evaluate both sides on every row - mark both */
	      eval_mark_first_term_attrs (pr->pe.m_pred.lhs, attr_cache);
	      pr = pr->pe.m_pred.rhs;
	    }
	}
      else if (pr->type == T_NOT_TERM)
	{
	  pr = pr->pe.m_not_term;
	}
      else
	{
	  break;
	}
    }
  if (pr == NULL || pr->type != T_EVAL_TERM)
    {
      return;
    }

  switch (pr->pe.m_eval_term.et_type)
    {
    case T_COMP_EVAL_TERM:
      eval_mark_lazy_always_eager_regu (pr->pe.m_eval_term.et.et_comp.lhs, attr_cache);
      eval_mark_lazy_always_eager_regu (pr->pe.m_eval_term.et.et_comp.rhs, attr_cache);
      break;
    case T_ALSM_EVAL_TERM:
      eval_mark_lazy_always_eager_regu (pr->pe.m_eval_term.et.et_alsm.elem, attr_cache);
      eval_mark_lazy_always_eager_regu (pr->pe.m_eval_term.et.et_alsm.elemset, attr_cache);
      break;
    case T_LIKE_EVAL_TERM:
      eval_mark_lazy_always_eager_regu (pr->pe.m_eval_term.et.et_like.src, attr_cache);
      eval_mark_lazy_always_eager_regu (pr->pe.m_eval_term.et.et_like.pattern, attr_cache);
      eval_mark_lazy_always_eager_regu (pr->pe.m_eval_term.et.et_like.esc_char, attr_cache);
      break;
    case T_RLIKE_EVAL_TERM:
      eval_mark_lazy_always_eager_regu (pr->pe.m_eval_term.et.et_rlike.src, attr_cache);
      eval_mark_lazy_always_eager_regu (pr->pe.m_eval_term.et.et_rlike.pattern, attr_cache);
      eval_mark_lazy_always_eager_regu (pr->pe.m_eval_term.et.et_rlike.case_sensitive, attr_cache);
      break;
    default:
      break;
    }
}

/*
 * eval_disable_lazy_read () - turn the lazy predicate-column read off when this scan defers nothing
 *   return: none
 *   attr_cache(in/out): predicate attribute cache, already marked by eval_mark_first_term_attrs ()
 *
 * Note: with every predicate column read up front (all slots flagged lazy_always_eager) nothing is ever
 *   deferred, so short-circuit evaluation has nothing to skip. A single predicate column, or two conditions
 *   on the same column, is exactly this case; no measurement is needed to know it cannot pay off.
 *   Also the feature's off switch: with the enable_lazy_predicate_read system parameter off, every scan
 *   starts disabled and reads exactly as before.
 */
void
eval_disable_lazy_read (HEAP_CACHE_ATTRINFO * attr_cache)
{
  int i;

  if (attr_cache == NULL || attr_cache->num_values <= 0)
    {
      return;
    }

  if (!prm_get_bool_value (PRM_ID_ENABLE_LAZY_PREDICATE_READ))
    {
      /* the feature's off switch: behave as before this optimization */
      attr_cache->lazy_disabled = true;
      return;
    }

  for (i = 0; i < attr_cache->num_values; i++)
    {
      if (!attr_cache->values[i].lazy_always_eager)
	{
	  /* this column is deferred - the lazy read can still pay off */
	  return;
	}
    }

  attr_cache->lazy_disabled = true;
}

/*
 * Row contexts of a data filter (CBRD-28848)
 *
 * eval_data_filter () rewinds the scan's row context and makes it current while the predicates evaluate, so what the
 * evaluation allocates through db_private_alloc () -- the values it computes -- is gone at the next row's rewind.  That
 * is right only for values nothing reads or clears after the next rewind.  The walk below admits a filter only when
 * every such value is one of them; the audit behind each rule is in CBRD-28848 1단계-행값-소비자-감사.md:
 *   - a value kept for the whole execution must not come from a row: an arithmetic node over constant operands is
 *     computed once and kept (FETCH_ALL_CONST), so every arithmetic node needs an operand that changes with the row,
 *     or a predicate (CASE, DECODE, IF), which are never kept;
 *   - a value cleared after the rewind must be flat: pr_clear_value () of a string reads only the DB_VALUE (and the
 *     free of a row context's pointer does nothing), while a set, a JSON document or a LOB is walked through memory the
 *     rewind may have reused.  Every node that computes a value, every converting regu, and every attribute the
 *     filter reads must have a flat type (an attribute value is cleared at the next row's read, before the rewind,
 *     but also by heap_attrinfo_end () at the end of the execution, after the scan's contexts are gone);
 *   - a value the row does not produce must not grow memory of its own while the row reads it: a collection read
 *     from a record or a list file keeps its disk image until its first access unpacks it (set_tform_disk_set ()),
 *     and the unpacked image stays with the value.  A column of an outer row or a subquery's result (TYPE_CONSTANT)
 *     may be such a value, so it must have a flat type; set_tform_disk_set () also unpacks on the private heap, for a
 *     value whose type the walk cannot see.  A constant of the plan (TYPE_DBVAL) and a host variable (TYPE_POS_VALUE)
 *     are unpacked in full when they are made (or_unpack_value ()), so an IN list stays eligible;
 *   - nothing that keeps state beyond the row: a subquery (TYPE_CONSTANT with a linked XASL, TYPE_LIST_ID), a
 *     stored procedure, a function (TYPE_FUNC: JSON, REGEXP and others cache values and compiled patterns), RLIKE
 *     (the term keeps its compiled pattern), and the operators fetch_opcode_caches () names for keeping state of their
 *     own (serials, session variables, random numbers, statistics, CONNECT BY, PREDICATE), plus INDEX_CARDINALITY,
 *     which reads the catalog;
 *   - the compiled form (expr_compile.c) runs the same tree; what it keeps for the execution (the prologues, a pinned
 *     host variable, a step computed once) it computes with the row context switched off.
 * A tree deeper than EVAL_ROW_CTX_MAX_DEPTH keeps the private heap: the walk stays bounded.
 */
#define EVAL_ROW_CTX_MAX_DEPTH 32

static bool eval_row_ctx_regu_ok (const REGU_VARIABLE * regu, bool * varies, int depth);
static bool eval_row_ctx_pred_ok (const PRED_EXPR * pr, int depth);

/* a value of the type owns at most one flat buffer: clearing it reads nothing but the DB_VALUE */
static bool
eval_row_ctx_flat_type (DB_TYPE type)
{
  switch (type)
    {
    case DB_TYPE_NULL:
    case DB_TYPE_INTEGER:
    case DB_TYPE_SHORT:
    case DB_TYPE_BIGINT:
    case DB_TYPE_FLOAT:
    case DB_TYPE_DOUBLE:
    case DB_TYPE_NUMERIC:
    case DB_TYPE_MONETARY:
    case DB_TYPE_DATE:
    case DB_TYPE_TIME:
    case DB_TYPE_TIMESTAMP:
    case DB_TYPE_TIMESTAMPTZ:
    case DB_TYPE_TIMESTAMPLTZ:
    case DB_TYPE_DATETIME:
    case DB_TYPE_DATETIMETZ:
    case DB_TYPE_DATETIMELTZ:
    case DB_TYPE_CHAR:
    case DB_TYPE_VARCHAR:
    case DB_TYPE_BIT:
    case DB_TYPE_VARBIT:
    case DB_TYPE_ENUMERATION:
    case DB_TYPE_OID:
      return true;
    default:
      return false;
    }
}

static bool
eval_row_ctx_flat_domain (const TP_DOMAIN * domain)
{
  return domain != NULL && eval_row_ctx_flat_type (TP_DOMAIN_TYPE (domain));
}

/* an arithmetic node: its value is kept only until the node's next evaluation, unless it is constant */
static bool
eval_row_ctx_arith_ok (const REGU_VARIABLE * regu, bool * varies, int depth)
{
  const ARITH_TYPE *arith = regu->value.arithptr;
  bool operand_varies = false;

  if (arith == NULL || depth > EVAL_ROW_CTX_MAX_DEPTH)
    {
      return false;
    }
  switch (arith->opcode)
    {
    case T_CASE:
    case T_DECODE:
    case T_IF:
      /* their value is never kept for the execution (fetch_arith_caches ()) */
      operand_varies = true;
      break;
    case T_INDEX_CARDINALITY:
      return false;
    default:
      if (!fetch_opcode_caches (arith->opcode))
	{
	  /* an operator with state of its own: serial, variable, random number, statistic, CONNECT BY, PREDICATE */
	  return false;
	}
      break;
    }
  if (!eval_row_ctx_flat_domain (arith->domain) || !eval_row_ctx_flat_domain (regu_produced_domain (regu)))
    {
      return false;
    }
  if (!eval_row_ctx_regu_ok (arith->leftptr, &operand_varies, depth + 1)
      || !eval_row_ctx_regu_ok (arith->rightptr, &operand_varies, depth + 1)
      || !eval_row_ctx_regu_ok (arith->thirdptr, &operand_varies, depth + 1))
    {
      return false;
    }
  if (arith->pred != NULL)
    {
      if (!eval_row_ctx_pred_ok (arith->pred, depth + 1))
	{
	  return false;
	}
      operand_varies = true;
    }
  if (!operand_varies)
    {
      /* constant operands: computed once and kept for the execution (FETCH_ALL_CONST) */
      return false;
    }
  *varies = true;
  return true;
}

/* an operand: true when what it computes or converts may live in a row context; *varies when it changes per row */
static bool
eval_row_ctx_regu_ok (const REGU_VARIABLE * regu, bool * varies, int depth)
{
  if (regu == NULL)
    {
      return true;
    }
  if (regu->conv != NULL && !eval_row_ctx_flat_domain (regu->domain))
    {
      /* the converted value is held by the regu (vfetch_to) until its next fetch */
      return false;
    }
  switch (regu->type)
    {
    case TYPE_DBVAL:
    case TYPE_POS_VALUE:
      /* peeked, and unpacked in full when the plan or the request was read: nothing is allocated, nothing changes per
       * row */
      return true;
    case TYPE_CONSTANT:
      if (regu->xasl != NULL)
	{
	  /* a subquery runs here, and its result may be cached across rows */
	  return false;
	}
      if (!eval_row_ctx_flat_domain (regu->domain))
	{
	  /* a value of an outer row or a subquery's result: a collection would be unpacked at its first access, and
	   * the unpacked image would stay with a value the row does not own */
	  return false;
	}
      *varies = true;
      return true;
    case TYPE_ATTR_ID:
    case TYPE_SHARED_ATTR_ID:
    case TYPE_CLASS_ATTR_ID:
      if (!eval_row_ctx_flat_type (regu->value.attr_descr.type))
	{
	  return false;
	}
      *varies = true;
      return true;
    case TYPE_OID:
    case TYPE_CLASSOID:
      *varies = true;
      return true;
    case TYPE_INARITH:
    case TYPE_OUTARITH:
      return eval_row_ctx_arith_ok (regu, varies, depth);
    default:
      /* a function, a stored procedure, a subquery list, a value list ...: they keep values of their own */
      return false;
    }
}

static bool
eval_row_ctx_pred_ok (const PRED_EXPR * pr, int depth)
{
  bool varies = false;

  /* the chain of terms goes right (eval_pred () iterates it): walk it in a loop, recurse on the left only */
  while (pr != NULL && pr->type == T_PRED)
    {
      if (depth > EVAL_ROW_CTX_MAX_DEPTH || !eval_row_ctx_pred_ok (pr->pe.m_pred.lhs, depth + 1))
	{
	  return false;
	}
      pr = pr->pe.m_pred.rhs;
    }
  if (pr == NULL)
    {
      return true;
    }
  if (depth > EVAL_ROW_CTX_MAX_DEPTH)
    {
      return false;
    }
  switch (pr->type)
    {
    case T_EVAL_TERM:
      switch (pr->pe.m_eval_term.et_type)
	{
	case T_COMP_EVAL_TERM:
	  return (eval_row_ctx_regu_ok (pr->pe.m_eval_term.et.et_comp.lhs, &varies, depth + 1)
		  && eval_row_ctx_regu_ok (pr->pe.m_eval_term.et.et_comp.rhs, &varies, depth + 1));
	case T_ALSM_EVAL_TERM:
	  return (eval_row_ctx_regu_ok (pr->pe.m_eval_term.et.et_alsm.elem, &varies, depth + 1)
		  && eval_row_ctx_regu_ok (pr->pe.m_eval_term.et.et_alsm.elemset, &varies, depth + 1));
	case T_LIKE_EVAL_TERM:
	  return (eval_row_ctx_regu_ok (pr->pe.m_eval_term.et.et_like.src, &varies, depth + 1)
		  && eval_row_ctx_regu_ok (pr->pe.m_eval_term.et.et_like.pattern, &varies, depth + 1)
		  && eval_row_ctx_regu_ok (pr->pe.m_eval_term.et.et_like.esc_char, &varies, depth + 1));
	default:
	  /* RLIKE keeps its compiled pattern in the term */
	  return false;
	}
    case T_NOT_TERM:
      return eval_row_ctx_pred_ok (pr->pe.m_not_term, depth + 1);
    default:
      return false;
    }
}

/*
 * eval_pred_row_ctx_eligible () - whether a data filter may evaluate in a row context (see the rules above)
 *   return: true when nothing the evaluation allocates is read or cleared after the next row's rewind
 *   pr(in): the data filter's predicate
 */
bool
eval_pred_row_ctx_eligible (const PRED_EXPR * pr)
{
  return pr != NULL && eval_row_ctx_pred_ok (pr, 0);
}

/*
 * eval_data_filter_ensure_prog () - the data filter's compiled form
 *   filterp(in): the filter; its predicate root carries the compiled form (scan_prog)
 *
 * Never fails: a compile the compiler declines (or cannot allocate) leaves the interpreted
 * pr_eval_fnc in place (scan_prog_state 2).  Compile on first use; the XASL fixes the domains
 * for every execution (a plan per bind-type signature), so the compiled form stays with the
 * clone, and a declined compile stays declined.  The row path calls it before the row it
 * evaluates; a page batch (scan_batch_open ()) calls it before its first page: the batch
 * reads the compiled form, so it must be the one the row path would use.
 */
void
eval_data_filter_ensure_prog (THREAD_ENTRY * thread_p, FILTER_INFO * filterp)
{
  SCAN_PRED *scan_predp = (filterp != NULL) ? filterp->scan_pred : NULL;
  PRED_EXPR *pred_root;

  if (scan_predp == NULL || scan_predp->pr_eval_fnc == NULL || scan_predp->pred_expr == NULL)
    {
      return;
    }
  pred_root = scan_predp->pred_expr;
  if (pred_root->scan_prog_state == 0)
    {
      /* on the first row: the form XASL generation compiled (expr_compile.c) */
      pred_root->scan_prog = expr_scan_pred_settle (thread_p, pred_root, filterp->val_descr);
      pred_root->scan_prog_state = (pred_root->scan_prog != NULL) ? 1 : 2;
      pred_root->scan_prog_gen++;
    }
}

/*
 * eval_data_filter () -
 *   return: DB_LOGICAL (V_TRUE, V_FALSE, V_UNKNOWN or V_ERROR)
 * 	 oid(in): pointer to OID
 *   recdesp(in): pointer to RECDES (record descriptor)
 *   filterp(in): pointer to FILTER_INFO (filter information)
 *
 * Note: evaluate data filter(predicates) given as FILTER_INFO.
 */
DB_LOGICAL
eval_data_filter (THREAD_ENTRY * thread_p, OID * oid, RECDES * recdesp, HEAP_SCANCACHE * scan_cache,
		  FILTER_INFO * filterp)
{
  SCAN_PRED *scan_predp;
  SCAN_ATTRS *scan_attrsp;
  DB_LOGICAL ev_res;

  if (!filterp)
    {
      return V_TRUE;
    }

  scan_predp = filterp->scan_pred;
  scan_attrsp = filterp->scan_attrs;
  if (!scan_predp)
    {
      return V_ERROR;
    }

  if (scan_attrsp != NULL && scan_attrsp->attr_cache != NULL && scan_predp->regu_list != NULL)
    {
      /* Defer reading the predicate values: mark them and stash the record, so columns skipped by
       * short-circuit evaluation in eval_pred () below are never read. heap_attrvalue_peek_lazy () reads
       * each one on demand. The first-evaluated term's column(s) were flagged lazy_always_eager at scan
       * setup (eval_mark_first_term_attrs () in scan_start_scan ()) so they stay on the eager path. For
       * class attribute scans (recdesp == NULL) this reads everything now. */
      if (heap_attrinfo_read_dbvalues_lazy (thread_p, oid, recdesp, scan_attrsp->attr_cache) != NO_ERROR)
	{
	  return V_ERROR;
	}

      if (oid == NULL && recdesp == NULL && filterp->val_list)
	{
	  /*
	   * In the case of class attribute scan, we should fetch regu_list
	   * before pred evaluation because eval_pred*() functions do not
	   * know class OID so that TYPE_CLASSOID regu cannot be handled
	   * correctly.
	   */
	  if (fetch_val_list (thread_p, scan_predp->regu_list, filterp->val_descr, filterp->class_oid, oid, NULL, PEEK)
	      != NO_ERROR)
	    {
	      return V_ERROR;
	    }
	}
    }

  /* evaluate the predicates of the data filter */
  ev_res = V_TRUE;
  if (scan_predp->pr_eval_fnc && scan_predp->pred_expr)
    {
      PRED_EXPR *pred_root = scan_predp->pred_expr;
      MEMCTX *row_ctx = scan_predp->row_ctx;
      MEMCTX *saved_ctx = NULL;

      /* compiled form of the tree (expr_compile.h): the shape, the term kinds and the
       * operand types eval_pred () re-discovers per row are fixed in the XASL, so they
       * are resolved once here, on the scan's first row, and kept with the clone
       * (qexec_clear_pred () releases the slot values when the execution ends).  The leaves
       * and operand steps take the compiled domains, which the XASL fixes for every execution.
       * Anything not covered keeps pr_eval_fnc. */
      if (unlikely (pred_root->scan_prog_state == 0))
	{
	  /* compile on the first row (expr_compile.c); state 2 (the compiler declined) is fixed for the clone: it
	   * stays on pr_eval_fnc without this call */
	  eval_data_filter_ensure_prog (thread_p, filterp);
	}
      if (row_ctx != NULL)
	{
	  /* the previous row's values are gone: what the predicates compute now takes a pointer bump and goes at the
	   * next row's rewind.  Only the evaluation is switched: the attribute values were read (and the previous ones
	   * cleared) above, the value list is fetched below with the private heap. */
	  assert (row_ctx->ts == memctx_get_thread_state (thread_p));
	  memctx_reset (row_ctx);
	  saved_ctx = memctx_thread_switch (row_ctx->ts, row_ctx);
	}
      if (pred_root->scan_prog_state == 1)
	{
	  ev_res = expr_scan_pred_eval (pred_root->scan_prog, thread_p, filterp->val_descr, oid);
	}
      else
	{
	  ev_res = (*scan_predp->pr_eval_fnc) (thread_p, pred_root, filterp->val_descr, oid);
	}
      if (row_ctx != NULL)
	{
	  (void) memctx_thread_switch (row_ctx->ts, saved_ctx);
	}
    }

  if (oid == NULL && recdesp == NULL)
    {
      /* class attribute scan case; fetch was done before evaluation */
      return ev_res;
    }

  if (ev_res == V_TRUE && scan_predp->regu_list && filterp->val_list)
    {
      /*
       * fetch the values for the regu variable list of the data filter
       * from the cached attribute information
       */
      if (fetch_val_list (thread_p, scan_predp->regu_list, filterp->val_descr, filterp->class_oid, oid, NULL, PEEK) !=
	  NO_ERROR)
	{
	  return V_ERROR;
	}
    }

  return ev_res;
}

/*
 * eval_key_filter () -
 *   return: DB_LOGICAL (V_TRUE, V_FALSE, V_UNKNOWN or V_ERROR)
 * 	 value(in): pointer to DB_VALUE (key value)
 *   filterp(in): pointer to FILTER_INFO (filter information)
 *
 * Note: evaluate key filter(predicates) given as FILTER_INFO
 */
DB_LOGICAL
eval_key_filter (THREAD_ENTRY * thread_p, DB_VALUE * value, int prefix_size, DB_VALUE * prefix_value,
		 FILTER_INFO * filterp)
{
  DB_MIDXKEY *midxkey;
  int i, j;
  SCAN_PRED *scan_predp;
  SCAN_ATTRS *scan_attrsp;
  DB_LOGICAL ev_res;
  bool found_empty_str;
  DB_TYPE type;
  HEAP_ATTRVALUE *attrvalue;
  DB_VALUE *valp;
  int prev_j_index;
  char *prev_j_ptr;
  static bool oracle_style_empty_string = prm_get_bool_value (PRM_ID_ORACLE_STYLE_EMPTY_STRING);

  if (value == NULL)
    {
      return V_ERROR;
    }

  if (filterp == NULL)
    {
      return V_TRUE;
    }

  scan_predp = filterp->scan_pred;
  scan_attrsp = filterp->scan_attrs;
  if (scan_predp == NULL || scan_attrsp == NULL)
    {
      return V_ERROR;
    }

  if (scan_predp->regu_list == NULL)
    {
      if (scan_predp->pr_eval_fnc == NULL || scan_predp->pred_expr == NULL)
	{
	  return V_TRUE;
	}

      /* A filter that reads no key column: an ON term of an outer join that reads only the preserved side, or no table,
       * which gen_outer () puts on the key filter of a covering scan of the inner. It is still a filter. */
      return (*scan_predp->pr_eval_fnc) (thread_p, scan_predp->pred_expr, filterp->val_descr, NULL /* obj_oid */ );
    }

  ev_res = V_TRUE;

  if (scan_predp->pr_eval_fnc && scan_predp->pred_expr)
    {
      if (DB_VALUE_TYPE (value) == DB_TYPE_MIDXKEY)
	{
	  midxkey = db_get_midxkey (value);

	  if (filterp->btree_num_attrs <= 0 || !filterp->btree_attr_ids || !midxkey)
	    {
	      return V_ERROR;
	    }

	  DB_MIDXKEY *prefix_midxkey = NULL;
	  if (!prefix_value || prefix_size <= 0)
	    {
	      prefix_size = -1;
	    }
	  else
	    {
	      prefix_midxkey = db_get_midxkey (prefix_value);
	      if (!prefix_midxkey)
		{
		  return V_ERROR;
		}
	    }

	  prev_j_index = 0;
	  prev_j_ptr = NULL;

	  bool filled_match_idx = (filterp->matched_attid_idx_4_keyflt && filterp->matched_attid_idx_4_keyflt[0] >= 0);

	  /* for all attributes specified in the filter */
	  for (i = 0; i < scan_attrsp->num_attrs; i++)
	    {
	      bool is_func_result = (filterp->func_idx_col_id != -1
				     && IS_FUNC_INDEX_RESULT_ATTR_ID (scan_attrsp->attr_ids[i]));

	      if (is_func_result)
		{
		  /* not in btree_attr_ids, so resolve it before the matched index cache */
		  j = filterp->func_idx_col_id;
		}
	      else if (filled_match_idx)
		{
		  j = filterp->matched_attid_idx_4_keyflt[i];
		}
	      else
		{
		  /* for the attribute ID array of the index key */
		  for (j = 0; j < filterp->btree_num_attrs; j++)
		    {
		      if (scan_attrsp->attr_ids[i] == filterp->btree_attr_ids[j])
			{
			  if (filterp->matched_attid_idx_4_keyflt)
			    {
			      filterp->matched_attid_idx_4_keyflt[i] = j;
			    }
			  break;	/* immediately exit inner-loop */
			}
		    }
		}

	      if (is_func_result || j < filterp->btree_num_attrs)
		{
		  /* now, found the attr */

		  attrvalue = heap_attrvalue_locate (scan_attrsp->attr_ids[i], scan_attrsp->attr_cache);
		  if (attrvalue == NULL)
		    {
		      return V_ERROR;
		    }

		  valp = &(attrvalue->dbvalue);
		  if (pr_clear_value (valp) != NO_ERROR)
		    {
		      return V_ERROR;
		    }

		  /* get j-th element value from the midxkey */
		  // TODO: Let's find a way to reuse the value of "j" instead of finding it anew every time.
		  {
		    int midx_pos =
		      is_func_result ? filterp->func_idx_col_id : btree_key_pos_of_attr (j, filterp->func_idx_col_id);

		    if (pr_midxkey_get_element_nocopy (((midx_pos < prefix_size) ? prefix_midxkey : midxkey), midx_pos,
						       valp, &prev_j_index, &prev_j_ptr) != NO_ERROR)
		      {
			return V_ERROR;
		      }
		  }

		  found_empty_str = false;
		  if (oracle_style_empty_string && db_value_is_null (valp))
		    {
		      if (valp->need_clear)
			{
			  type = DB_VALUE_DOMAIN_TYPE (valp);
			  if (QSTR_IS_ANY_CHAR_OR_BIT (type) && valp->data.ch.medium.buf != NULL)
			    {
			      /* convert NULL into Empty-string */
			      valp->domain.general_info.is_null = 0;
			      found_empty_str = true;
			    }
			}
		    }

		  if (found_empty_str)
		    {
		      /* convert NULL into Empty-string */
		      valp->domain.general_info.is_null = 0;
		    }

		  attrvalue->state = HEAP_WRITTEN_ATTRVALUE;
		}
	      else
		{
		  /*
		   * the attribute exists in key filter scan cache, but it is
		   * not a member of attributes consisting index key
		   */
		  DB_VALUE null;

		  db_make_null (&null);
		  if (heap_attrinfo_set (NULL, scan_attrsp->attr_ids[i], &null, scan_attrsp->attr_cache) != NO_ERROR)
		    {
		      return V_ERROR;
		    }
		}
	    }
	}
      else
	{
	  if (scan_attrsp->attr_ids == NULL)
	    {
	      /* defense code */
	      assert_release (false);
	      return V_ERROR;
	    }
	  attrvalue = heap_attrvalue_locate (scan_attrsp->attr_ids[0], scan_attrsp->attr_cache);
	  if (attrvalue == NULL)
	    {
	      return V_ERROR;
	    }

	  valp = &(attrvalue->dbvalue);
	  if (pr_clear_value (valp) != NO_ERROR)
	    {
	      return V_ERROR;
	    }

	  if (pr_clone_value (value, valp) != NO_ERROR)
	    {
	      return V_ERROR;
	    }

	  found_empty_str = false;
	  if (oracle_style_empty_string && db_value_is_null (valp))
	    {
	      if (valp->need_clear)
		{
		  type = DB_VALUE_DOMAIN_TYPE (valp);
		  if (QSTR_IS_ANY_CHAR_OR_BIT (type) && valp->data.ch.medium.buf != NULL)
		    {
		      /* convert NULL into Empty-string */
		      found_empty_str = true;
		    }
		}
	    }

	  if (found_empty_str)
	    {
	      /* convert NULL into Empty-string */
	      valp->domain.general_info.is_null = 0;

	      /* set single-column key val */
	      value->domain.general_info.is_null = 0;
	    }

	  attrvalue->state = HEAP_WRITTEN_ATTRVALUE;
	}

      /*
       * evaluate the predicates of the key filter
       * using the given key value
       */
      ev_res = (*scan_predp->pr_eval_fnc) (thread_p, scan_predp->pred_expr, filterp->val_descr, NULL /* obj_oid */ );
    }

  return ev_res;
}
