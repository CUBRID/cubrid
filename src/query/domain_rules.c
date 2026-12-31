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

#include "config.h"

#include "domain_rules.h"

#include "chartype.h"
#include "db_date_status.h"
#include "db_function.hpp"
#include "dbtype.h"
#include "error_manager.h"
#include "memory_private_allocator.hpp"
#include "language_support.h"
#include "memory_alloc.h"
#include "memory_hash.h"
#include "numeric_opfunc.h"
#include "object_domain_convert.h"
#include "object_primitive.h"
#include "object_representation.h"
#include "query_sum_accumulator.h"
#include "set_object.h"
#include "storage_common.h"
#include "string_opfunc.h"
#include "system_parameter.h"
#include "xasl.h"

#include <atomic>
#include <cfloat>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <mutex>

#include "memory_segment.h"
// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

static bool domain_key_collections_identical (const DB_VALUE * first, const DB_VALUE * second);

static int domain_character_result (int opcode, const DOMAIN_OPERAND * operands, int n_operands,
				    const TP_DOMAIN * compiled, RESOLVED_DOMAIN * result);
static const TP_DOMAIN *domain_variable_string_value (const TP_DOMAIN * domain);

static DB_TYPE domain_hash_type (DB_TYPE type);
static bool domain_hashable (const TP_DOMAIN * first, const TP_DOMAIN * second);
static bool domain_hashable_collections (const TP_DOMAIN * first, const TP_DOMAIN * second);
static bool domain_hashable_elements (const TP_DOMAIN * base, int base_depth, const TP_DOMAIN * elements, int depth);

/* The conversion a context's consumer makes. CAST and operand coercion consumers supply ASSIGN explicitly. */
DOMAIN_CONVERT_MODE
domain_convert_mode (DOMAIN_CTX context)
{
  return context == DOMAIN_CTX_ASSIGN ? DOMAIN_CONVERT_ASSIGN
    : context == DOMAIN_CTX_COMPARE || context == DOMAIN_CTX_KEY_ELEM ? DOMAIN_CONVERT_COMPARE : DOMAIN_CONVERT_OPERAND;
}

/* The resolver context of a late-binding operator node. */
DOMAIN_CTX
domain_late_bind_context (int opcode)
{
  switch (opcode)
    {
    case T_ADD:
    case T_SUB:
    case T_MUL:
    case T_DIV:
    case T_MOD:
    case T_UNMINUS:
    case T_ABS:
    case T_FLOOR:
    case T_CEIL:
    case T_ROUND:
    case T_TRUNC:
      return DOMAIN_CTX_ARITH;
    case T_NVL:
    case T_NVL2:
    case T_IFNULL:
    case T_COALESCE:
    case T_NULLIF:
    case T_LEAST:
    case T_GREATEST:
      return DOMAIN_CTX_COMMON_VALUE;
    default:
      return DOMAIN_CTX_FUNC_ARG;
    }
}

static DB_TYPE
domain_operand_type (const DOMAIN_OPERAND * operand)
{
  if (operand->val_type != DB_TYPE_NULL || operand->domain == NULL)
    {
      return operand->val_type;
    }
  return TP_DOMAIN_TYPE (operand->domain);
}

/* The operand's own domain when it describes its type, otherwise the default domain of that type
 * (a value-dependent argument keeps its value domain while val_type is its type). */
static const TP_DOMAIN *
domain_operand_domain (const DOMAIN_OPERAND * operand)
{
  DB_TYPE type = domain_operand_type (operand);
  if (operand->domain != NULL && TP_DOMAIN_TYPE (operand->domain) == type)
    {
      return operand->domain;
    }
  return tp_domain_resolve_default (type);
}

static void
domain_set_operand (RESOLVED_DOMAIN * result, int i, const DOMAIN_OPERAND * operand, DB_TYPE target,
		    DOMAIN_CONVERT_MODE mode)
{
  if (target == domain_operand_type (operand))
    {
      result->operand_domain[i] = domain_operand_domain (operand);
      result->conv[i] = NULL;
      return;
    }
  result->operand_domain[i] = tp_domain_resolve_default (target);
  result->conv[i] = tp_value_find_converter (domain_operand_type (operand), result->operand_domain[i], mode);
}

/* Result of two numbers after the operand coercion: the type qdata_number_operator reads both operands as and
 * computes in (query_opfunc.c). */
static DB_TYPE
domain_arith_number (int opcode, DB_TYPE left, DB_TYPE right)
{
  if (left == DB_TYPE_MONETARY || right == DB_TYPE_MONETARY)
    {
      return DB_TYPE_MONETARY;
    }
  if (left == DB_TYPE_DOUBLE || right == DB_TYPE_DOUBLE)
    {
      return DB_TYPE_DOUBLE;
    }
  if (left == DB_TYPE_FLOAT || right == DB_TYPE_FLOAT)
    {
      DB_TYPE other = left == DB_TYPE_FLOAT ? right : left;
      /* FLOAT with NUMERIC is a DOUBLE, and so is FLOAT + BIGINT but not BIGINT + FLOAT: the typed additions'
       * answers, kept. */
      if (other == DB_TYPE_NUMERIC || (opcode == T_ADD && left == DB_TYPE_FLOAT && right == DB_TYPE_BIGINT))
	{
	  return DB_TYPE_DOUBLE;
	}
      return DB_TYPE_FLOAT;
    }
  if (left == DB_TYPE_NUMERIC || right == DB_TYPE_NUMERIC)
    {
      return DB_TYPE_NUMERIC;
    }
  if (left == DB_TYPE_BIGINT || right == DB_TYPE_BIGINT)
    {
      return DB_TYPE_BIGINT;
    }
  if (left == DB_TYPE_INTEGER || right == DB_TYPE_INTEGER)
    {
      return DB_TYPE_INTEGER;
    }
  return DB_TYPE_SHORT;
}

/* db_string_concatenate on two values: character strings give VARCHAR (qstr_make_typed_string;
 * CHAR comes only from the NULL/empty-string path) and bit strings BIT or VARBIT; a character with a bit string is
 * ER_QSTR_INCOMPATIBLE_CODE_SETS and any other operand ER_QSTR_INVALID_DATA_TYPE. */
static int
domain_arith_concat (DB_TYPE left, DB_TYPE right, DB_TYPE * result_type)
{
  if (!TP_IS_CHAR_BIT_TYPE (left) || !TP_IS_CHAR_BIT_TYPE (right))
    {
      return ER_QSTR_INVALID_DATA_TYPE;
    }
  if (TP_IS_CHAR_TYPE (left) != TP_IS_CHAR_TYPE (right))
    {
      return ER_QSTR_INCOMPATIBLE_CODE_SETS;
    }
  if (TP_IS_CHAR_TYPE (left))
    {
      *result_type = DB_TYPE_VARCHAR;
    }
  else
    {
      *result_type = (left == DB_TYPE_VARBIT || right == DB_TYPE_VARBIT) ? DB_TYPE_VARBIT : DB_TYPE_BIT;
    }
  return NO_ERROR;
}

/* Date/time subtraction after the operand coercion (qdata_subtract_*_to_dbval): one side is a date/time, the other a
 * date/time or a discrete number. */
static DB_TYPE
domain_arith_subtract_datetime (DB_TYPE left, DB_TYPE right)
{
  if (TP_IS_DISCRETE_NUMBER_TYPE (left))
    {
      switch (right)
	{
	case DB_TYPE_TIME:
	case DB_TYPE_TIMESTAMP:
	case DB_TYPE_TIMESTAMPLTZ:
	case DB_TYPE_TIMESTAMPTZ:
	  return right;
	case DB_TYPE_DATETIME:
	case DB_TYPE_DATETIMELTZ:
	case DB_TYPE_DATETIMETZ:
	  return left == DB_TYPE_BIGINT ? DB_TYPE_NULL : DB_TYPE_BIGINT;
	case DB_TYPE_DATE:
	  return left == DB_TYPE_SHORT ? DB_TYPE_TIME : DB_TYPE_DATE;
	default:
	  return DB_TYPE_NULL;
	}
    }

  bool right_is_number = TP_IS_DISCRETE_NUMBER_TYPE (right);
  bool right_is_timestamp = right == DB_TYPE_TIMESTAMP || right == DB_TYPE_TIMESTAMPLTZ || right == DB_TYPE_TIMESTAMPTZ;
  bool right_is_datetime = right == DB_TYPE_DATETIME || right == DB_TYPE_DATETIMELTZ || right == DB_TYPE_DATETIMETZ;
  switch (left)
    {
    case DB_TYPE_TIME:
      return right_is_number ? DB_TYPE_TIME : right == DB_TYPE_TIME ? DB_TYPE_INTEGER : DB_TYPE_NULL;
    case DB_TYPE_TIMESTAMP:
    case DB_TYPE_TIMESTAMPLTZ:
    case DB_TYPE_TIMESTAMPTZ:
      return right_is_number ? left : right_is_timestamp ? DB_TYPE_INTEGER : right_is_datetime ? DB_TYPE_BIGINT
	: DB_TYPE_NULL;
    case DB_TYPE_DATETIME:
    case DB_TYPE_DATETIMELTZ:
    case DB_TYPE_DATETIMETZ:
      if (right_is_number)
	{
	  /* DATETIMELTZ is subtracted as DATETIMETZ (qdata_subtract_dbval) */
	  return left == DB_TYPE_DATETIME ? DB_TYPE_DATETIME : DB_TYPE_DATETIMETZ;
	}
      return (right_is_timestamp || right_is_datetime || right == DB_TYPE_DATE) ? DB_TYPE_BIGINT : DB_TYPE_NULL;
    case DB_TYPE_DATE:
      return right_is_number ? DB_TYPE_DATE : right == DB_TYPE_DATE ? DB_TYPE_INTEGER : DB_TYPE_NULL;
    default:
      return DB_TYPE_NULL;
    }
}

/* A dispatcher's answer for a first operand it has no helper for: the parameter is read on that path alone, as the
 * operand coercion of a numeric pair - an AVG's division at every group's end - never meets it */
static int
domain_arith_reject (void)
{
  return prm_get_bool_value (PRM_ID_RETURN_NULL_ON_FUNCTION_ERRORS) ? NO_ERROR : ER_QPROC_INVALID_DATATYPE;
}

/* A date or time operator's value of this type; DB_TYPE_NULL when it has no case for the pair: no value */
static void
domain_arith_date (DOMAIN_ARITH * arith, DB_TYPE type)
{
  arith->kind = type != DB_TYPE_NULL ? DOMAIN_ARITH_DATE : DOMAIN_ARITH_NO_VALUE;
  arith->type = type;
}

/*
 * domain_arith_dispatch - what the operator makes of the two operands after the operand coercion and, for an
 *   addition, the swap: the kind that names the operator computing it and the value's type (qdata_arith_dbval
 *   dispatches on them)
 *   return: NO_ERROR, or the error the operator raises for the pair
 *   first, second(in): operand types after the operand coercion and, for addition, the swap
 *   arith(out): the value; DOMAIN_ARITH_NO_VALUE when the operator passes the pair over without an error
 *
 * The operator rejects a first operand it has no case for: addition always, the others unless
 * return_null_on_function_errors; a collection with a non-collection always. A date or time operator leaves no value
 * for a second operand it has no case for (DATETIME - TIME), except the date addition, which rejects it like the
 * operators do.
 */
static int
domain_arith_dispatch (int opcode, DB_TYPE first, DB_TYPE second, DOMAIN_ARITH * arith)
{
  arith->kind = DOMAIN_ARITH_NO_VALUE;
  arith->type = DB_TYPE_NULL;
  if (TP_IS_NUMERIC_TYPE (first))
    {
      if (TP_IS_NUMERIC_TYPE (second))
	{
	  arith->kind = DOMAIN_ARITH_NUMBER;
	  arith->type = domain_arith_number (opcode, first, second);
	}
      else if (opcode == T_SUB && TP_IS_DATE_OR_TIME_TYPE (second))
	{
	  /* the operand coercion made a floating first operand BIGINT */
	  domain_arith_date (arith, domain_arith_subtract_datetime (first, second));
	}
      return NO_ERROR;
    }
  if (TP_IS_SET_TYPE (first) && opcode != T_DIV)
    {
      if (!TP_IS_SET_TYPE (second))
	{
	  arith->kind = DOMAIN_ARITH_REJECT;
	  return ER_QPROC_INVALID_DATATYPE;
	}
      /* partial resolve of a late-bound collection result (domain_p == NULL) */
      arith->kind = DOMAIN_ARITH_COLLECTION;
      arith->type = (opcode == T_ADD ? first == second : (first == second && first == DB_TYPE_SET))
	? first : DB_TYPE_MULTISET;
      return NO_ERROR;
    }

  switch (opcode)
    {
    case T_ADD:
      if (TP_IS_CHAR_BIT_TYPE (first))
	{
	  /* db_string_concatenate, which raises the error of a pair it does not concatenate itself */
	  arith->kind = DOMAIN_ARITH_STRING;
	  return domain_arith_concat (first, second, &arith->type);
	}
      if (first == DB_TYPE_DATE)
	{
	  if (!TP_IS_DISCRETE_NUMBER_TYPE (second))
	    {
	      arith->kind = DOMAIN_ARITH_REJECT_OR_NULL;
	      return domain_arith_reject ();
	    }
	  domain_arith_date (arith, first);
	  return NO_ERROR;
	}
      if (TP_IS_DATE_OR_TIME_TYPE (first))
	{
	  /* TIMESTAMPLTZ and DATETIMETZ with anything but an integer read an unset value: that
	   * answer is not kept, no value like their siblings */
	  if (TP_IS_DISCRETE_NUMBER_TYPE (second))
	    {
	      domain_arith_date (arith, first);
	    }
	  return NO_ERROR;
	}
      arith->kind = DOMAIN_ARITH_REJECT;
      return ER_QPROC_INVALID_DATATYPE;

    case T_SUB:
      if (TP_IS_DATE_OR_TIME_TYPE (first))
	{
	  domain_arith_date (arith, domain_arith_subtract_datetime (first, second));
	  return NO_ERROR;
	}
      arith->kind = DOMAIN_ARITH_REJECT_OR_NULL;
      return domain_arith_reject ();

    default:
      arith->kind = DOMAIN_ARITH_REJECT_OR_NULL;
      return domain_arith_reject ();
    }
}

/*
 * domain_arith_rule - the operand coercion of the four binary operators and what the operator makes of the coerced
 *   operands
 *   return: NO_ERROR, or the error the operator raises for the pair
 *   left, right(in): operand types
 *   left_target, right_target(out): type each operand is cast to
 *   arith(out): the value; DOMAIN_ARITH_NO_VALUE for a NULL operand or a pair the operator passes over
 */
int
domain_arith_rule (int opcode, DB_TYPE left, DB_TYPE right, DB_TYPE * left_target, DB_TYPE * right_target,
		   DOMAIN_ARITH * arith)
{
  bool is_add = opcode == T_ADD;

  *left_target = left;
  *right_target = right;
  arith->kind = DOMAIN_ARITH_NO_VALUE;
  arith->type = DB_TYPE_NULL;

  if (TP_IS_NUMERIC_TYPE (left) && TP_IS_NUMERIC_TYPE (right)
      && !(opcode == T_DIV && TP_IS_DISCRETE_NUMBER_TYPE (left) && TP_IS_DISCRETE_NUMBER_TYPE (right)))
    {
      /* two numbers convert nothing and make a number - the row's common case, answered before the other tests; a
       * division of two discrete numbers may become NUMERIC under oracle_compat_number_behavior, below */
      arith->kind = DOMAIN_ARITH_NUMBER;
      arith->type = domain_arith_number (opcode, left, right);
      return NO_ERROR;
    }

  if (!is_add && (left == DB_TYPE_NULL || right == DB_TYPE_NULL))
    {
      return NO_ERROR;
    }

  /* ENUM: the name when added to a string, the ordinal otherwise; multiply and divide take no ENUM */
  if ((is_add || opcode == T_SUB) && (left == DB_TYPE_ENUMERATION || right == DB_TYPE_ENUMERATION))
    {
      if (left == DB_TYPE_ENUMERATION)
	{
	  DB_TYPE step = (is_add && TP_IS_CHAR_BIT_TYPE (right)) ? DB_TYPE_VARCHAR : DB_TYPE_SHORT;
	  return domain_arith_rule (opcode, step, right, left_target, right_target, arith);
	}
      DB_TYPE step = (is_add && TP_IS_CHAR_BIT_TYPE (left)) ? DB_TYPE_VARCHAR : DB_TYPE_SHORT;
      return domain_arith_rule (opcode, left, step, left_target, right_target, arith);
    }

  if (is_add && TP_IS_CHAR_BIT_TYPE (left) && TP_IS_CHAR_BIT_TYPE (right) && prm_get_bool_value (PRM_ID_PLUS_AS_CONCAT))
    {
      /* qdata_strcat_dbval, which raises the error of a pair it does not concatenate itself */
      arith->kind = DOMAIN_ARITH_CONCAT;
      return domain_arith_concat (left, right, &arith->type);
    }

  if (left == DB_TYPE_NULL || right == DB_TYPE_NULL)
    {
      return NO_ERROR;
    }

  /* addition handles STRING + NUMBER, NUMBER + DATE and STRING + DATE with the operands swapped */
  DB_TYPE *first_target = left_target, *second_target = right_target;
  DB_TYPE first = left, second = right;
  if (is_add && ((TP_IS_CHAR_TYPE (left) && TP_IS_NUMERIC_TYPE (right))
		 || (TP_IS_NUMERIC_TYPE (left) && TP_IS_DATE_OR_TIME_TYPE (right))
		 || (TP_IS_CHAR_TYPE (left) && TP_IS_DATE_OR_TIME_TYPE (right))))
    {
      first = right;
      second = left;
      first_target = right_target;
      second_target = left_target;
    }

  if (TP_IS_NUMERIC_TYPE (first) && TP_IS_CHAR_TYPE (second))
    {
      second = DB_TYPE_DOUBLE;
    }
  else if (!is_add && TP_IS_CHAR_TYPE (first) && TP_IS_NUMERIC_TYPE (second))
    {
      first = DB_TYPE_DOUBLE;
    }
  else if (TP_IS_CHAR_TYPE (first) && TP_IS_CHAR_TYPE (second))
    {
      first = DB_TYPE_DOUBLE;
      second = DB_TYPE_DOUBLE;
    }
  else if (is_add && TP_IS_DATE_OR_TIME_TYPE (first) && (TP_IS_CONTINUOUS_NUMBER_TYPE (second)
							 || TP_IS_CHAR_TYPE (second)))
    {
      second = DB_TYPE_BIGINT;
    }
  else if (opcode == T_SUB && TP_IS_DATE_OR_TIME_TYPE (first) && TP_IS_CONTINUOUS_NUMBER_TYPE (second))
    {
      second = DB_TYPE_BIGINT;
    }
  else if (opcode == T_SUB && TP_IS_CONTINUOUS_NUMBER_TYPE (first) && TP_IS_DATE_OR_TIME_TYPE (second))
    {
      first = DB_TYPE_BIGINT;
    }
  else if (opcode == T_SUB && TP_IS_DATE_OR_TIME_TYPE (first) && TP_IS_CHAR_TYPE (second))
    {
      second = first == DB_TYPE_TIME ? DB_TYPE_TIME : DB_TYPE_DATETIME;
      first = first == DB_TYPE_TIME ? DB_TYPE_TIME : DB_TYPE_DATETIME;
    }
  else if (opcode == T_SUB && TP_IS_CHAR_TYPE (first) && TP_IS_DATE_OR_TIME_TYPE (second))
    {
      first = second == DB_TYPE_TIME ? DB_TYPE_TIME : DB_TYPE_DATETIME;
      second = second == DB_TYPE_TIME ? DB_TYPE_TIME : DB_TYPE_DATETIME;
    }
  else if (opcode == T_DIV && TP_IS_DISCRETE_NUMBER_TYPE (first) && TP_IS_DISCRETE_NUMBER_TYPE (second)
	   && prm_get_bool_value (PRM_ID_ORACLE_COMPAT_NUMBER_BEHAVIOR))
    {
      first = DB_TYPE_NUMERIC;
      second = DB_TYPE_NUMERIC;
    }
  *first_target = first;
  *second_target = second;

  return domain_arith_dispatch (opcode, first, second, arith);
}

/* The result of the db_mod_<type> helpers for two numbers; a character operand is DOUBLE by then. */
static DB_TYPE
domain_arith_mod_number (DB_TYPE left, DB_TYPE right)
{
  if (left == DB_TYPE_MONETARY || right == DB_TYPE_MONETARY)
    {
      return DB_TYPE_MONETARY;
    }
  if (left == DB_TYPE_DOUBLE || right == DB_TYPE_DOUBLE)
    {
      return DB_TYPE_DOUBLE;
    }
  if (left == DB_TYPE_FLOAT)
    {
      return right == DB_TYPE_NUMERIC ? DB_TYPE_DOUBLE : DB_TYPE_FLOAT;
    }
  if (left == DB_TYPE_NUMERIC)
    {
      return right == DB_TYPE_FLOAT ? DB_TYPE_DOUBLE : DB_TYPE_NUMERIC;
    }
  /* an integer first operand */
  if (right == DB_TYPE_FLOAT || right == DB_TYPE_NUMERIC)
    {
      return right;
    }
  if (left == DB_TYPE_BIGINT || right == DB_TYPE_BIGINT)
    {
      return DB_TYPE_BIGINT;
    }
  if (left == DB_TYPE_INTEGER || right == DB_TYPE_INTEGER)
    {
      return DB_TYPE_INTEGER;
    }
  return DB_TYPE_SHORT;
}

/*
 * domain_arith_mod - db_mod_dbval: a character first operand is taken as DOUBLE (db_mod_string), the typed
 *		      helpers take a number or character second operand as DOUBLE; any other pair is rejected unless
 *		      return_null_on_function_errors
 */
static int
domain_arith_mod (DB_TYPE left, DB_TYPE right, DB_TYPE * left_target, DB_TYPE * right_target, DB_TYPE * result_type)
{
  *left_target = TP_IS_CHAR_TYPE (left) ? DB_TYPE_DOUBLE : left;
  *right_target = TP_IS_CHAR_TYPE (right) ? DB_TYPE_DOUBLE : right;
  *result_type = DB_TYPE_NULL;

  if (left == DB_TYPE_NULL || right == DB_TYPE_NULL)
    {
      *left_target = left;
      *right_target = right;
      return NO_ERROR;
    }
  if (!TP_IS_NUMERIC_TYPE (*left_target) || !TP_IS_NUMERIC_TYPE (*right_target))
    {
      *left_target = left;
      *right_target = right;
      return prm_get_bool_value (PRM_ID_RETURN_NULL_ON_FUNCTION_ERRORS) ? NO_ERROR : ER_QPROC_INVALID_DATATYPE;
    }
  *result_type = domain_arith_mod_number (*left_target, *right_target);
  return NO_ERROR;
}

/* The operands' operand coercion of a binary arithmetic operator */
static void
domain_set_arith_operands (int opcode, const DOMAIN_OPERAND * operands, DB_TYPE left_target, DB_TYPE right_target,
			   RESOLVED_DOMAIN * result)
{
  /* the operand coercion is tp_value_auto_cast, ASSIGN (ROUND) */
  domain_set_operand (result, 0, &operands[0], left_target, DOMAIN_CONVERT_ASSIGN);
  domain_set_operand (result, 1, &operands[1], right_target, DOMAIN_CONVERT_ASSIGN);
  /* an ENUM added to a string without plus_as_concat reaches DOUBLE through its name, not its ordinal */
  for (int i = 0; i < 2 && opcode == T_ADD; i++)
    {
      if (domain_operand_type (&operands[i]) == DB_TYPE_ENUMERATION
	  && TP_DOMAIN_TYPE (result->operand_domain[i]) == DB_TYPE_DOUBLE)
	{
	  result->conv[i] = domain_enumeration_name_converter ();
	}
    }
}

static int
domain_resolve_arith (int opcode, const DOMAIN_OPERAND * operands, int n_operands, RESOLVED_DOMAIN * result)
{
  DB_TYPE result_type;

  switch (opcode)
    {
    case T_ADD:
    case T_SUB:
    case T_MUL:
    case T_DIV:
    case T_MOD:
      {
	DB_TYPE left_target, right_target;
	const DB_TYPE left = domain_operand_type (&operands[0]), right = domain_operand_type (&operands[1]);
	int error;
	assert (n_operands == 2);
	if (opcode == T_MOD)
	  {
	    error = domain_arith_mod (left, right, &left_target, &right_target, &result_type);
	  }
	else
	  {
	    error = domain_arith_rule (opcode, left, right, &left_target, &right_target, &result->arith);
	    result_type = result->arith.type;
	  }
	if (error != NO_ERROR)
	  {
	    return error;
	  }
	domain_set_arith_operands (opcode, operands, left_target, right_target, result);
	break;
      }

    case T_UNMINUS:
    case T_ABS:
    case T_FLOOR:
    case T_CEIL:
    case T_ROUND:
    case T_TRUNC:
      {
	/* the value is the right operand of the unary operators and the left one of ROUND/TRUNC */
	int arg = (opcode == T_ROUND || opcode == T_TRUNC) ? 0 : n_operands - 1;
	DB_TYPE type = domain_operand_type (&operands[arg]);
	DB_TYPE target;
	if (type == DB_TYPE_NULL || TP_IS_NUMERIC_TYPE (type))
	  {
	    result_type = target = type;
	  }
	else if ((opcode == T_ROUND || opcode == T_TRUNC) && TP_IS_DATE_TYPE (type))
	  {
	    result_type = DB_TYPE_DATE;
	    target = type;
	  }
	else if (TP_IS_CHAR_TYPE (type) || opcode == T_ROUND || opcode == T_TRUNC)
	  {
	    /* tp_value_str_auto_cast_to_number, or ROUND/TRUNC try DOUBLE for anything else */
	    result_type = target = DB_TYPE_DOUBLE;
	  }
	else if (prm_get_bool_value (PRM_ID_RETURN_NULL_ON_FUNCTION_ERRORS))
	  {
	    result_type = DB_TYPE_NULL;
	    target = type;
	  }
	else
	  {
	    return ER_QPROC_INVALID_DATATYPE;
	  }
	domain_set_operand (result, arg, &operands[arg], target, DOMAIN_CONVERT_ASSIGN);
	for (int i = 0; i < n_operands && i < 3; i++)
	  {
	    if (i != arg)
	      {
		domain_set_operand (result, i, &operands[i], domain_operand_type (&operands[i]), DOMAIN_CONVERT_ASSIGN);
	      }
	  }
	break;
      }

    default:
      /* an operator the type rules do not know: the caller must not guess */
      return ER_QPROC_DOMAIN_UNRESOLVED;
    }

  if (opcode == T_ADD && TP_IS_CHAR_TYPE (result_type))
    {
      /* plus as concatenation (qdata_strcat_dbval, db_string_concatenate): the operands' collations merge
       * and their precisions add, as CONCAT's do */
      return domain_character_result (T_CONCAT, operands, n_operands, NULL, result);
    }
  /* NUMERIC results stay floating: the value operation resolves p/s */
  result->domain = tp_domain_resolve_default (result_type);
  return NO_ERROR;
}

/*
 * domain_resolve_operand_coercion () - the operands' operand coercion of an addition, subtraction, multiplication or
 *   division: the targets and converters of domain_resolve's ARITH rule, without its result. qdata_*_dbval cast its
 *   operands before its typed dispatch took or rejected the pair and before plus as concatenation merged their
 *   collations, so the operand coercion stands whatever the result.
 */
void
domain_resolve_operand_coercion (int opcode, const DOMAIN_OPERAND * operands, DOMAIN_OPERAND_COERCION * result)
{
  assert (opcode == T_ADD || opcode == T_SUB || opcode == T_MUL || opcode == T_DIV);
  DB_TYPE left_target, right_target;
  RESOLVED_DOMAIN resolved = RESOLVED_DOMAIN ();
  /* the targets are set before the operator answers whether it takes the pair */
  (void) domain_arith_rule (opcode, domain_operand_type (&operands[0]), domain_operand_type (&operands[1]),
			    &left_target, &right_target, &result->arith);
  domain_set_arith_operands (opcode, operands, left_target, right_target, &resolved);
  for (int i = 0; i < 2; i++)
    {
      result->conv[i] = resolved.conv[i];
      result->operand_domain[i] = resolved.operand_domain[i];
    }
  result->result = NULL;
}

const DOMAIN_ARITH domain_arith_double = { DOMAIN_ARITH_NUMBER, DB_TYPE_DOUBLE };
const DOMAIN_ARITH domain_arith_bigint = { DOMAIN_ARITH_NUMBER, DB_TYPE_BIGINT };

/* CBRD-27583: the conversion of a value of type source into target in a mode, decided by the compiler */
static DOMAIN_CONVERSION
domain_conversion (DB_TYPE source, const TP_DOMAIN * target, DOMAIN_CONVERT_MODE mode)
{
  const DOMAIN_CONVERSION conversion = { source, target, mode };
  return conversion;
}

void
domain_plan_coercion_result (DOMAIN_COERCION_PLAN * plan, const TP_DOMAIN * target)
{
  /* tp_value_coerce's (qdata_coerce_result_to_domain); a collection operator makes its value in the target's type */
  if (target != NULL && !domain_is_variable (target) && plan->arith.type != DB_TYPE_NULL)
    {
      plan->result = domain_conversion (plan->arith.kind == DOMAIN_ARITH_COLLECTION ? TP_DOMAIN_TYPE (target)
					: plan->arith.type, target, DOMAIN_CONVERT_IMPLICIT);
    }
}

void
domain_plan_operand_coercion (int opcode, const DOMAIN_OPERAND * operands, DOMAIN_COERCION_PLAN * plan)
{
  DOMAIN_OPERAND_COERCION coercion;
  domain_resolve_operand_coercion (opcode, operands, &coercion);
  *plan = DOMAIN_COERCION_PLAN ();
  plan->arith = coercion.arith;
  for (int i = 0; i < 2; i++)
    {
      plan->operand_domain[i] = coercion.operand_domain[i];
      if (coercion.conv[i] != NULL)
	{
	  /* an ENUM's name into DOUBLE is a plus over a string, which no plan adds (XASL generation casts an operand of
	   * no number type into DOUBLE) */
	  assert (coercion.conv[i] != domain_enumeration_name_converter ());
	  plan->conv[i] = domain_conversion (domain_operand_type (&operands[i]), coercion.operand_domain[i],
					     DOMAIN_CONVERT_ASSIGN);
	}
    }
}

/*
 * domain_plan_aggregate_accumulator () - an aggregate's accumulator domains, from its domain and its operand's, which
 *   XASL generation decided: the ones the first non-NULL value gave when the execution decided them. A SUM or AVG also
 *   gets the operand coercion
 *   of a value it adds, the conversion of its first value and whether its typed accumulator takes the argument, the
 *   operand coercion of a DISTINCT list's second value, an AVG its division's and a SUM the conversion of its sum into
 *   its domain; one whose argument is typed NULL sees only NULLs and gets none, and one over a date adds as before,
 *   raising the addition's error at its second value. A STDDEV / VARIANCE gets [1] the conversion of a
 *   value into DOUBLE and its division's operand coercion, a MEDIAN / PERCENTILE [1] the conversion of its argument's
 *   type into its domain, which every value takes, a GROUP_CONCAT [1] the cast of a number, date, time or ENUM
 *   argument into its domain.
 */
void
domain_plan_aggregate_accumulator (int function, const TP_DOMAIN * domain, const TP_DOMAIN * argument,
				   DOMAIN_ACCUMULATOR_PLAN * plan)
{
  *plan = DOMAIN_ACCUMULATOR_PLAN ();
  const bool argument_typed = argument != NULL && !domain_is_variable (argument)
    && TP_DOMAIN_TYPE (argument) != DB_TYPE_NULL;
  switch (function)
    {
    case PT_CUME_DIST:
    case PT_PERCENT_RANK:
      /* the finalization writes the DOUBLE result into the accumulator */
      plan->value_dom = &tp_Double_domain;
      plan->value2_dom = &tp_Null_domain;
      break;

    case PT_JSON_ARRAYAGG:
    case PT_JSON_OBJECTAGG:
      plan->value_dom = &tp_Json_domain;
      plan->value2_dom = &tp_Null_domain;
      break;

    case PT_GROUPBY_NUM:
      plan->value_dom = &tp_Null_domain;
      plan->value2_dom = &tp_Null_domain;
      break;

    case PT_COUNT:
    case PT_COUNT_STAR:
    case PT_AGG_BIT_AND:
    case PT_AGG_BIT_OR:
    case PT_AGG_BIT_XOR:
      /* qdata_bit_and/or/xor_dbval always produce a BIGINT accumulator */
      plan->value_dom = &tp_Bigint_domain;
      plan->value2_dom = &tp_Null_domain;
      break;

    case PT_MIN:
    case PT_MAX:
      plan->value_dom = domain;
      plan->value2_dom = &tp_Null_domain;
      /* XASL generation gave MIN / MAX its argument's domain: a new extreme copies as it is (first_conv none) */
      assert (!argument_typed || domain_is_variable (domain) || TP_DOMAIN_TYPE (argument) == TP_DOMAIN_TYPE (domain));
      break;

    case PT_GROUP_CONCAT:
      plan->value_dom = domain;
      plan->value2_dom = &tp_Null_domain;
      /* [1] the cast of a number, date, time or ENUM argument into the function's domain (a VARCHAR, the
       * accumulator's type), which every value takes (qdata_concatenate_dbval, tp_value_cast). A string or bit string
       * argument concatenates as it is and an argument typed NULL has only NULLs, which add nothing: neither casts;
       * type checking rejects any other argument type (a host variable is typed by XASL generation) */
      if (argument_typed && !domain_is_variable (domain)
	  && (TP_IS_NUMERIC_TYPE (TP_DOMAIN_TYPE (argument)) || TP_IS_DATE_OR_TIME_TYPE (TP_DOMAIN_TYPE (argument))
	      || TP_DOMAIN_TYPE (argument) == DB_TYPE_ENUMERATION))
	{
	  plan->operand_coercion.operand_domain[1] = domain;
	  plan->operand_coercion.conv[1] = domain_conversion (TP_DOMAIN_TYPE (argument), domain, DOMAIN_CONVERT_ASSIGN);
	}
      break;

    case PT_STDDEV:
    case PT_STDDEV_POP:
    case PT_STDDEV_SAMP:
    case PT_VARIANCE:
    case PT_VAR_POP:
    case PT_VAR_SAMP:
      plan->value_dom = &tp_Double_domain;
      plan->value2_dom = &tp_Double_domain;
      if (argument_typed)
	{
	  /* tp_value_coerce's conversion of a value into DOUBLE, none for a DOUBLE */
	  plan->operand_coercion.operand_domain[1] = &tp_Double_domain;
	  if (TP_DOMAIN_TYPE (argument) != DB_TYPE_DOUBLE)
	    {
	      plan->operand_coercion.conv[1] =
		domain_conversion (TP_DOMAIN_TYPE (argument), &tp_Double_domain, DOMAIN_CONVERT_IMPLICIT);
	    }
	}
      {
	/* the sum of the DOUBLEs divided by the count, as an AVG's */
	const DOMAIN_OPERAND divide[2] = {
	  {&tp_Double_domain, DB_TYPE_DOUBLE, -1, false}, {&tp_Double_domain, DB_TYPE_DOUBLE, -1, false}
	};
	domain_plan_operand_coercion (T_DIV, divide, &plan->divide_coercion);
	domain_plan_coercion_result (&plan->divide_coercion, &tp_Double_domain);
      }
      break;

    case PT_MEDIAN:
    case PT_PERCENTILE_CONT:
    case PT_PERCENTILE_DISC:
      /* the finalization writes the result, of the function's domain, into the accumulator */
      if (!domain_is_variable (domain) && TP_DOMAIN_TYPE (domain) != DB_TYPE_NULL)
	{
	  plan->value_dom = domain;
	  plan->value2_dom = &tp_Null_domain;
	}
      /* each value converts to the function's domain, which its list holds: the converter of the argument's type
       * (none for the same type) */
      if (argument_typed && !domain_is_variable (domain) && TP_DOMAIN_TYPE (domain) != DB_TYPE_NULL)
	{
	  plan->operand_coercion.operand_domain[1] = domain;
	  plan->operand_coercion.conv[1] =
	    domain_conversion (TP_DOMAIN_TYPE (argument), domain, DOMAIN_CONVERT_IMPLICIT);
	}
      break;

    case PT_SUM:
    case PT_AVG:
      {
	if (!argument_typed)
	  {
	    /* an argument typed NULL sums nothing: the accumulator stays a NULL of the function's domain */
	    plan->value_dom = domain;
	    plan->value2_dom = &tp_Null_domain;
	    /* CBRD-27583: the argument is typed NULL - XASL generation types every other argument */
	    assert (argument != NULL && !domain_is_variable (argument));
	    break;
	  }
	const DOMAIN_OPERAND operands[2] = {
	  {NULL, DB_TYPE_NULL, -1, false}, {argument, TP_DOMAIN_TYPE (argument), -1, false}
	};
	RESOLVED_DOMAIN resolved;
	bool needs_late_bind = false;
	if (domain_resolve (DOMAIN_CTX_AGG, function, &operands[1], 1, domain, &resolved, &needs_late_bind) == NO_ERROR
	    && !needs_late_bind && resolved.operand_domain[0] != NULL)
	  {
	    plan->value_dom = resolved.operand_domain[0];
	  }
	else
	  {
	    /* a date the addition rejects: the accumulator holds the function's domain */
	    plan->value_dom = domain;
	  }
	/* CBRD-27583: a typed argument leaves nothing to decide at execution */
	assert (!needs_late_bind);
	plan->value2_dom = &tp_Null_domain;
	const DOMAIN_OPERAND add[2] = {
	  {plan->value_dom, TP_DOMAIN_TYPE (plan->value_dom), -1, false}, operands[1]
	};
	domain_plan_operand_coercion (T_ADD, add, &plan->operand_coercion);
	domain_plan_coercion_result (&plan->operand_coercion, plan->value_dom);
	/* the first value of another type than the sum's domain is converted into it (tp_value_cast_force), and a type
	 * the typed accumulator takes sums there */
	if (TP_DOMAIN_TYPE (argument) != TP_DOMAIN_TYPE (plan->value_dom))
	  {
	    plan->first_conv = domain_conversion (TP_DOMAIN_TYPE (argument), plan->value_dom, DOMAIN_CONVERT_ASSIGN);
	  }
	plan->accumulator_takes = SUM_ACC_IS_AGG_SUPPORTED_TYPE (TP_DOMAIN_TYPE (argument));
	/* CBRD-27583: XASL generation casts an argument of any other type into DOUBLE */
	assert (TP_IS_NUMERIC_TYPE (TP_DOMAIN_TYPE (argument)) || TP_IS_SET_TYPE (TP_DOMAIN_TYPE (argument)));
	const DOMAIN_OPERAND pair[2] = { operands[1], operands[1] };
	domain_plan_operand_coercion (T_ADD, pair, &plan->distinct_coercion);
	domain_plan_coercion_result (&plan->distinct_coercion, plan->value_dom);
	if (function == PT_AVG)
	  {
	    /* a number divided by DOUBLE converts nothing: a single distinct value held in the argument's type divides
	     * as the sum in value_dom does */
	    const DOMAIN_OPERAND divide[2] = { add[0], {&tp_Double_domain, DB_TYPE_DOUBLE, -1, false} };
	    domain_plan_operand_coercion (T_DIV, divide, &plan->divide_coercion);
	    domain_plan_coercion_result (&plan->divide_coercion, &tp_Double_domain);
	  }
	else if (domain != plan->value_dom && !domain_is_variable (domain))
	  {
	    plan->final_conv = domain_conversion (TP_DOMAIN_TYPE (plan->value_dom), domain, DOMAIN_CONVERT_ASSIGN);
	  }
      }
      break;

    default:
      break;
    }
}

/*
 * domain_plan_analytic_accumulator () - an analytic SUM / AVG's or STDDEV / VARIANCE's accumulator domains, or a
 *   MEDIAN / PERCENTILE's or NTILE's value conversion, from the function's domain and its argument's, which XASL
 *   generation decided; the partitions read them and derive nothing
 *
 * MEDIAN / PERCENTILE: [1] the conversion of the argument's type into the function's domain, which its value list
 * holds; none for the same type.
 * SUM / AVG: the sum has one domain for the partition, the function's - the first value is converted into it
 * (first_conv) and every addition's result is coerced to it - except a sum kept floating, which keeps the argument's
 * NUMERIC as it is in the floating NUMERIC domain, uncoerced: an AVG over a NUMERIC argument, a SUM whose domain is
 * NUMERIC. Every value is added with the operand coercion of (sum, argument). An argument type the resident accumulator
 * takes (accumulator_takes) is summed by the accumulator's typed sum instead, the values as they are; a DISTINCT
 * list's values are always added. An AVG divides the sum by the count at the partition's end with the operand coercion of
 * (the sum's type, DOUBLE).
 * STDDEV / VARIANCE accumulate in DOUBLE: [1] the conversion of the argument's type into DOUBLE (tp_value_coerce's
 * implicit mode), which runs at every value that is not a DOUBLE already; NTILE takes its bucket count into DOUBLE
 * the same way.
 * MIN / MAX copy a new extreme as it is: XASL generation gave the function its argument's domain.
 */
void
domain_plan_analytic_accumulator (int function, int option, const TP_DOMAIN * domain, const TP_DOMAIN * argument,
				  DOMAIN_ACCUMULATOR_PLAN * plan)
{
  *plan = DOMAIN_ACCUMULATOR_PLAN ();
  const bool sum_or_avg = function == PT_SUM || function == PT_AVG;
  const bool stddev = function == PT_STDDEV || function == PT_STDDEV_POP || function == PT_STDDEV_SAMP
    || function == PT_VARIANCE || function == PT_VAR_POP || function == PT_VAR_SAMP;
  const bool argument_typed = argument != NULL && !domain_is_variable (argument)
    && TP_DOMAIN_TYPE (argument) != DB_TYPE_NULL;
  if (function == PT_MEDIAN || function == PT_PERCENTILE_CONT || function == PT_PERCENTILE_DISC)
    {
      if (argument_typed && !domain_is_variable (domain) && TP_DOMAIN_TYPE (domain) != DB_TYPE_NULL)
	{
	  plan->operand_coercion.operand_domain[1] = domain;
	  plan->operand_coercion.conv[1] =
	    domain_conversion (TP_DOMAIN_TYPE (argument), domain, DOMAIN_CONVERT_IMPLICIT);
	}
      return;
    }
  if (function == PT_MIN || function == PT_MAX)
    {
      assert (!argument_typed || domain_is_variable (domain) || TP_DOMAIN_TYPE (argument) == TP_DOMAIN_TYPE (domain));
      return;
    }
  if (function == PT_NTILE || stddev)
    {
      if (stddev)
	{
	  plan->value_dom = &tp_Double_domain;
	  plan->value2_dom = &tp_Double_domain;
	}
      if (argument_typed)
	{
	  plan->operand_coercion.operand_domain[1] = &tp_Double_domain;
	  if (TP_DOMAIN_TYPE (argument) != DB_TYPE_DOUBLE)
	    {
	      plan->operand_coercion.conv[1] =
		domain_conversion (TP_DOMAIN_TYPE (argument), &tp_Double_domain, DOMAIN_CONVERT_IMPLICIT);
	    }
	}
      return;
    }
  if (!sum_or_avg || !argument_typed || domain == NULL || domain_is_variable (domain))
    {
      /* only NULLs reach a function over an argument typed NULL */
      return;
    }
  const DB_TYPE argument_type = TP_DOMAIN_TYPE (argument);
  const DB_TYPE function_type = TP_DOMAIN_TYPE (domain);
  /* the typed addition coerced its result to the function's domain unless an AVG summed a NUMERIC first value or a
   * SUM's domain is NUMERIC; XASL generation casts an argument of no number type to DOUBLE */
  assert (!TP_IS_CHAR_TYPE (argument_type));
  const bool floating = (function == PT_AVG ? argument_type : function_type) == DB_TYPE_NUMERIC;
  const TP_DOMAIN *sum = floating ? argument : domain;
  plan->value_dom = floating ? &tp_Numeric_domain : domain;
  const DOMAIN_OPERAND operands[2] = {
    {sum, TP_DOMAIN_TYPE (sum), -1, false}, {argument, argument_type, -1, false}
  };
  domain_plan_operand_coercion (T_ADD, operands, &plan->operand_coercion);
  if (!floating)
    {
      domain_plan_coercion_result (&plan->operand_coercion, plan->value_dom);
    }
  if (!floating && argument_type != function_type)
    {
      /* the first value into the sum's domain: the operand coercion's conversion where the rule converts the
       * argument, the type pair's otherwise (a FLOAT into DOUBLE) */
      plan->first_conv = plan->operand_coercion.conv[1].target != NULL ? plan->operand_coercion.conv[1]
	: domain_conversion (argument_type, domain, DOMAIN_CONVERT_IMPLICIT);
    }
  plan->accumulator_takes = SUM_ACC_IS_ANALYTIC_SUPPORTED_TYPE (argument_type);
  if (function == PT_AVG)
    {
      /* the sum the partition's end divides: the accumulator's typed sum, the added values' domain for a type it does
       * not take and for a DISTINCT list, whose values are added */
      const DB_TYPE sum_type = plan->accumulator_takes && option != Q_DISTINCT
	? sum_acc_analytic_sum_type_for (argument_type) : TP_DOMAIN_TYPE (sum);
      const DOMAIN_OPERAND divide[2] = {
	{NULL, sum_type, -1, false}, {&tp_Double_domain, DB_TYPE_DOUBLE, -1, false}
      };
      domain_plan_operand_coercion (T_DIV, divide, &plan->divide_coercion);
      domain_plan_coercion_result (&plan->divide_coercion, &tp_Double_domain);
    }
}

void
domain_plan_analytic_offset (int function, const TP_DOMAIN * domain, const TP_DOMAIN * offset,
			     const TP_DOMAIN * default_value, DOMAIN_COERCION_PLAN * plan)
{
  *plan = DOMAIN_COERCION_PLAN ();
  plan->operand_domain[0] = function == PT_NTH_VALUE ? &tp_Double_domain : &tp_Integer_domain;
  plan->operand_domain[1] = domain;
  const TP_DOMAIN *const source[2] = { offset, default_value };
  for (int i = 0; i < 2; i++)
    {
      const TP_DOMAIN *target = plan->operand_domain[i];
      if (source[i] != NULL && !domain_is_variable (source[i]) && TP_DOMAIN_TYPE (source[i]) != DB_TYPE_NULL
	  && target != NULL && !domain_is_variable (target))
	{
	  plan->conv[i] = domain_conversion (TP_DOMAIN_TYPE (source[i]), target, DOMAIN_CONVERT_IMPLICIT);
	}
    }
}

TP_VALUE_CONVERTER
domain_find_conversion (const DOMAIN_CONVERSION * conversion)
{
  return conversion->target == NULL ? NULL
    : tp_value_find_converter (conversion->source, conversion->target, conversion->mode);
}

void
domain_coercion_of_plan (const DOMAIN_COERCION_PLAN * plan, DOMAIN_OPERAND_COERCION * coercion)
{
  for (int i = 0; i < 2; i++)
    {
      coercion->conv[i] = domain_find_conversion (&plan->conv[i]);
      coercion->operand_domain[i] = plan->operand_domain[i];
    }
  coercion->arith = plan->arith;
  coercion->result = domain_find_conversion (&plan->result);
}

/* The cached domain tp_domain_resolve (type, NULL, precision, 0, NULL, collation_id) gives a string (the collation's
 * codeset) or a bit string; a domain not cached yet, and one of another type, are tp_domain_resolve's. */
static const TP_DOMAIN *
domain_character_domain (DB_TYPE type, int precision, int collation_id)
{
  const TP_DOMAIN *domain = NULL;
  if (TP_IS_CHAR_TYPE (type))
    {
      const int codeset = lang_get_collation (collation_id)->codeset;
      domain = tp_domain_find_charbit (type, codeset, collation_id, TP_DOMAIN_COLL_NORMAL, precision, false);
      if (domain != NULL && domain->codeset != codeset)
	{
	  /* the cache matches a string's codeset as well, which tp_domain_find_charbit leaves out for a CHAR */
	  domain = NULL;
	}
    }
  else if (TP_IS_BIT_TYPE (type))
    {
      /* a bit string's domain has no collation: the cache matches its precision alone */
      domain = tp_domain_find_charbit (type, INTL_CODESET_RAW_BITS, 0, TP_DOMAIN_COLL_NORMAL, precision, false);
    }
  if (domain == NULL)
    {
      return tp_domain_resolve (type, NULL, precision, 0, NULL, collation_id);
    }
#if !defined (NDEBUG)
  /* debug cross-check (optdebug): tp_domain_resolve finds the same cached domain */
  assert (domain == tp_domain_resolve (type, NULL, precision, 0, NULL, collation_id));
#endif
  return domain;
}

static const TP_DOMAIN *
domain_char_with_collation (DB_TYPE type, int codeset, int collation_id)
{
  if (codeset == lang_get_collation (collation_id)->codeset)
    {
      /* the default domain's precision under the collation, as tp_domain_resolve caches it */
      return domain_character_domain (type, tp_domain_resolve_default (type)->precision, collation_id);
    }
  TP_DOMAIN *domain = tp_domain_copy (tp_domain_resolve_default (type), false);
  if (domain == NULL)
    {
      return NULL;
    }
  domain->codeset = codeset;
  domain->collation_id = collation_id;
  return tp_domain_cache (domain);
}

/* The coerced side's target of tp_value_compare_with_error: the default domain of the other side's type, carrying
 * the collation of the coerced side when a character or ENUM becomes a character string. */
static const TP_DOMAIN *
domain_compare_target (const DOMAIN_OPERAND * coerced, DB_TYPE target_type)
{
  DB_TYPE coerced_type = domain_operand_type (coerced);
  if (TP_TYPE_HAS_COLLATION (coerced_type) && TP_IS_CHAR_TYPE (target_type))
    {
      const TP_DOMAIN *source = domain_operand_domain (coerced);
      int collation_id = coerced->coll_id >= 0 ? coerced->coll_id : source->collation_id;
      return domain_char_with_collation (target_type, source->codeset, collation_id);
    }
  return tp_domain_resolve_default (target_type);
}

static bool
domain_type_is_integer (DB_TYPE type)
{
  return type == DB_TYPE_SHORT || type == DB_TYPE_INTEGER || type == DB_TYPE_BIGINT;
}

/* a comparison whose sides keep their types and compare by the exact values: an integer against a NUMERIC (the
 * integer is not made a NUMERIC first) */
bool
domain_compare_is_exact_number (DB_TYPE type1, DB_TYPE type2)
{
  return (type1 == DB_TYPE_NUMERIC && domain_type_is_integer (type2))
    || (type2 == DB_TYPE_NUMERIC && domain_type_is_integer (type1));
}

static DB_VALUE_COMPARE_RESULT
domain_compare_reverse (DB_VALUE_COMPARE_RESULT c)
{
  return c == DB_LT ? DB_GT : c == DB_GT ? DB_LT : c;
}

/* one cmpval per integer type and side, so the integer's type is the compiled one, not read from each value */
static DB_VALUE_COMPARE_RESULT
domain_cmpval_short_numeric (DB_VALUE * value1, DB_VALUE * value2, int do_coercion, int total_order,
			     int *start_colp, int collation)
{
  return numeric_compare_bigint_num_exact (db_get_short (value1), value2);
}

static DB_VALUE_COMPARE_RESULT
domain_cmpval_int_numeric (DB_VALUE * value1, DB_VALUE * value2, int do_coercion, int total_order,
			   int *start_colp, int collation)
{
  return numeric_compare_bigint_num_exact (db_get_int (value1), value2);
}

static DB_VALUE_COMPARE_RESULT
domain_cmpval_bigint_numeric (DB_VALUE * value1, DB_VALUE * value2, int do_coercion, int total_order,
			      int *start_colp, int collation)
{
  return numeric_compare_bigint_num_exact (db_get_bigint (value1), value2);
}

static DB_VALUE_COMPARE_RESULT
domain_cmpval_numeric_short (DB_VALUE * value1, DB_VALUE * value2, int do_coercion, int total_order,
			     int *start_colp, int collation)
{
  return domain_compare_reverse (numeric_compare_bigint_num_exact (db_get_short (value2), value1));
}

static DB_VALUE_COMPARE_RESULT
domain_cmpval_numeric_int (DB_VALUE * value1, DB_VALUE * value2, int do_coercion, int total_order,
			   int *start_colp, int collation)
{
  return domain_compare_reverse (numeric_compare_bigint_num_exact (db_get_int (value2), value1));
}

static DB_VALUE_COMPARE_RESULT
domain_cmpval_numeric_bigint (DB_VALUE * value1, DB_VALUE * value2, int do_coercion, int total_order,
			      int *start_colp, int collation)
{
  return domain_compare_reverse (numeric_compare_bigint_num_exact (db_get_bigint (value2), value1));
}

/* the compared type's PR_TYPE with an exact comparison's cmpval, made at the first use (after tp_Numeric's
 * initialization) */
static PR_TYPE
domain_exact_number_type (const PR_TYPE * compared, PR_TYPE::cmpval_function_type cmpval)
{
  PR_TYPE type = *compared;
  type.set_cmpval_function (cmpval);
  return type;
}

/* the cmpval of a decided comparison: an exact number comparison's when neither side converts (it reads the values
 * as they are), else the first value's type once converted */
const PR_TYPE *
domain_compare_cmp (const DOMAIN_COMPARE * compare)
{
  const DB_TYPE source0 = (DB_TYPE) compare->source[0];
  const DB_TYPE source1 = (DB_TYPE) compare->source[1];

  if (compare->target[0] != NULL || compare->target[1] != NULL || !domain_compare_is_exact_number (source0, source1))
    {
      return pr_type_from_id (compare->target[0] != NULL ? TP_DOMAIN_TYPE (compare->target[0]) : source0);
    }
  static const PR_TYPE exact[2][3] = {
    {domain_exact_number_type (&tp_Numeric, domain_cmpval_short_numeric),
     domain_exact_number_type (&tp_Numeric, domain_cmpval_int_numeric),
     domain_exact_number_type (&tp_Numeric, domain_cmpval_bigint_numeric)},
    {domain_exact_number_type (&tp_Numeric, domain_cmpval_numeric_short),
     domain_exact_number_type (&tp_Numeric, domain_cmpval_numeric_int),
     domain_exact_number_type (&tp_Numeric, domain_cmpval_numeric_bigint)}
  };
  const DB_TYPE integer = source1 == DB_TYPE_NUMERIC ? source0 : source1;

  return &exact[source1 != DB_TYPE_NUMERIC][integer == DB_TYPE_SHORT ? 0 : integer == DB_TYPE_INTEGER ? 1 : 2];
}

static int
domain_resolve_compare (const DOMAIN_OPERAND * operands, RESOLVED_DOMAIN * result)
{
  DB_TYPE type1 = domain_operand_type (&operands[0]);
  DB_TYPE type2 = domain_operand_type (&operands[1]);
  const TP_DOMAIN *target1 = domain_operand_domain (&operands[0]);
  const TP_DOMAIN *target2 = domain_operand_domain (&operands[1]);

  if (type1 != DB_TYPE_NULL && type2 != DB_TYPE_NULL && type1 != type2
      && !domain_compare_is_exact_number (type1, type2))
    {
      switch (tp_value_compare_common_domain (type1, type2))
	{
	case TP_COMPARE_COERCE_NONE:
	  break;
	case TP_COMPARE_COERCE_TO_DOUBLE:
	  target1 = target2 = tp_domain_resolve_default (DB_TYPE_DOUBLE);
	  break;
	case TP_COMPARE_COERCE_FIRST_TO_DATE:
	  target1 = tp_domain_resolve_default (type2);
	  break;
	case TP_COMPARE_COERCE_SECOND_TO_DATE:
	  target2 = tp_domain_resolve_default (type1);
	  break;
	case TP_COMPARE_COERCE_SECOND_TO_FIRST:
	  target2 = domain_compare_target (&operands[1], type1);
	  break;
	case TP_COMPARE_COERCE_FIRST_TO_SECOND:
	  target1 = domain_compare_target (&operands[0], type2);
	  break;
	}
      if (target1 == NULL || target2 == NULL)
	{
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
    }

  /* the resolved comparison converters are ASSIGN converters (tp_value_coerce's on the pairs a comparison reaches) */
  const TP_DOMAIN *targets[2] = { target1, target2 };
  for (int i = 0; i < 2; i++)
    {
      result->operand_domain[i] = targets[i];
      result->conv[i] = targets[i] == domain_operand_domain (&operands[i]) ? NULL
	: tp_value_find_converter (domain_operand_type (&operands[i]), targets[i], DOMAIN_CONVERT_ASSIGN);
    }
  result->domain = target1 != domain_operand_domain (&operands[0]) ? target1 : target2;
  return NO_ERROR;
}

/* tp_infer_common_domain folded left to right: NVL/NVL2/IFNULL/COALESCE/NULLIF/LEAST/GREATEST. */
static int
domain_resolve_common_value (const DOMAIN_OPERAND * operands, int n_operands, RESOLVED_DOMAIN * result)
{
  TP_DOMAIN *common = (TP_DOMAIN *) domain_operand_domain (&operands[0]);
  for (int i = 1; i < n_operands && common != NULL; i++)
    {
      common = tp_infer_common_domain (common, (TP_DOMAIN *) domain_operand_domain (&operands[i]));
    }
  if (common == NULL)
    {
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  for (int i = 0; i < n_operands && i < 3; i++)
    {
      result->operand_domain[i] = common;
      result->conv[i] = tp_value_find_converter (domain_operand_type (&operands[i]), common, DOMAIN_CONVERT_OPERAND);
    }
  /* the value cast to the common domain reads as a floating string's maximum precision */
  result->domain = domain_variable_string_value (common);
  return NO_ERROR;
}

static bool
domain_is_interpolation_type (DB_TYPE type)
{
  return TP_IS_NUMERIC_TYPE (type) || TP_IS_DATE_OR_TIME_TYPE (type);
}

/*
 * domain_interpolation_final () - the domain MEDIAN / PERCENTILE_CONT / PERCENTILE_DISC takes from its first value
 *   (qdata_update_agg_interpolation_func_value_and_domain; the analytic first-execution block)
 *   return: the final domain, or NULL when only a value could tell (a string nobody typed)
 *   domain(in): the domain the function holds before that value (never VARIABLE here)
 *   argument_type(in): the type a string value was compiled with (DOUBLE, DATETIME or TIME), DB_TYPE_NULL otherwise
 *
 * A date or time stays; a DOUBLE (MEDIAN, PERCENTILE_CONT) or any number (PERCENTILE_DISC) stays; any other number
 * becomes DOUBLE, and a string becomes the first of DOUBLE, DATETIME, TIME it casts to.
 */
static const TP_DOMAIN *
domain_interpolation_final (int function, const TP_DOMAIN * domain, DB_TYPE argument_type)
{
  const DB_TYPE type = TP_DOMAIN_TYPE (domain);
  if (TP_IS_DATE_OR_TIME_TYPE (type)
      || (function == PT_PERCENTILE_DISC ? TP_IS_NUMERIC_TYPE (type) : type == DB_TYPE_DOUBLE))
    {
      return domain;
    }
  if (TP_IS_NUMERIC_TYPE (type))
    {
      return tp_domain_resolve_default (DB_TYPE_DOUBLE);
    }
  if (argument_type == DB_TYPE_DOUBLE || argument_type == DB_TYPE_DATETIME || argument_type == DB_TYPE_TIME)
    {
      return tp_domain_resolve_default (argument_type);
    }
  return NULL;
}

/* Whether an aggregate's or an analytic function's domain is late-bound, typed by its argument's value: the operand
 * was VARIABLE when compiled (opr_dbtype, not the function's domain), the function domain is missing or VARIABLE, or
 * it leaves collation. */
static bool
domain_function_is_late_bound (const TP_DOMAIN * compiled, const DOMAIN_OPERAND * operand)
{
  return operand->is_variable_pos || compiled == NULL || TP_DOMAIN_TYPE (compiled) == DB_TYPE_VARIABLE
    || TP_DOMAIN_COLLATION_FLAG (compiled) != TP_DOMAIN_COLL_NORMAL;
}

/*
 * domain_resolve_aggregate - an aggregate's function and accumulator domains, as its argument's value types them
 *   compiled(in): consumer = the aggregate's compiled domain (agg_p->domain, set by xasl_generation.c)
 *   operand(in): the argument; domain = its compiled domain (opr_dbtype), or its value domain (is_variable_pos:
 *		  opr_dbtype is VARIABLE); val_type = value type, typed by its value at XASL generation
 *   result(out): domain = the function domain (agg_p->domain after the row-time resolve, which the result is cast
 *		  to); operand_domain[0] / conv[0] = the accumulator domain (value_dom) the argument values are coerced
 *		  to. value2_dom is a per-function constant (domain_plan_aggregate_accumulator).
 */
static int
domain_resolve_aggregate (int function, const TP_DOMAIN * compiled, const DOMAIN_OPERAND * operand,
			  RESOLVED_DOMAIN * result)
{
  DB_TYPE val_type = domain_operand_type (operand);
  const TP_DOMAIN *function_domain = compiled;
  DB_TYPE operand_type = operand->domain != NULL ? TP_DOMAIN_TYPE (operand->domain) : val_type;
  const TP_DOMAIN *accumulator = NULL;

  if (function == PT_COUNT || function == PT_COUNT_STAR || function == PT_JSON_ARRAYAGG
      || function == PT_JSON_OBJECTAGG)
    {
      /* fixed signatures; the argument is counted or wrapped as it is */
      if (function_domain == NULL)
	{
	  function_domain = (function == PT_COUNT || function == PT_COUNT_STAR) ? &tp_Bigint_domain : &tp_Json_domain;
	}
      result->domain = function_domain;
      result->operand_domain[0] = domain_operand_domain (operand);
      result->conv[0] = NULL;
      return NO_ERROR;
    }

  if ((function == PT_SUM || function == PT_AVG) && TP_IS_DATE_OR_TIME_TYPE (operand_type))
    {
      /* SUM and AVG add their values, and a date or time value does not add (qdata_add_dbval, -454 at the second
       * value); the compiler rejects a date column, a NULL bind lets one through (nvl (?, d)): the caller raises
       * the row's error before any row. return_null_on_function_errors keeps the row's NULL. */
      int error = domain_arith_reject ();
      if (error != NO_ERROR)
	{
	  return error;
	}
    }
  if (domain_function_is_late_bound (compiled, operand))
    {
      if (TP_IS_CHAR_TYPE (val_type) && (function == PT_SUM || function == PT_AVG))
	{
	  function_domain = tp_domain_resolve_default (DB_TYPE_DOUBLE);
	}
      else if (!TP_IS_CHAR_TYPE (val_type) && function == PT_GROUP_CONCAT)
	{
	  function_domain = tp_domain_resolve_default (DB_TYPE_VARCHAR);
	}
      else
	{
	  function_domain = domain_operand_domain (operand);
	}
      operand_type = TP_DOMAIN_TYPE (function_domain);
    }

  switch (function)
    {
    case PT_AVG:
    case PT_SUM:
      if (!TP_IS_NUMERIC_TYPE (val_type))
	{
	  accumulator = function_domain;
	}
      else if (TP_DOMAIN_TYPE (function_domain) == DB_TYPE_NUMERIC || val_type == DB_TYPE_NUMERIC)
	{
	  accumulator = tp_domain_resolve (DB_TYPE_NUMERIC, NULL, DB_DEFAULT_NUMERIC_PRECISION,
					   DB_DEFAULT_NUMERIC_SCALE, NULL, 0);
	}
      else if (val_type == DB_TYPE_FLOAT)
	{
	  accumulator = tp_domain_resolve (DB_TYPE_DOUBLE, NULL, DB_DOUBLE_DECIMAL_PRECISION, 0, NULL, 0);
	}
      else
	{
	  accumulator = tp_domain_resolve_default (val_type);
	}
      break;

    case PT_STDDEV:
    case PT_STDDEV_POP:
    case PT_STDDEV_SAMP:
    case PT_VARIANCE:
    case PT_VAR_POP:
    case PT_VAR_SAMP:
      accumulator = &tp_Double_domain;
      break;

    case PT_GROUPBY_NUM:
      accumulator = &tp_Null_domain;
      break;

    case PT_MEDIAN:
    case PT_PERCENTILE_CONT:
    case PT_PERCENTILE_DISC:
      /* keyed on the operand type, as the operator does; the accumulator is the function domain */
      if (operand->val_type == DB_TYPE_NULL && operand->domain != NULL
	  && TP_IS_CHAR_TYPE (TP_DOMAIN_TYPE (operand->domain)))
	{
	  /* a string value none of DOUBLE, DATETIME, TIME takes (its compilation could not type it): no domain;
	   * the first value would raise the error; the caller raises it */
	  return ER_ARG_CAN_NOT_BE_CASTED_TO_DESIRED_DOMAIN;
	}
      if (!domain_is_interpolation_type (operand_type))
	{
	  if (domain_is_interpolation_type (val_type))
	    {
	      /* the compilation typed the value as DOUBLE, DATETIME or TIME */
	      function_domain = tp_domain_resolve_default (val_type);
	    }
	  else if (TP_IS_CHAR_TYPE (val_type))
	    {
	      /* a string the compilation has no value for (a column, an expression) is a number */
	      function_domain = &tp_Double_domain;
	    }
	  else
	    {
	      return ER_ARG_CAN_NOT_BE_CASTED_TO_DESIRED_DOMAIN;
	    }
	}
      else if (function_domain == NULL || TP_DOMAIN_TYPE (function_domain) == DB_TYPE_VARIABLE)
	{
	  /* the compiler leaves the function's domain variable for a number or date argument (func_type.cpp) and
	   * the first value gives it the default domain of its type */
	  function_domain = tp_domain_resolve_default (operand_type);
	}
      /* then the value takes the function's final type */
      {
	const TP_DOMAIN *final_domain = domain_interpolation_final (function, function_domain, val_type);
	if (final_domain != NULL)
	  {
	    function_domain = final_domain;
	  }
      }
      accumulator = function_domain;
      break;

    default:
      /* BIT_AND/OR/XOR, MIN, MAX, GROUP_CONCAT and the rest accumulate in the function domain */
      accumulator = function_domain;
      break;
    }

  if (accumulator == NULL || function_domain == NULL)
    {
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  result->domain = function_domain;
  result->operand_domain[0] = accumulator;
  /* a value-dependent argument converts from its own type to its argument type (tp_value_cast), and so
   * does a string interpolation argument typed DOUBLE */
  if (operand->domain != NULL && val_type != DB_TYPE_NULL
      && (TP_DOMAIN_TYPE (operand->domain) != val_type
	  || (TP_IS_CHAR_TYPE (val_type) && TP_DOMAIN_TYPE (accumulator) == DB_TYPE_DOUBLE
	      && (function == PT_MEDIAN || function == PT_PERCENTILE_CONT || function == PT_PERCENTILE_DISC))))
    {
      result->conv[0] = tp_value_find_converter (TP_DOMAIN_TYPE (operand->domain), accumulator, DOMAIN_CONVERT_ASSIGN);
    }
  else
    {
      result->conv[0] = tp_value_find_converter (val_type, accumulator, DOMAIN_CONVERT_OPERAND);
    }
  return NO_ERROR;
}

/* Late-bound analytic function domain: its own rules, not the aggregate ones. Same inputs as the
 * aggregate; domain = operand_domain[0] = the function domain the operand value is coerced to. */
static int
domain_resolve_analytic (int function, const TP_DOMAIN * compiled, const DOMAIN_OPERAND * operand,
			 RESOLVED_DOMAIN * result)
{
  DB_TYPE val_type = domain_operand_type (operand);
  const TP_DOMAIN *argument = compiled;

  if ((function == PT_SUM || function == PT_AVG)
      && TP_IS_DATE_OR_TIME_TYPE (operand->domain != NULL ? TP_DOMAIN_TYPE (operand->domain) : val_type))
    {
      /* as the aggregate's: a date or time value does not add; the window's first value took it as it was and the
       * partition's single value went out as a DOUBLE */
      int error = domain_arith_reject ();
      if (error != NO_ERROR)
	{
	  return error;
	}
    }
  if (domain_function_is_late_bound (compiled, operand))
    {
      switch (function)
	{
	case PT_COUNT:
	case PT_COUNT_STAR:
	  argument = tp_domain_resolve_default (DB_TYPE_BIGINT);
	  break;
	case PT_AVG:
	case PT_STDDEV:
	case PT_STDDEV_POP:
	case PT_STDDEV_SAMP:
	case PT_VARIANCE:
	case PT_VAR_POP:
	case PT_VAR_SAMP:
	  argument = tp_domain_resolve_default (DB_TYPE_DOUBLE);
	  break;
	case PT_SUM:
	  argument = TP_IS_NUMERIC_TYPE (val_type) ? domain_operand_domain (operand)
	    : tp_domain_resolve_default (DB_TYPE_DOUBLE);
	  break;
	case PT_MEDIAN:
	case PT_PERCENTILE_CONT:
	  argument = TP_IS_NUMERIC_TYPE (val_type) ? tp_domain_resolve_default (DB_TYPE_DOUBLE)
	    : domain_operand_domain (operand);
	  break;
	default:
	  argument = domain_operand_domain (operand);
	  break;
	}
    }
  if (function == PT_MEDIAN || function == PT_PERCENTILE_CONT || function == PT_PERCENTILE_DISC)
    {
      /* an interpolation function is typed as its first execution types it: a function the compiler left variable takes
       * its operand's domain, then a number becomes DOUBLE (PERCENTILE_DISC keeps it) and a string the type
       * its value was compiled with, or DOUBLE when it has no value */
      const TP_DOMAIN *start_domain = argument == NULL || TP_DOMAIN_TYPE (argument) == DB_TYPE_VARIABLE
	? domain_operand_domain (operand) : argument;
      if (start_domain != NULL && TP_DOMAIN_TYPE (start_domain) != DB_TYPE_VARIABLE)
	{
	  if (!domain_is_interpolation_type (TP_DOMAIN_TYPE (start_domain))
	      && TP_DOMAIN_TYPE (start_domain) != DB_TYPE_NULL && operand->val_type == DB_TYPE_NULL)
	    {
	      /* a value none of DOUBLE, DATETIME, TIME takes (a string, a BIT, a LOB, a collection the compilation
	       * types): the first execution would raise the error; the caller raises it */
	      return ER_ARG_CAN_NOT_BE_CASTED_TO_DESIRED_DOMAIN;
	    }
	  const TP_DOMAIN *final_domain = domain_interpolation_final (function, start_domain, val_type);
	  if (final_domain == NULL && TP_DOMAIN_TYPE (start_domain) != DB_TYPE_NULL
	      && !TP_IS_CHAR_TYPE (TP_DOMAIN_TYPE (start_domain)))
	    {
	      /* a typed value none of DOUBLE, DATETIME, TIME takes (a BIT, a LOB, a collection): as the aggregate's, the
	       * function is DOUBLE and the conversion of its argument raises the error (a CBRD-27583 specification
	       * change) */
	      return ER_ARG_CAN_NOT_BE_CASTED_TO_DESIRED_DOMAIN;
	    }
	  argument = final_domain != NULL ? final_domain
	    : TP_IS_CHAR_TYPE (TP_DOMAIN_TYPE (start_domain)) ? tp_domain_resolve_default (DB_TYPE_DOUBLE) :
	    start_domain;
	}
    }
  if (argument == NULL)
    {
      return ER_FAILED;
    }
  result->domain = argument;
  result->operand_domain[0] = argument;
  result->conv[0] = tp_value_find_converter (val_type, argument, DOMAIN_CONVERT_OPERAND);
  return NO_ERROR;
}

/*
 * domain_resolve_function - result types of the late-bound functions (pt_is_op_hv_late_bind) and the value copies
 *   return: NO_ERROR, or the error the function raises for this argument type
 *
 * The value-dependent ones take their type from their values (ADDTIME and STR_TO_DATE in string_opfunc.c); the
 * others have a fixed result type or the type of the argument they copy. fetch_peek_arith gives no
 * value for a NULL first argument, and for any NULL argument of ADDTIME, STR_TO_DATE, NEW_TIME, FROM_TZ and CONV.
 */
static int
domain_resolve_function (int opcode, const DOMAIN_OPERAND * operands, int n_operands,
			 const TP_DOMAIN * consumer_domain, RESOLVED_DOMAIN * result)
{
  DB_TYPE result_type = DB_TYPE_NULL;
  bool null_any = false;
  for (int i = 0; i < n_operands; i++)
    {
      null_any = null_any || domain_operand_type (&operands[i]) == DB_TYPE_NULL;
    }

  switch (opcode)
    {
    case T_ADDTIME:
    case T_STR_TO_DATE:
    case T_NEW_TIME:
    case T_FROM_TZ:
    case T_CONV:
      if (null_any)
	{
	  goto set_operands;
	}
      break;
    case T_TO_CHAR:
    case T_HEX:
    case T_ASCII:
    case T_BIT_LENGTH:
    case T_OCTET_LENGTH:
    case T_HOUR:
    case T_MINUTE:
    case T_SECOND:
    case T_TO_DATE:
    case T_TO_TIME:
    case T_TO_TIMESTAMP:
    case T_TO_TIMESTAMP_TZ:
    case T_TO_DATETIME:
    case T_TO_DATETIME_TZ:
      if (domain_operand_type (&operands[0]) == DB_TYPE_NULL)
	{
	  goto set_operands;
	}
      break;
    default:
      /* a copy takes its argument's domain, NULL included; any other operator is looked up below */
      break;
    }

  switch (opcode)
    {
    case T_ADDTIME:
      switch (domain_operand_type (&operands[0]))
	{
	case DB_TYPE_CHAR:
	case DB_TYPE_VARCHAR:
	  /* a value is typed before this (VARCHAR without a zone, DATETIMETZ with one); a string the compilation has
	   * no value for (a column, an expression) is VARCHAR, the manual's "date/time string" row */
	  result_type = DB_TYPE_VARCHAR;
	  break;
	case DB_TYPE_DATETIME:
	case DB_TYPE_TIMESTAMP:
	case DB_TYPE_DATE:
	  result_type = DB_TYPE_DATETIME;
	  break;
	case DB_TYPE_DATETIMELTZ:
	case DB_TYPE_TIMESTAMPLTZ:
	  result_type = DB_TYPE_DATETIMELTZ;
	  break;
	case DB_TYPE_DATETIMETZ:
	case DB_TYPE_TIMESTAMPTZ:
	  result_type = DB_TYPE_DATETIMETZ;
	  break;
	case DB_TYPE_TIME:
	  result_type = DB_TYPE_TIME;
	  break;
	default:
	  /* db_add_time gives no value under return_null_on_function_errors */
	  if (prm_get_bool_value (PRM_ID_RETURN_NULL_ON_FUNCTION_ERRORS))
	    {
	      goto set_operands;
	    }
	  return ER_QSTR_INVALID_DATA_TYPE;
	}
      break;

    case T_STR_TO_DATE:
      assert (n_operands >= 2);
      result_type = consumer_domain != NULL && TP_DOMAIN_TYPE (consumer_domain) != DB_TYPE_VARIABLE
	? TP_DOMAIN_TYPE (consumer_domain) : domain_operand_type (&operands[1]);
      if (result_type != DB_TYPE_TIME && result_type != DB_TYPE_DATE && result_type != DB_TYPE_DATETIME
	  && result_type != DB_TYPE_DATETIMETZ)
	{
	  return ER_OBJ_INVALID_ARGUMENTS;
	}
      break;

    case T_NEW_TIME:
      /* db_new_time converts DATETIME and TIME within their type */
      result_type = domain_operand_type (&operands[0]);
      if (result_type != DB_TYPE_DATETIME && result_type != DB_TYPE_TIME)
	{
	  return ER_QSTR_INVALID_DATA_TYPE;
	}
      break;

    case T_FROM_TZ:
      /* db_from_tz */
      if (domain_operand_type (&operands[0]) != DB_TYPE_DATETIME)
	{
	  return ER_QSTR_INVALID_DATA_TYPE;
	}
      result_type = DB_TYPE_DATETIMETZ;
      break;

    case T_TO_CHAR:
      /* db_to_char: numbers and dates print to VARCHAR, a string comes back as it is */
      result_type = domain_operand_type (&operands[0]);
      if (TP_IS_NUMERIC_TYPE (result_type) || TP_IS_DATE_OR_TIME_TYPE (result_type))
	{
	  result_type = DB_TYPE_VARCHAR;
	}
      else if (!TP_IS_CHAR_TYPE (result_type))
	{
	  return ER_QSTR_INVALID_DATA_TYPE;
	}
      break;

    case T_HEX:
    case T_CONV:
      /* db_hex, db_conv: db_make_string, a floating VARCHAR in LANG_SYS */
      result->domain = domain_character_domain (DB_TYPE_VARCHAR, DB_MAX_VARCHAR_PRECISION, LANG_SYS_COLLATION);
      if (result->domain == NULL)
	{
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
      goto copy_operands;

    case T_ASCII:
      /* db_ascii: db_make_short */
      result_type = DB_TYPE_SHORT;
      break;

    case T_BIT_LENGTH:
    case T_OCTET_LENGTH:
    case T_HOUR:
    case T_MINUTE:
    case T_SECOND:
      result_type = DB_TYPE_INTEGER;
      break;

    case T_TO_DATE:
      result_type = DB_TYPE_DATE;
      break;

    case T_TO_TIME:
      result_type = DB_TYPE_TIME;
      break;

    case T_TO_TIMESTAMP:
      result_type = DB_TYPE_TIMESTAMP;
      break;

    case T_TO_TIMESTAMP_TZ:
      result_type = DB_TYPE_TIMESTAMPTZ;
      break;

    case T_TO_DATETIME:
      result_type = DB_TYPE_DATETIME;
      break;

    case T_TO_DATETIME_TZ:
      result_type = DB_TYPE_DATETIMETZ;
      break;

    case T_DEFINE_VARIABLE:
      /* session_define_variable returns the value it stores: (name, value) */
      assert (n_operands == 2);
      result->domain = domain_operand_domain (&operands[1]);
      goto copy_operands;

    case T_PRIOR:
    case T_CONNECT_BY_ROOT:
    case T_QPRIOR:
      /* the argument's value in another row */
      result->domain = domain_operand_domain (&operands[0]);
      goto copy_operands;

    case T_CAST:
    case T_CAST_NOFAIL:
    case T_CAST_WRAP:
      /* the value is cast into the compiled target (fetch_peek_arith, tp_value_cast_internal): a target the compiler
       * left VARIABLE (the set operation's CAST(x AS uncertain) wrapper) casts no value - a NULL stays NULL and
       * any other argument fails (-181) - so the node holds no value */
      result->domain = consumer_domain != NULL && TP_DOMAIN_TYPE (consumer_domain) != DB_TYPE_VARIABLE
	? consumer_domain : &tp_Null_domain;
      goto copy_operands;

    default:
      /* a function the type rules do not know: the caller must not guess */
      return ER_QPROC_DOMAIN_UNRESOLVED;
    }

set_operands:
  result->domain = tp_domain_resolve_default (result_type);

copy_operands:
  /* the functions take their arguments as they are; a value-dependent argument keeps its value */
  for (int i = 0; i < n_operands && i < 3; i++)
    {
      result->operand_domain[i] = operands[i].domain;
      result->conv[i] = NULL;
    }
  result->domain = domain_variable_string_value (result->domain);
  return NO_ERROR;
}

/*
 * domain_resolve_list_column - a list column: its producer's domain (ALIAS); a set-operation or CTE column
 *   unifies its branches
 *   return: NO_ERROR, or ER_QPROC_INCOMPATIBLE_TYPES when the branches differ
 *
 * A branch without a value (a NULL, a NULL bind) takes the other's domain; one domain, or one variable string type,
 * keeps the first branch's. Two different domains are rejected before execution, and XASL generation gives a branch
 * column of NULLs the unified domain, so qfile_unify_types finds the branch lists agree.
 */
static int
domain_resolve_list_column (const DOMAIN_OPERAND * operands, int n_operands, RESOLVED_DOMAIN * result)
{
  const TP_DOMAIN *domain = NULL;
  for (int i = 0; i < n_operands; i++)
    {
      const TP_DOMAIN *branch = domain_operand_domain (&operands[i]);
      if (branch == NULL || TP_DOMAIN_TYPE (branch) == DB_TYPE_NULL)
	{
	  continue;
	}
      if (domain == NULL)
	{
	  domain = branch;
	}
      else if (branch != domain
	       && !(TP_DOMAIN_TYPE (branch) == TP_DOMAIN_TYPE (domain)
		    && ((pr_is_string_type (TP_DOMAIN_TYPE (domain)) && pr_is_variable_type (TP_DOMAIN_TYPE (domain)))
			|| TP_DOMAIN_TYPE (domain) == DB_TYPE_JSON)))
	{
	  return ER_QPROC_INCOMPATIBLE_TYPES;
	}
    }
  result->domain = result->operand_domain[0] = domain != NULL ? domain : &tp_Null_domain;
  return NO_ERROR;
}

/* tp_value_compare_with_error compares through tp_value_coerce, which refuses these pairs before it converts
 * (TP_IMPLICIT_COERCION_NOT_ALLOWED): a comparison's converter fails there as that coercion does, where the ASSIGN
 * converter would convert */
static bool
domain_implicit_coercion_refused (DB_TYPE source, DB_TYPE target)
{
  return tp_implicit_coercion_not_allowed (source, target);
}

/* The converter a comparison runs on a side: the ASSIGN converter (tp_value_coerce's on the pairs a
 * comparison reaches), failing what implicit coercion refuses. The unpack of a comparison term the compiler decided
 * (stx_build_term_compare) finds the same converter from the term's target. */
TP_VALUE_CONVERTER
domain_compare_converter (DB_TYPE source, const TP_DOMAIN * target)
{
  if (domain_implicit_coercion_refused (source, TP_DOMAIN_TYPE (target)))
    {
      /* the incompatible converter */
      return tp_value_find_converter (source, NULL, DOMAIN_CONVERT_ASSIGN);
    }
  return tp_value_find_converter (source, target, DOMAIN_CONVERT_ASSIGN);
}

bool
domain_fixes_values (const TP_DOMAIN * domain)
{
  return domain != NULL && TP_DOMAIN_TYPE (domain) != DB_TYPE_VARIABLE
    && (!TP_TYPE_HAS_COLLATION (TP_DOMAIN_TYPE (domain)) || TP_DOMAIN_COLLATION_FLAG (domain) == TP_DOMAIN_COLL_NORMAL);
}

void
domain_compare_key_of (const TP_DOMAIN * domain, DOMAIN_COMPARE_KEY * key)
{
  key->type = domain != NULL ? TP_DOMAIN_TYPE (domain) : DB_TYPE_NULL;
  const bool has_collation = domain != NULL && TP_TYPE_HAS_COLLATION (key->type);
  key->codeset = has_collation ? TP_DOMAIN_CODESET (domain) : -1;
  key->collation = has_collation ? TP_DOMAIN_COLLATION (domain) : -1;
}

void
domain_compare_key_collate (DOMAIN_COMPARE_KEY * key, const TP_DOMAIN * collate)
{
  if (collate != NULL && TP_TYPE_HAS_COLLATION (key->type))
    {
      key->codeset = TP_DOMAIN_CODESET (collate);
      key->collation = TP_DOMAIN_COLLATION (collate);
    }
}

/* tp_value_compare_with_error's outcome of a conversion that failed: the rank of the two sides' types at that point,
 * and -181 where the caller asks whether the values compare (tp_value_compare asks nothing and gets no error) */
static DB_VALUE_COMPARE_RESULT
domain_compare_conversion_failed (const DOMAIN_COMPARE * compare, bool first_converted, bool * can_compare)
{
  DB_TYPE type[2] = { (DB_TYPE) compare->source[0], (DB_TYPE) compare->source[1] };
  if (first_converted)
    {
      type[compare->first] = (DB_TYPE) compare->converted_first;
    }
  if (er_errid () == ER_OUT_OF_VIRTUAL_MEMORY)
    {
      if (can_compare != NULL)
	{
	  *can_compare = false;
	}
      return DB_UNK;
    }
  if (can_compare != NULL)
    {
      *can_compare = false;
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_TP_CANT_COERCE, 2, pr_type_name (type[0]), pr_type_name (type[1]));
    }
  return tp_more_general_type (type[0], type[1]) > 0 ? DB_GT : DB_LT;
}

/*
 * domain_compare_converted () - comparison method CONVERT: tp_value_compare_with_error's coercion with its converters
 *				 decided - the first side, then the other, then an ENUM's codeset for the string it
 *				 meets - and cmpval
 */
DB_VALUE_COMPARE_RESULT
domain_compare_converted (const DOMAIN_COMPARE * compare, const DB_VALUE * value1, const DB_VALUE * value2,
			  int total_order, bool * can_compare)
{
  const DB_VALUE *side[2] = { value1, value2 };
  DB_VALUE converted[2], codeset_value;
  int used = 0;			/* bit i: converted[i] holds a value, bit 2: codeset_value */
  DB_VALUE_COMPARE_RESULT result;
  /* a caller that does not ask whether the values compare takes the answer for an order */
  cubmem::no_refusal scope ((can_compare == NULL) ? SIZE_MAX : 0);

  for (int k = 0; k < 2; k++)
    {
      const int s = k == 0 ? compare->first : 1 - compare->first;
      if (compare->conv[s] == NULL)
	{
	  continue;
	}
      used |= 1 << s;
      if (tp_value_convert (compare->conv[s], compare->target[s], side[s], &converted[s]) != DOMAIN_COMPATIBLE)
	{
	  result = domain_compare_conversion_failed (compare, k == 1, can_compare);
	  goto end;
	}
      side[s] = &converted[s];
    }
  if (compare->codeset_side >= 0)
    {
      /* an ENUM compared as a string of another codeset: the other string is brought into the ENUM's */
      const DB_VALUE *text = side[compare->codeset_side];
      DB_DATA_STATUS data_status;
      used |= 4;
      db_value_domain_init (&codeset_value, DB_VALUE_DOMAIN_TYPE (text), DB_VALUE_PRECISION (text), 0);
      db_string_put_cs_and_collation (&codeset_value, lang_get_collation (compare->collation)->codeset,
				      compare->collation);
      if (db_char_string_coerce (text, &codeset_value, &data_status) != NO_ERROR)
	{
	  if (can_compare != NULL && er_errid () == ER_OUT_OF_VIRTUAL_MEMORY)
	    {
	      *can_compare = false;
	    }
	  result = DB_UNK;
	  goto end;
	}
      assert (data_status == DATA_STATUS_OK);
      side[compare->codeset_side] = &codeset_value;
    }
  result = compare->cmp->cmpval (side[0], side[1], compare->coercion, total_order, NULL, compare->collation);

end:
  if (used & 1)
    {
      pr_clear_value (&converted[0]);
    }
  if (used & 2)
    {
      pr_clear_value (&converted[1]);
    }
  if (used & 4)
    {
      pr_clear_value (&codeset_value);
    }
  return result;
}

/*
 * domain_key_values_identical () - CBRD-28060: whether two key values of a cache (memoize, the subquery cache, the
 *   query result cache) are identical, by the values' own types
 *   return: true if the two values are identical
 *   first(in), second(in): the two key values, or two elements of collection keys
 *
 * Behavior:
 *   Identical values are of one type, of one collation for a string, and alike in all a result can see. Two NULLs are
 *   identical.
 *
 * Method:
 *   - For some types cmpval ignores what a result can see (a string's case under a case-insensitive collation, a
 *     NUMERIC's scale), so those also compare by that part, or by their bytes or body text instead (a string, JSON).
 *   - A collection key compares element by element, each element as a key.
 *
 * Reason:
 *   Values of two types are not identical (a miss is safe), so a key of no compiled domain (the result cache's bound
 *   values) compares too.
 */
bool
domain_key_values_identical (const DB_VALUE * first, const DB_VALUE * second)
{
  if (DB_IS_NULL (first) || DB_IS_NULL (second))
    {
      return DB_IS_NULL (first) && DB_IS_NULL (second);
    }

  /* two types (1 and 1.0) compare equal but can give different results */
  const DB_TYPE type = DB_VALUE_DOMAIN_TYPE (first);
  if (DB_VALUE_DOMAIN_TYPE (second) != type)
    {
      return false;
    }

  const PR_TYPE *pr_type = pr_type_from_id (type);
  assert (pr_type != NULL);

  switch (type)
    {
    case DB_TYPE_CHAR:
    case DB_TYPE_VARCHAR:
      /* strings equal only under the collation ('A' and 'a') can give different results, e.g. ASCII (key) */
      return mht_compare_strings_are_identical (first, second) != 0;

    case DB_TYPE_BIT:
    case DB_TYPE_VARBIT:
      /* bit strings of one byte but two bit lengths (B'1' and B'10') compare equal but can give different results,
       * e.g. BIT_LENGTH (key) */
      if (db_get_string_length (first) != db_get_string_length (second))
	{
	  return false;
	}
      return pr_type->cmpval ((DB_VALUE *) first, (DB_VALUE *) second, 1, 1, NULL, 0) == DB_EQ;

    case DB_TYPE_TIMESTAMPTZ:
      /* one instant in two zones compares equal but can give different results, e.g. CAST (key AS VARCHAR)
       * (CBRD-27804) */
      if (db_get_timestamptz (first)->tz_id != db_get_timestamptz (second)->tz_id)
	{
	  return false;
	}
      return pr_type->cmpval ((DB_VALUE *) first, (DB_VALUE *) second, 1, 1, NULL, 0) == DB_EQ;

    case DB_TYPE_DATETIMETZ:
      /* the same as TIMESTAMPTZ */
      if (db_get_datetimetz (first)->tz_id != db_get_datetimetz (second)->tz_id)
	{
	  return false;
	}
      return pr_type->cmpval ((DB_VALUE *) first, (DB_VALUE *) second, 1, 1, NULL, 0) == DB_EQ;

    case DB_TYPE_FLOAT:
      /* -0.0 and 0.0, or -NaN and NaN, compare equal and hash alike (mht_hash_double ()), but can give different
       * results, e.g. key || '' */
      if (std::signbit (db_get_float (first)) != std::signbit (db_get_float (second)))
	{
	  return false;
	}
      return pr_type->cmpval ((DB_VALUE *) first, (DB_VALUE *) second, 1, 1, NULL, 0) == DB_EQ;

    case DB_TYPE_DOUBLE:
      /* the same as FLOAT */
      if (std::signbit (db_get_double (first)) != std::signbit (db_get_double (second)))
	{
	  return false;
	}
      return pr_type->cmpval ((DB_VALUE *) first, (DB_VALUE *) second, 1, 1, NULL, 0) == DB_EQ;

    case DB_TYPE_NUMERIC:
      {
	/* one number in two scales (1.0 and 1.00) compares equal but can give different results, e.g. key || ''; a
	 * float NUMERIC (of the default precision) keeps its scale in the value, a fixed one in its domain */
	if (db_get_numeric_scale (first, NULL) != db_get_numeric_scale (second, NULL))
	  {
	    return false;
	  }
	return pr_type->cmpval ((DB_VALUE *) first, (DB_VALUE *) second, 1, 1, NULL, 0) == DB_EQ;
      }

    case DB_TYPE_MONETARY:
      {
	/* one amount in two currencies ($1 and \1), or of two signs (-0 and 0, -NaN and NaN), compares equal but can
	 * give different results, e.g. key || '' */
	const DB_MONETARY *money[2] = { db_get_monetary (first), db_get_monetary (second) };
	if (money[0]->type != money[1]->type || std::signbit (money[0]->amount) != std::signbit (money[1]->amount))
	  {
	    return false;
	  }
	return pr_type->cmpval ((DB_VALUE *) first, (DB_VALUE *) second, 1, 1, NULL, 0) == DB_EQ;
      }

    case DB_TYPE_JSON:
      /* JSON values equal only as SQL values (1 and 1.0) can give different results, e.g. JSON_TYPE (key) */
      return mht_compare_jsons_are_identical (first, second) != 0;

    case DB_TYPE_ENUMERATION:
      /* cmpval compares an ENUM by its index alone, and the ENUMs of two value lists among a collection's element
       * domains share indexes: two labels of one index compare equal but can give different results */
      return (db_get_enum_short (first) == db_get_enum_short (second)
	      && db_get_enum_string_size (first) == db_get_enum_string_size (second)
	      && (db_get_enum_string_size (first) == 0
		  || memcmp (db_get_enum_string (first), db_get_enum_string (second),
			     db_get_enum_string_size (first)) == 0));

    case DB_TYPE_SET:
    case DB_TYPE_MULTISET:
    case DB_TYPE_SEQUENCE:
      /* element by element: elements a coercion finds equal ({1} and {1.0} of a SEQUENCE of no element domain) can give
       * different results, e.g. the collection itself */
      return domain_key_collections_identical (first, second);

    default:
      return pr_type->cmpval ((DB_VALUE *) first, (DB_VALUE *) second, 1, 1, NULL, 0) == DB_EQ;
    }
}

/*
 * domain_key_collections_identical () - CBRD-28060: whether two collection keys, or two element collections of them,
 *   are identical: of one size, and identical element by element (domain_key_values_identical ())
 *   return: true if the two collections are identical; false also for a collection whose elements cannot be read,
 *	     which only misses
 *   first(in), second(in): the two collection values
 */
static bool
domain_key_collections_identical (const DB_VALUE * first, const DB_VALUE * second)
{
  const DB_VALUE *values[2] = { first, second };
  COL *col[2];
  for (int i = 0; i < 2; i++)
    {
      if (set_get_setobj (db_get_set (values[i]), &col[i], 0) != NO_ERROR || col[i] == NULL)
	{
	  return false;
	}
    }
  if (col[0]->size != col[1]->size)
    {
      return false;
    }

  /* an unsorted collection's elements in another order are not identical here, which only misses */
  for (int i = 0; i < col[0]->size; i++)
    {
      DB_VALUE *element[2];
      if (setobj_get_element_ptr (col[0], i, &element[0]) != NO_ERROR
	  || setobj_get_element_ptr (col[1], i, &element[1]) != NO_ERROR)
	{
	  return false;
	}
      if (!domain_key_values_identical (element[0], element[1]))
	{
	  return false;
	}
    }
  return true;
}

DB_VALUE_COMPARE_RESULT
domain_compare_values (const DOMAIN_COMPARE * compare, const DB_VALUE * value1, const DB_VALUE * value2,
		       int total_order, bool * can_compare)
{
  switch (compare->method)
    {
    case DOMAIN_COMPARE_DIRECT:
      return compare->cmp->cmpval ((DB_VALUE *) value1, (DB_VALUE *) value2, compare->coercion, total_order, NULL,
				   compare->collation);
    case DOMAIN_COMPARE_CONVERT:
      return domain_compare_converted (compare, value1, value2, total_order, can_compare);
    case DOMAIN_COMPARE_RANK:
      /* types that do not compare as they are, without coercion: the answer is their rank */
      if (can_compare != NULL)
	{
	  *can_compare = false;
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_TP_CANT_COERCE, 2, pr_type_name ((DB_TYPE) compare->source[0]),
		  pr_type_name ((DB_TYPE) compare->source[1]));
	}
      return (DB_VALUE_COMPARE_RESULT) compare->rank;
    default:
      /* strings whose collations do not merge: -1150 at every row */
#if !defined (NDEBUG)
      if (compare->method != DOMAIN_COMPARE_COLLATIONS)
	{
	  fprintf (stderr, "planned comparison kernel: kernel=%d source=%d,%d values=%d,%d\n",
		   (int) compare->method, (int) compare->source[0], (int) compare->source[1],
		   (int) DB_VALUE_DOMAIN_TYPE (value1), (int) DB_VALUE_DOMAIN_TYPE (value2));
	}
#endif
      assert (compare->method == DOMAIN_COMPARE_COLLATIONS);
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QSTR_INCOMPATIBLE_COLLATIONS, 0);
      if (can_compare != NULL)
	{
	  *can_compare = false;
	}
      return DB_UNK;
    }
}

void
domain_compare_key_of_value (const DB_VALUE * value, DOMAIN_COMPARE_KEY * key)
{
  key->type = DB_VALUE_DOMAIN_TYPE (value);
  key->codeset = key->collation = -1;
  if (TP_IS_CHAR_TYPE (key->type))
    {
      key->codeset = db_get_string_codeset (value);
      key->collation = db_get_string_collation (value);
    }
  else if (key->type == DB_TYPE_ENUMERATION)
    {
      key->codeset = db_get_enum_codeset (value);
      key->collation = db_get_enum_collation (value);
    }
}

const TP_DOMAIN *
domain_value_domain (const DB_VALUE * value)
{
  const DB_TYPE type = DB_VALUE_DOMAIN_TYPE (value);
  const TP_DOMAIN *domain = NULL;
  switch (type)
    {
    case DB_TYPE_NULL:
    case DB_TYPE_INTEGER:
    case DB_TYPE_BIGINT:
    case DB_TYPE_FLOAT:
    case DB_TYPE_DOUBLE:
    case DB_TYPE_BFILE:
    case DB_TYPE_CFILE:
    case DB_TYPE_BLOB:
    case DB_TYPE_CLOB:
    case DB_TYPE_TIME:
    case DB_TYPE_TIMESTAMP:
    case DB_TYPE_TIMESTAMPTZ:
    case DB_TYPE_TIMESTAMPLTZ:
    case DB_TYPE_DATE:
    case DB_TYPE_DATETIME:
    case DB_TYPE_DATETIMETZ:
    case DB_TYPE_DATETIMELTZ:
    case DB_TYPE_MONETARY:
    case DB_TYPE_SHORT:
    case DB_TYPE_ENUMERATION:
      /* no parameters: the built-in domain (an ENUM value carries no element list) */
      domain = tp_domain_resolve_default (type);
      break;

    case DB_TYPE_CHAR:
    case DB_TYPE_VARCHAR:
    case DB_TYPE_BIT:
    case DB_TYPE_VARBIT:
      {
	/* the value's codeset, collation and precision, a variable string's floating one read as its maximum */
	const int codeset = db_get_string_codeset (value);
	int precision = db_value_precision (value);
	if (type == DB_TYPE_VARCHAR
	    && (precision == 0 || precision == TP_FLOATING_PRECISION_VALUE || precision > DB_MAX_VARCHAR_PRECISION))
	  {
	    precision = DB_MAX_VARCHAR_PRECISION;
	  }
	else if (type == DB_TYPE_VARBIT
		 && (precision == 0 || precision == TP_FLOATING_PRECISION_VALUE || precision > DB_MAX_VARBIT_PRECISION))
	  {
	    precision = DB_MAX_VARBIT_PRECISION;
	  }
	domain = tp_domain_find_charbit (type, codeset, db_get_string_collation (value), TP_DOMAIN_COLL_NORMAL,
					 precision, false);
	if (domain != NULL && TP_IS_CHAR_TYPE (type) && domain->codeset != codeset)
	  {
	    /* the cache matches a string's codeset as well, which tp_domain_find_charbit leaves out for a CHAR */
	    domain = NULL;
	  }
      }
      break;

    case DB_TYPE_NUMERIC:
      {
	/* a default precision or scale reads as NUMERIC's default */
	int precision = db_value_precision (value);
	int scale = db_value_scale (value);
	if (precision == DB_DEFAULT_PRECISION)
	  {
	    precision = DB_DEFAULT_NUMERIC_PRECISION;
	  }
	if (scale == DB_DEFAULT_SCALE)
	  {
	    scale = DB_DEFAULT_NUMERIC_SCALE;
	  }
	domain = tp_domain_find_numeric (DB_TYPE_NUMERIC, precision, scale, false);
      }
      break;

    default:
      /* a collection, a MIDXKEY, an OBJECT or OID, JSON: tp_domain_resolve_value reads the value itself */
      break;
    }
  if (domain == NULL)
    {
      /* not cached yet: tp_domain_resolve_value caches it */
      return tp_domain_resolve_value (value, NULL);
    }
#if !defined (NDEBUG)
  /* debug cross-check (optdebug): tp_domain_resolve_value finds the same cached domain */
  assert (domain == tp_domain_resolve_value (value, NULL));
#endif
  return domain;
}

const TP_DOMAIN *
domain_key_value_domain (const TP_DOMAIN * domain)
{
  return domain != NULL && TP_DOMAIN_TYPE (domain) == DB_TYPE_OBJECT ? tp_domain_resolve_default (DB_TYPE_OID) : domain;
}

const TP_DOMAIN *
domain_key_column (const TP_DOMAIN * key_type, int column)
{
  if (key_type == NULL || TP_DOMAIN_TYPE (key_type) != DB_TYPE_MIDXKEY)
    {
      return column == 0 ? key_type : NULL;
    }
  const TP_DOMAIN *domain = key_type->setdomain;
  for (; domain != NULL && column > 0; column--)
    {
      domain = domain->next;
    }
  return domain;
}

const TP_DOMAIN *
domain_in_key_direction (const TP_DOMAIN * domain, const TP_DOMAIN * column)
{
  if (domain == NULL || column == NULL || domain->is_desc == column->is_desc)
    {
      return domain;
    }
  TP_DOMAIN *copy = domain_copy_one (domain);
  if (copy == NULL)
    {
      return NULL;
    }
  copy->is_desc = column->is_desc;
  return tp_domain_cache (copy);
}

const TP_DOMAIN *
domain_ascending_key_type (const TP_DOMAIN * key_type)
{
  bool descending = false;
  const bool midxkey = TP_DOMAIN_TYPE (key_type) == DB_TYPE_MIDXKEY;
  for (const TP_DOMAIN * column = midxkey ? key_type->setdomain : key_type; column != NULL;
       column = midxkey ? column->next : NULL)
    {
      descending = descending || column->is_desc;
    }
  if (!descending)
    {
      return key_type;
    }
  if (!midxkey)
    {
      TP_DOMAIN *ascending = tp_domain_copy (key_type, false);
      if (ascending == NULL)
	{
	  return NULL;
	}
      ascending->is_desc = 0;
      return tp_domain_cache (ascending);
    }
  TP_DOMAIN *columns = tp_domain_copy (key_type->setdomain, false);
  if (columns == NULL)
    {
      return NULL;
    }
  for (TP_DOMAIN * column = columns; column != NULL; column = column->next)
    {
      column->is_desc = 0;
    }
  TP_DOMAIN *ascending = tp_domain_construct (DB_TYPE_MIDXKEY, NULL, key_type->precision, key_type->scale, columns);
  if (ascending == NULL)
    {
      while (columns != NULL)
	{
	  TP_DOMAIN *next = columns->next;
	  tp_domain_free (columns);
	  columns = next;
	}
      return NULL;
    }
  return tp_domain_cache (ascending);
}

TP_DOMAIN *
domain_copy_one (const TP_DOMAIN * domain)
{
  TP_DOMAIN one = *domain;
  one.next = NULL;
  return tp_domain_copy (&one, false);
}

/* Whether every value of type source converts into the column's domain without failure, rounding or change of order. */
bool
domain_key_converts_losslessly (DB_TYPE source, const TP_DOMAIN * column)
{
  const DB_TYPE target = TP_DOMAIN_TYPE (column);
  int integer_digits = 0;

  if (target == DB_TYPE_NUMERIC)
    {
      if (column->precision == DB_DEFAULT_NUMERIC_PRECISION)
	{
	  /* a float NUMERIC holds every integer */
	  integer_digits = DB_DEFAULT_NUMERIC_PRECISION;
	}
      else if (column->scale >= 0)
	{
	  /* a negative scale rounds the units of an integer, so it holds none exactly */
	  integer_digits = column->precision - column->scale;
	}
    }

  switch (source)
    {
    case DB_TYPE_SHORT:
      /* 16 bits: within the significands of FLOAT (24 bits) and DOUBLE (53 bits), and 5 decimal digits */
      return target == DB_TYPE_INTEGER || target == DB_TYPE_BIGINT || target == DB_TYPE_FLOAT
	|| target == DB_TYPE_DOUBLE || integer_digits >= 5;

    case DB_TYPE_INTEGER:
      /* 32 bits: within the significand of DOUBLE but not of FLOAT, and 10 decimal digits */
      return target == DB_TYPE_BIGINT || target == DB_TYPE_DOUBLE || integer_digits >= 10;

    case DB_TYPE_BIGINT:
      /* 64 bits: beyond the significands of FLOAT and DOUBLE, and 19 decimal digits */
      return integer_digits >= 19;

    case DB_TYPE_FLOAT:
      /* DOUBLE has a wider significand and exponent than FLOAT */
      return target == DB_TYPE_DOUBLE;

    case DB_TYPE_DATE:
    case DB_TYPE_TIMESTAMP:
      /* DATETIME spans the dates of both and holds their seconds: a DATE becomes its midnight, a TIMESTAMP its local
       * time, which repeats an hour at the end of daylight saving time */
      return target == DB_TYPE_DATETIME;

    case DB_TYPE_TIMESTAMPTZ:
      /* DATETIMETZ holds the instant and the time zone of a TIMESTAMPTZ */
      return target == DB_TYPE_DATETIMETZ;

    case DB_TYPE_TIMESTAMPLTZ:
      /* DATETIMELTZ holds the instant of a TIMESTAMPLTZ, both under the session time zone */
      return target == DB_TYPE_DATETIMELTZ;

    default:
      return false;
    }
}

DOMAIN_KEY_RULE
domain_key_rule (const TP_DOMAIN * element, const TP_DOMAIN * column, bool midxkey)
{
  const DB_TYPE type = TP_DOMAIN_TYPE (element);
  const DB_TYPE column_type = TP_DOMAIN_TYPE (column);
  if (type != column_type)
    {
      return domain_key_converts_losslessly (type, column) ? DOMAIN_KEY_CONVERT : DOMAIN_KEY_KEEP;
    }
  if (midxkey && (column_type == DB_TYPE_NUMERIC || column_type == DB_TYPE_CHAR || column_type == DB_TYPE_BIT))
    {
      /* the parameters too: precision and scale, length, collation */
      return tp_domain_match_ignore_order (column, element, TP_EXACT_MATCH) ? DOMAIN_KEY_INDEX : DOMAIN_KEY_KEEP;
    }
  return DOMAIN_KEY_INDEX;
}

bool
domain_key_compare_merges (const DOMAIN_COMPARE * compare, const TP_DOMAIN * index_column)
{
  const DB_TYPE type = TP_DOMAIN_TYPE (index_column);
  if (compare->method == DOMAIN_COMPARE_VALUES)
    {
      /* the values decide their conversion at the row */
      return true;
    }
  if (compare->conv[1] == NULL)
    {
      /* the index key compares as it is: a string under the comparison's collation */
      return TP_IS_CHAR_TYPE (type) && compare->collation != index_column->collation_id;
    }
  const DB_TYPE target = TP_DOMAIN_TYPE (compare->target[1]);
  if (TP_IS_CHAR_TYPE (type) && TP_IS_CHAR_TYPE (target))
    {
      return compare->collation != index_column->collation_id;
    }
  if (type == DB_TYPE_NUMERIC && target == DB_TYPE_DOUBLE)
    {
      /* a decimal of DBL_DIG digits or fewer is a double of its own, in its order */
      return index_column->precision > DBL_DIG;
    }
  return !domain_key_converts_losslessly (type, compare->target[1]);
}

void
domain_compare_mirror (const DOMAIN_COMPARE * compare, DOMAIN_COMPARE * mirrored)
{
  *mirrored = *compare;
  for (int side = 0; side < 2; side++)
    {
      mirrored->conv[side] = compare->conv[1 - side];
      mirrored->target[side] = compare->target[1 - side];
      mirrored->source[side] = compare->source[1 - side];
    }
  const bool converts = compare->conv[0] != NULL || compare->conv[1] != NULL;
  /* the side converted first stays the same side; with nothing converted, the first value's type */
  mirrored->first = converts ? (unsigned char) (1 - compare->first) : 0;
  mirrored->converted_first = converts ? compare->converted_first : mirrored->source[0];
  mirrored->rank = (signed char) -compare->rank;
  mirrored->codeset_side = compare->codeset_side >= 0 ? (signed char) (1 - compare->codeset_side) : -1;
  if (compare->cmp != NULL)
    {
      mirrored->cmp = domain_compare_cmp (mirrored);
    }
}

/* The collation a comparison of two keys compares the strings of type in: theirs when they share it, the common
 * collation of their codeset (LANG_RT_COMMON_COLL), or -1 for keys of two codesets; 0 when type is no string. */
static int
domain_compare_collation (DB_TYPE type, const DOMAIN_COMPARE_KEY * lhs, const DOMAIN_COMPARE_KEY * rhs)
{
  if (!TP_IS_CHAR_TYPE (type))
    {
      return 0;
    }
  if (lhs->collation == rhs->collation)
    {
      return lhs->collation;
    }
  if (lhs->codeset != rhs->codeset)
    {
      return -1;
    }
  int common;
  LANG_RT_COMMON_COLL (lhs->collation, rhs->collation, common);
  return common;
}

/*
 * domain_compute_comparison () - the comparison tp_value_compare_with_error makes between a value of each
 *   key, resolved before any row: the type pair comparison table's cells, and a comparison of keys the table has no row
 *   for (domain_resolve_comparison)
 *   return: NO_ERROR, or ER_OUT_OF_VIRTUAL_MEMORY when a target domain cannot be cached
 *
 * Method:
 *   - Follows od:tp_value_compare_with_error step by step:
 *       + the direction of tp_value_compare_common_domain (TO_DOUBLE converts the string first and the other side only
 *         after it)
 *       + the target a string or an ENUM keeps its codeset and collation in
 *       + the collation rule of its tail (equal collations, the ENUM's, LANG_RT_COMMON_COLL on one codeset, otherwise
 *         -1)
 *       + the type whose cmpval compares
 *   - A NULL key (a side whose values are NULL) and an OBJECT key keep tp_value_compare_with_error on the values:
 *       + NULL answers before any coercion
 *       + the server holds an object as its OID
 */
static int
domain_compute_comparison (const DOMAIN_COMPARE_KEY * lhs, const DOMAIN_COMPARE_KEY * rhs, DOMAIN_COMPARE * result)
{
  const DOMAIN_COMPARE_KEY *key[2] = { lhs, rhs };
  DB_TYPE after[2] = { lhs->type, rhs->type };
  int enum_side = -1;

  *result = DOMAIN_COMPARE
  {
  };
  result->codeset_side = -1;
  result->source[0] = (unsigned char) lhs->type;
  result->source[1] = (unsigned char) rhs->type;
  result->method = DOMAIN_COMPARE_DIRECT;
  result->coercion = 1;

  if (lhs->type == DB_TYPE_NULL || rhs->type == DB_TYPE_NULL)
    {
      /* its value is NULL, and the comparison answers NULL before it counts or coerces */
      result->method = DOMAIN_COMPARE_VALUES;
      return NO_ERROR;
    }
  if (lhs->type == DB_TYPE_OBJECT || rhs->type == DB_TYPE_OBJECT)
    {
      /* an OBJECT domain's values are OIDs on the server (and OID against OBJECT compares by OID on the client) */
      result->method = DOMAIN_COMPARE_OBJECT;
      return NO_ERROR;
    }
  if (lhs->type != rhs->type && !domain_compare_is_exact_number (lhs->type, rhs->type))
    {
      const TP_COMPARE_COERCION coercion = tp_value_compare_common_domain (lhs->type, rhs->type);
      const TP_DOMAIN *target = NULL;
      int side = 0;
      switch (coercion)
	{
	case TP_COMPARE_COERCE_NONE:
	  break;

	case TP_COMPARE_COERCE_TO_DOUBLE:
	  side = TP_IS_CHAR_TYPE (lhs->type) ? 0 : 1;
	  target = tp_domain_resolve_default (DB_TYPE_DOUBLE);
	  result->first = (unsigned char) side;
	  result->target[side] = target;
	  result->conv[side] = domain_compare_converter (key[side]->type, target);
	  if (key[1 - side]->type != DB_TYPE_DOUBLE)
	    {
	      result->target[1 - side] = target;
	      result->conv[1 - side] = domain_compare_converter (key[1 - side]->type, target);
	    }
	  after[0] = after[1] = DB_TYPE_DOUBLE;
	  break;

	case TP_COMPARE_COERCE_FIRST_TO_DATE:
	case TP_COMPARE_COERCE_SECOND_TO_DATE:
	  side = coercion == TP_COMPARE_COERCE_FIRST_TO_DATE ? 0 : 1;
	  target = tp_domain_resolve_default (key[1 - side]->type);
	  result->first = (unsigned char) side;
	  result->target[side] = target;
	  result->conv[side] = domain_compare_converter (key[side]->type, target);
	  after[side] = key[1 - side]->type;
	  break;

	case TP_COMPARE_COERCE_SECOND_TO_FIRST:
	case TP_COMPARE_COERCE_FIRST_TO_SECOND:
	  side = coercion == TP_COMPARE_COERCE_SECOND_TO_FIRST ? 1 : 0;
	  target = tp_domain_resolve_default (key[1 - side]->type);
	  if (TP_TYPE_HAS_COLLATION (key[side]->type) && TP_IS_CHAR_TYPE (key[1 - side]->type))
	    {
	      /* the coerced string or ENUM keeps its codeset and collation; an ENUM's collation is the comparison's */
	      target = domain_char_with_collation (key[1 - side]->type, key[side]->codeset, key[side]->collation);
	      if (key[side]->type == DB_TYPE_ENUMERATION)
		{
		  enum_side = side;
		}
	    }
	  if (target == NULL)
	    {
	      int error;
	      ASSERT_ERROR_AND_SET (error);
	      return error;
	    }
	  result->first = (unsigned char) side;
	  result->target[side] = target;
	  result->conv[side] = domain_compare_converter (key[side]->type, target);
	  after[side] = key[1 - side]->type;
	  break;
	}
    }
  result->converted_first = (unsigned char) after[result->first];

  /* the tail on the converted values: the first side's cmpval under the comparison's collation */
  result->cmp = domain_compare_cmp (result);
  if (enum_side >= 0 && key[0]->collation != key[1]->collation)
    {
      /* both sides compare as strings of the ENUM's collation */
      assert (TP_IS_CHAR_TYPE (after[0]));
      const int codeset = lang_get_collation (key[enum_side]->collation)->codeset;
      result->collation = key[enum_side]->collation;
      result->codeset_side = key[0]->codeset != codeset ? 0 : key[1]->codeset != codeset ? 1 : -1;
    }
  else
    {
      result->collation = domain_compare_collation (after[0], key[0], key[1]);
    }

  /* the collations are checked on the coerced values: a conversion implicit coercion refuses fails before that,
   * into a string type too (its outcome, not -1150) */
  bool refused = false;
  for (int side = 0; side < 2; side++)
    {
      refused = refused || (result->conv[side] != NULL
			    && domain_implicit_coercion_refused (key[side]->type,
								 TP_DOMAIN_TYPE (result->target[side])));
    }
  if (result->collation == -1 && !refused)
    {
      result->method = DOMAIN_COMPARE_COLLATIONS;
    }
  else if (result->conv[0] != NULL || result->conv[1] != NULL || result->codeset_side >= 0)
    {
      result->method = DOMAIN_COMPARE_CONVERT;
    }
  return NO_ERROR;
}

/* The element types the type pair comparison table covers, by DB_TYPE, and the collation ids it tells apart. */
#define DOMAIN_ELEMENT_TYPES (DB_TYPE_LAST + 1)
#define DOMAIN_ELEMENT_COLLATIONS 256
static_assert (DOMAIN_ELEMENT_COLLATIONS == LANG_MAX_COLLATIONS, "type pair comparison table collations");

/* A type a collection element can have as a value: NULL answers before any comparison, and the national character
 * types have no values (the parser takes NCHAR for CHAR). */
static bool
domain_element_type (int type)
{
  switch (type)
    {
    case DB_TYPE_INTEGER:
    case DB_TYPE_FLOAT:
    case DB_TYPE_DOUBLE:
    case DB_TYPE_VARCHAR:
    case DB_TYPE_OBJECT:
    case DB_TYPE_SET:
    case DB_TYPE_MULTISET:
    case DB_TYPE_SEQUENCE:
    case DB_TYPE_ELO:
    case DB_TYPE_TIME:
    case DB_TYPE_TIMESTAMP:
    case DB_TYPE_DATE:
    case DB_TYPE_MONETARY:
    case DB_TYPE_SHORT:
    case DB_TYPE_VOBJ:
    case DB_TYPE_OID:
    case DB_TYPE_NUMERIC:
    case DB_TYPE_BIT:
    case DB_TYPE_VARBIT:
    case DB_TYPE_CHAR:
    case DB_TYPE_BIGINT:
    case DB_TYPE_DATETIME:
    case DB_TYPE_BFILE:
    case DB_TYPE_CFILE:
    case DB_TYPE_BLOB:
    case DB_TYPE_CLOB:
    case DB_TYPE_ENUMERATION:
    case DB_TYPE_TIMESTAMPTZ:
    case DB_TYPE_TIMESTAMPLTZ:
    case DB_TYPE_DATETIMETZ:
    case DB_TYPE_DATETIMELTZ:
    case DB_TYPE_JSON:
      return true;
    default:
      return false;
    }
}

/* A collation a value can carry: a registered one (an id nothing registered holds ISO binary's placeholder). */
static bool
domain_collation_registered (int collation)
{
  const LANG_COLLATION *lang_coll = lang_get_collation (collation);
  return lang_coll != NULL && lang_coll->coll.coll_id == collation;
}

void
domain_resolve_comparison_uncoerced (const DOMAIN_COMPARE_KEY * lhs, const DOMAIN_COMPARE_KEY * rhs,
				     DOMAIN_COMPARE * result)
{
  *result = DOMAIN_COMPARE
  {
  };
  result->codeset_side = -1;
  result->source[0] = (unsigned char) lhs->type;
  result->source[1] = (unsigned char) rhs->type;
  result->coercion = 0;

  if (lhs->type == DB_TYPE_NULL || rhs->type == DB_TYPE_NULL)
    {
      /* its value is NULL, and the comparison answers NULL first */
      result->method = DOMAIN_COMPARE_VALUES;
      return;
    }
  if (lhs->type == DB_TYPE_OBJECT || rhs->type == DB_TYPE_OBJECT)
    {
      /* an OBJECT's values are OIDs on the server (and OID against OBJECT compares by OID on the client) */
      result->method = DOMAIN_COMPARE_OBJECT;
      return;
    }
  if (lhs->type != rhs->type && !(TP_IS_CHAR_TYPE (lhs->type) && TP_IS_CHAR_TYPE (rhs->type)))
    {
      /* od:tp_value_compare_with_error without coercion: types that do not compare as they are answer by their rank */
      result->method = DOMAIN_COMPARE_RANK;
      result->rank = (signed char) (tp_more_general_type (lhs->type, rhs->type) > 0 ? DB_GT : DB_LT);
      return;
    }
  /* the first value's cmpval under the collation of the tail, as with coercion when nothing is converted */
  result->method = DOMAIN_COMPARE_DIRECT;
  result->cmp = pr_type_from_id (lhs->type);
  result->collation = domain_compare_collation (lhs->type, lhs, rhs);
  if (result->collation == -1)
    {
      result->method = DOMAIN_COMPARE_COLLATIONS;
    }
}

/*
 * The key pair table: the comparison of every pair of keys a value can have - an element type
 * (domain_element_type) and, for a string or an ENUM, a registered collation - with coercion and without. A pair's
 * entry indexes a pool of the distinct resolutions: most pairs share one (a string's collation does not change how it
 * compares with a number). Its entries depend on no value and no plan, so it is made once - at server boot
 * (domain_type_pair_table_init), or by the first comparison that finds none - and freed before the type
 * module whose cached domains its string targets are (domain_type_pair_table_final).
 */
struct DOMAIN_TYPE_PAIR_TABLE
{
  short first[DOMAIN_ELEMENT_TYPES];	/* a type's key, a string or ENUM type's first; -1: no element type */
  short ordinal[DOMAIN_ELEMENT_COLLATIONS];	/* a registered collation's key among its type's; -1 */
  int n_keys;
  int *entry[2];		/* [coercion][key1 * n_keys + key2]: the pair's resolution in pool; the diagonal is a
				 * key against itself, which an item's row (domain_compare_key_row) reads */
  DOMAIN_COMPARE *pool;
  int n_pool;
};

/* *INDENT-OFF* */
static std::atomic<DOMAIN_TYPE_PAIR_TABLE *> domain_Key_pairs (NULL);
static std::mutex domain_Key_pairs_mutex;
/* *INDENT-ON* */

bool
domain_compare_equal (const DOMAIN_COMPARE * a, const DOMAIN_COMPARE * b)
{
  return a->method == b->method && a->first == b->first && a->source[0] == b->source[0]
    && a->source[1] == b->source[1] && a->converted_first == b->converted_first
    && a->coercion == b->coercion && a->rank == b->rank && a->collation == b->collation
    && a->codeset_side == b->codeset_side && a->cmp == b->cmp && a->conv[0] == b->conv[0] && a->conv[1] == b->conv[1]
    && a->target[0] == b->target[0] && a->target[1] == b->target[1] && a->operator_functions == b->operator_functions;
}

static void
domain_key_pairs_free (DOMAIN_TYPE_PAIR_TABLE * pairs)
{
  if (pairs != NULL)
    {
      shmem_free (pairs->entry[0]);
      shmem_free (pairs->entry[1]);
      shmem_free (pairs->pool);
      shmem_free (pairs);
    }
}

/* The table itself: NULL when it cannot be made (no memory). */
static DOMAIN_TYPE_PAIR_TABLE *
domain_key_pairs_make (void)
{
  DOMAIN_TYPE_PAIR_TABLE *pairs =
    (DOMAIN_TYPE_PAIR_TABLE *) shmem_calloc_unlimited (SHMEM_ID_DOMAIN_CACHE, 1, sizeof (*pairs));
  if (pairs == NULL)
    {
      return NULL;
    }
  int collation_of[DOMAIN_ELEMENT_COLLATIONS];
  int n_collations = 0;
  for (int c = 0; c < DOMAIN_ELEMENT_COLLATIONS; c++)
    {
      pairs->ordinal[c] = -1;
      if (domain_collation_registered (c))
	{
	  pairs->ordinal[c] = (short) n_collations;
	  collation_of[n_collations++] = c;
	}
    }
  for (int t = 0; t < DOMAIN_ELEMENT_TYPES; t++)
    {
      pairs->first[t] = -1;
      if (domain_element_type (t))
	{
	  pairs->first[t] = (short) pairs->n_keys;
	  pairs->n_keys += TP_TYPE_HAS_COLLATION (t) ? n_collations : 1;
	}
    }
  const int n = pairs->n_keys;
  DOMAIN_COMPARE_KEY *keys = (DOMAIN_COMPARE_KEY *) shmem_alloc_unlimited (SHMEM_ID_DOMAIN_CACHE, sizeof (*keys) * n);
  pairs->entry[0] = (int *) shmem_alloc_unlimited (SHMEM_ID_DOMAIN_CACHE, sizeof (int) * n * n);
  pairs->entry[1] = (int *) shmem_alloc_unlimited (SHMEM_ID_DOMAIN_CACHE, sizeof (int) * n * n);
  pairs->pool = (DOMAIN_COMPARE *) shmem_alloc_unlimited (SHMEM_ID_DOMAIN_CACHE, sizeof (DOMAIN_COMPARE) * 2 * n * n);
  bool ok = keys != NULL && pairs->entry[0] != NULL && pairs->entry[1] != NULL && pairs->pool != NULL;
  for (int t = 0; ok && t < DOMAIN_ELEMENT_TYPES; t++)
    {
      for (int o = 0; pairs->first[t] >= 0 && o < (TP_TYPE_HAS_COLLATION (t) ? n_collations : 1); o++)
	{
	  DOMAIN_COMPARE_KEY *key = &keys[pairs->first[t] + o];
	  key->type = (DB_TYPE) t;
	  key->codeset = key->collation = -1;
	  if (TP_TYPE_HAS_COLLATION (t))
	    {
	      key->collation = collation_of[o];
	      key->codeset = lang_get_collation (key->collation)->codeset;
	    }
	}
    }
  /* type pair by type pair, so the resolutions of one pair are contiguous in the pool and a key pair looks for its
   * resolution only among its type pair's */
  for (int mode = 0; ok && mode < 2; mode++)
    {
      for (int t1 = 0; ok && t1 < DOMAIN_ELEMENT_TYPES; t1++)
	{
	  for (int t2 = 0; ok && pairs->first[t1] >= 0 && t2 < DOMAIN_ELEMENT_TYPES; t2++)
	    {
	      if (pairs->first[t2] < 0)
		{
		  continue;
		}
	      const int pair_first = pairs->n_pool;
	      const int n1 = TP_TYPE_HAS_COLLATION (t1) ? n_collations : 1;
	      const int n2 = TP_TYPE_HAS_COLLATION (t2) ? n_collations : 1;
	      for (int i = pairs->first[t1]; ok && i < pairs->first[t1] + n1; i++)
		{
		  for (int j = pairs->first[t2]; ok && j < pairs->first[t2] + n2; j++)
		    {
		      int *entry = &pairs->entry[mode][i * n + j];
		      *entry = -1;
		      DOMAIN_COMPARE resolved_domain;
		      if (mode == 1)
			{
			  ok = domain_compute_comparison (&keys[i], &keys[j], &resolved_domain) == NO_ERROR;
			}
		      else
			{
			  domain_resolve_comparison_uncoerced (&keys[i], &keys[j], &resolved_domain);
			}
		      for (int p = pair_first; ok && p < pairs->n_pool && *entry < 0; p++)
			{
			  if (domain_compare_equal (&pairs->pool[p], &resolved_domain))
			    {
			      *entry = p;
			    }
			}
		      if (ok && *entry < 0)
			{
			  pairs->pool[pairs->n_pool] = resolved_domain;
			  *entry = pairs->n_pool++;
			}
		    }
		}
	    }
	}
    }
  shmem_free (keys);
  if (!ok)
    {
      domain_key_pairs_free (pairs);
      return NULL;
    }
  DOMAIN_COMPARE *pool = (DOMAIN_COMPARE *) shmem_realloc_unlimited (SHMEM_ID_DOMAIN_CACHE, pairs->pool,
								     sizeof (DOMAIN_COMPARE) * pairs->n_pool);
  if (pool != NULL)
    {
      pairs->pool = pool;
    }
  return pairs;
}

/* The table: the boot made it; the first comparison that finds none makes it here. */
static const DOMAIN_TYPE_PAIR_TABLE *
domain_key_pairs (void)
{
  DOMAIN_TYPE_PAIR_TABLE *pairs = domain_Key_pairs.load (std::memory_order_acquire);
  if (pairs == NULL)
    {
      std::lock_guard < std::mutex > lock (domain_Key_pairs_mutex);
      pairs = domain_Key_pairs.load (std::memory_order_relaxed);
      if (pairs == NULL)
	{
	  pairs = domain_key_pairs_make ();
	  domain_Key_pairs.store (pairs, std::memory_order_release);
	}
    }
  return pairs;
}

void
domain_type_pair_table_init (void)
{
  /* a table the boot cannot make is left to the first comparison, as before */
  (void) domain_key_pairs ();
}

void
domain_type_pair_table_final (void)
{
  std::lock_guard < std::mutex > lock (domain_Key_pairs_mutex);
  domain_key_pairs_free (domain_Key_pairs.exchange (NULL));
}

int
domain_unresolved_error (int index, DB_TYPE type)
{
  assert (false);
  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_DOMAIN_UNRESOLVED, 4, "execute", "", index, pr_type_name (type));
  return ER_QPROC_DOMAIN_UNRESOLVED;
}

/* A key's row and column in the table; -1 for a key no value of an element type carries. */
static inline int
domain_key_pair_index (const DOMAIN_TYPE_PAIR_TABLE * pairs, const DOMAIN_COMPARE_KEY * key)
{
  const int first = key->type >= 0 && key->type < DOMAIN_ELEMENT_TYPES ? pairs->first[key->type] : -1;
  if (first < 0 || !TP_TYPE_HAS_COLLATION (key->type))
    {
      return first;
    }
  const int ordinal = key->collation >= 0 && key->collation < DOMAIN_ELEMENT_COLLATIONS
    ? pairs->ordinal[key->collation] : -1;
  return ordinal >= 0 ? first + ordinal : -1;
}

/* A key's row and column in the table when it is one of the table's keys exactly: a string or ENUM key whose codeset
 * is its collation's, as the table's keys have it; -1 otherwise. The codesets resolve a coerced string's target and
 * whether two collations merge, so a comparison resolved for its keys copies the table's cell only then. */
static int
domain_key_pair_index_exact (const DOMAIN_TYPE_PAIR_TABLE * pairs, const DOMAIN_COMPARE_KEY * key)
{
  const int index = domain_key_pair_index (pairs, key);
  if (index >= 0 && TP_TYPE_HAS_COLLATION (key->type) && key->codeset != lang_get_collation (key->collation)->codeset)
    {
      return -1;
    }
  return index;
}

int
domain_decide_comparison (const TP_DOMAIN * const domain[2], DOMAIN_COMPARE * decided, bool * by_type)
{
  DOMAIN_COMPARE_KEY key[2];
  *by_type = true;
  for (int side = 0; side < 2 && *by_type; side++)
    {
      /* LEAVE takes the value's collation, ENFORCE leaves a non-string value as it is */
      *by_type = domain[side] != NULL && TP_DOMAIN_TYPE (domain[side]) != DB_TYPE_VARIABLE
	&& domain[side]->collation_flag == TP_DOMAIN_COLL_NORMAL;
      if (*by_type)
	{
	  /* an OBJECT's values are OIDs on the server */
	  domain_compare_key_of (domain_key_value_domain (domain[side]), &key[side]);
	}
    }
  if (!*by_type)
    {
      *decided = DOMAIN_COMPARE
      {
      };
      decided->method = DOMAIN_COMPARE_VALUES;
      decided->codeset_side = -1;
      return NO_ERROR;
    }
  return domain_resolve_comparison (&key[0], &key[1], decided);
}

/*
 * domain_decide_hash_join_key () - CBRD-27583: decide a hash join's key column pair from the two inputs' column
 *   domains, in the compiler (xts_pack_hash_probe_keys ())
 *   return: NO_ERROR or ER_OUT_OF_VIRTUAL_MEMORY
 *   outer(in), inner(in): the outer and the inner input's key column domains
 *   common(out): the domain a pair of two hash types converts to; NULL for a key compared in its own domains
 *   conv_kind(out): per side, one of the DOMAIN_HASH_KEY_ values (domain_rules.h)
 *   compare(out): the comparison of the two values
 *
 * Behavior:
 *   The decision holds:
 *     - the domain both values are hashed and compared in: a pair of one hash type (domain_hash_type ()) is hashed as
 *       it is, a pair of two hash types in their common domain
 *     - each side's conversion into that domain
 *     - the comparison of the two values: tp_value_compare without coercion, or with coercion for keys of two types and
 *       for JSON and collection keys, whose contents the join term's comparison coerces
 *
 * Steps:
 *   Step 1: the domain each side is hashed in, which its comparison key takes.
 *   Step 2: the comparison of the two keys, with coercion where they need it.
 */
int
domain_decide_hash_join_key (const TP_DOMAIN * outer, const TP_DOMAIN * inner, const TP_DOMAIN ** common,
			     int conv_kind[2], DOMAIN_COMPARE * compare)
{
  const DB_TYPE outer_type = TP_DOMAIN_TYPE (outer);
  const DB_TYPE inner_type = TP_DOMAIN_TYPE (inner);
  DOMAIN_COMPARE_KEY key[2];

  /* Step 1: the domain each side is hashed in, which its comparison key takes */
  if (domain_hash_type (outer_type) == domain_hash_type (inner_type))
    {
      /* one hash type: hashed as they are, whatever their precision and scale. A conversion would pad a BIT to the
       * longer length and make equal what the comparison tells apart: X'01' as BIT(16) is X'0100'.
       *
       * Strings of two collations do not reach here: type checking casts one side to the other's collation. */
      *common = NULL;
      conv_kind[0] = conv_kind[1] = DOMAIN_HASH_KEY_AS_IS;
      domain_compare_key_of (outer, &key[0]);
      domain_compare_key_of (inner, &key[1]);
    }
  else
    {
      /* two hash types: hashed in the common domain, into which a side of another domain is converted */
      const int error = domain_resolve_hash_key (outer, inner, common);
      if (error != NO_ERROR)
	{
	  return error;
	}

      const TP_DOMAIN *domain[2] = { outer, inner };
      for (int side = 0; side < 2; side++)
	{
	  conv_kind[side] = DOMAIN_HASH_KEY_AS_IS;
	  if (*common != domain[side])
	    {
	      /* a JSON value converts by its scalar (tp_value_coerce), so it is coerced at the row; XASL generation
	       * gives every other key a domain of its collation */
	      assert (TP_DOMAIN_COLLATION_FLAG (*common) == TP_DOMAIN_COLL_NORMAL);
	      conv_kind[side] =
		(TP_DOMAIN_TYPE (domain[side]) == DB_TYPE_JSON) ? DOMAIN_HASH_KEY_COERCED : DOMAIN_HASH_KEY_CONVERTED;
	    }
	  domain_compare_key_of (*common, &key[side]);
	}
    }

  /* Step 2: the comparison of the two keys, with coercion where they need it:
   *   - keys of two types
   *   - keys of a type whose cmpval coerces what it holds only when asked to (a JSON value's scalar, a collection's
   *     elements: JSON 1 = 1.0, {1} = {1.0}) */
  if (key[0].type != key[1].type || key[0].type == DB_TYPE_JSON || TP_IS_SET_TYPE (key[0].type))
    {
      return domain_resolve_comparison (&key[0], &key[1], compare);
    }
  domain_resolve_comparison_uncoerced (&key[0], &key[1], compare);
  return NO_ERROR;
}

int
domain_resolve_comparison (const DOMAIN_COMPARE_KEY * lhs, const DOMAIN_COMPARE_KEY * rhs, DOMAIN_COMPARE * result)
{
  const DOMAIN_TYPE_PAIR_TABLE *pairs = domain_key_pairs ();
  const int row = (pairs != NULL) ? domain_key_pair_index_exact (pairs, lhs) : -1;
  const int column = (pairs != NULL) ? domain_key_pair_index_exact (pairs, rhs) : -1;
  if (row < 0 || column < 0)
    {
      /* a key the table has no row for, or no table (no memory): the same computation the table's cells come from */
      return domain_compute_comparison (lhs, rhs, result);
    }
  *result = pairs->pool[pairs->entry[1][row * pairs->n_keys + column]];
  return NO_ERROR;
}

/*
 * domain_resolve_hash_key () - the domain in which a key column pair of two hash types (domain_hash_type ()) hashes,
 *   so that the values the pair's comparison finds equal hash alike
 *   return: NO_ERROR or ER_OUT_OF_VIRTUAL_MEMORY
 *   first(in), second(in): the two key columns' domains
 *   common(out): first or second where it has that type, precision and scale, else a cached domain; NULL on an error
 *
 * Behavior:
 *   The domain is of the type the pair's comparison converts both sides to (domain_resolve_comparison ()), with a
 *   precision and scale that hold both columns' values:
 *     - a NUMERIC: the integral digits and the scale of both, the float NUMERIC past 38 digits (CBRD-27575)
 *     - a string or a bit string: the length that holds both
 *     - a collection: the untyped collection of that type, its elements in their own domains, as the comparison
 *       converts it (tp_set_compare ())
 *     - a type of fixed precision: as the side of that type has it
 *
 * Steps:
 *   Step 1: the type the comparison converts both sides to.
 *   Step 2: a type of neither side (a string against a number of another type): the default DOUBLE domain.
 *   Step 3: the precision and scale that hold both sides' values.
 *   Step 4: the side of that type where it has them, else a cached copy of it with them.
 */
int
domain_resolve_hash_key (const TP_DOMAIN * first, const TP_DOMAIN * second, const TP_DOMAIN ** common)
{
  *common = NULL;

  const DB_TYPE first_type = TP_DOMAIN_TYPE (first);
  const DB_TYPE second_type = TP_DOMAIN_TYPE (second);

  /* the callers take a pair of one hash type as it is */
  assert (domain_hash_type (first_type) != domain_hash_type (second_type));

  /* a NULL-typed side takes the other side's domain, as a hash join's key column does (domain_list_column_joined ()):
   * it has no value that matches a row, and its comparison converts neither side (no cmpval).
   *
   * A hash list scan gets one from a NULL host variable under arithmetic (a.i + ? = b.i executed with NULL against
   * INTEGER). */
  if (first_type == DB_TYPE_NULL || second_type == DB_TYPE_NULL)
    {
      *common = (first_type == DB_TYPE_NULL) ? second : first;
      return NO_ERROR;
    }

  /* Step 1: the type the comparison converts both sides to */
  DOMAIN_COMPARE_KEY key[2];
  domain_compare_key_of (first, &key[0]);
  domain_compare_key_of (second, &key[1]);
  DOMAIN_COMPARE compare;
  const int error = domain_resolve_comparison (&key[0], &key[1], &compare);
  if (error != NO_ERROR)
    {
      return error;
    }

  /* the comparison converts one side (a DATE to a DATETIME) or both (a string and an INTEGER to DOUBLE), and both
   * compare as values of the cmpval's type, so they hash alike in it.
   *
   * No pair here compares as it is: every such pair (one type, CHAR and VARCHAR, an integer and a NUMERIC) is of one
   * hash type, which the callers take as it is. */
  assert (compare.conv[0] != NULL || compare.conv[1] != NULL);
  const DB_TYPE compare_type = compare.cmp->get_id ();

  /* Step 2: a type of neither side: a string against a number of another type, both converted to DOUBLE, whose default
   * domain holds every value of either; any other pair converts to one side's type (Step 3) */
  if (compare_type != first_type && compare_type != second_type)
    {
      assert (compare_type == DB_TYPE_DOUBLE);
      *common = tp_domain_resolve_default (compare_type);
      return NO_ERROR;
    }

  /* Step 3: the precision and scale that hold both sides' values. A side the comparison converts holds its values in
   * its target domain: its own precision is not in the compare type's units (an ENUM's, against a string) */
  const TP_DOMAIN *compare_domain[2] = { (compare.conv[0] != NULL) ? compare.target[0] : first,
    (compare.conv[1] != NULL) ? compare.target[1] : second
  };
  /* both are of the compare type, so their precisions and scales are of its units */
  assert (TP_DOMAIN_TYPE (compare_domain[0]) == compare_type && TP_DOMAIN_TYPE (compare_domain[1]) == compare_type);

  /* the side of that type, which the comparison does not convert */
  const TP_DOMAIN *base_domain = (compare_type == first_type) ? first : second;
  int precision, scale = 0;
  switch (compare_type)
    {
    case DB_TYPE_NUMERIC:
      /* the integral digits and the scale that hold both sides' values, the float NUMERIC past 38 digits; a float
       * NUMERIC side (precision 40, its scale in each value) has 40 integral digits and so gives the float NUMERIC */
      if (compare_domain[0]->precision == TP_FLOATING_PRECISION_VALUE
	  || compare_domain[1]->precision == TP_FLOATING_PRECISION_VALUE)
	{
	  precision = TP_FLOATING_PRECISION_VALUE;
	}
      else
	{
	  scale = MAX (compare_domain[0]->scale, compare_domain[1]->scale);
	  precision =
	    MAX (compare_domain[0]->precision - compare_domain[0]->scale,
		 compare_domain[1]->precision - compare_domain[1]->scale) + scale;
	  if (precision > DB_MAX_FIXED_NUMERIC_PRECISION)
	    {
	      precision = DB_DEFAULT_NUMERIC_PRECISION;
	      scale = DB_DEFAULT_NUMERIC_SCALE;
	    }
	}
      break;

    case DB_TYPE_CHAR:
    case DB_TYPE_VARCHAR:
    case DB_TYPE_BIT:
    case DB_TYPE_VARBIT:
      /* the length that holds both sides' values */
      if (compare_domain[0]->precision == TP_FLOATING_PRECISION_VALUE
	  || compare_domain[1]->precision == TP_FLOATING_PRECISION_VALUE)
	{
	  precision = TP_FLOATING_PRECISION_VALUE;
	}
      else
	{
	  precision = MAX (compare_domain[0]->precision, compare_domain[1]->precision);
	}
      break;

    case DB_TYPE_SET:
    case DB_TYPE_MULTISET:
    case DB_TYPE_SEQUENCE:
      /* a collection: the untyped collection of that type, which holds both sides' elements as they are, since the
       * comparison converts only the collection type and coerces the elements as it compares them (tp_set_compare ());
       * the callers take only elements that hash alike as they are */
      assert (domain_hashable_collections (first, second));
      *common = tp_domain_resolve_default (compare_type);
      return NO_ERROR;

    default:
      /* a type of fixed precision: the side of that type as it is */
      *common = base_domain;
      return NO_ERROR;
    }

  /* Step 4: the side of that type where it has them, which the hash join then hashes as it is
   * (domain_decide_hash_join_key () compares the pointers), else a cached copy of it with them */
  if (precision == base_domain->precision && scale == base_domain->scale)
    {
      *common = base_domain;
      return NO_ERROR;
    }
  TP_DOMAIN *copy = tp_domain_copy (base_domain, false);
  if (copy == NULL)
    {
      assert_release_error (er_errid () != NO_ERROR);
      return er_errid ();
    }
  copy->precision = precision;
  copy->scale = scale;
  *common = tp_domain_cache (copy);
  return NO_ERROR;
}

/*
 * domain_hashable_resolve () - CBRD-28060: the domain in which two domains' values hash alike whenever their comparison
 *   finds them equal: none (as they are) or the common domain both convert to
 *   return: true for:
 *	       - a pair domain_hashable () takes
 *	       - two collection types whose elements domain_hashable_collections () takes, in the untyped collection of
 *		 the type the comparison converts both to
 *	       - two other hash types (domain_hash_type ()) whose common domain (domain_resolve_hash_key ()) it takes
 *	     false for any other pair, a collection against another type among them
 *   first(in), second(in): the two domains
 *   common(out): NULL to hash the values as they are, or for a false return; else the domain both convert to
 *
 * Reason:
 *   - A hash gives a wrong result only when two values the comparison finds equal hash to different buckets, so they
 *     never meet:
 *       + values of two types the comparison coerces
 *       + strings of two collations
 *       + ENUMs of two value lists
 *   - A hash join and a hash list scan compare their keys across two domains, so they take only what this returns true
 *     for.
 *   - Any other hash compares within one domain without coercion, or at worst misses a cache entry.
 */
bool
domain_hashable_resolve (const TP_DOMAIN * first, const TP_DOMAIN * second, const TP_DOMAIN ** common)
{
  *common = NULL;

  /* hashed as they are */
  if (domain_hashable (first, second))
    {
      return true;
    }

  /* one hash type that domain_hashable () refuses: the hash join hashes it as it is, with no conversion to a common
   * domain (domain_decide_hash_join_key ()), so no domain here makes it hash alike */
  if (domain_hash_type (TP_DOMAIN_TYPE (first)) == domain_hash_type (TP_DOMAIN_TYPE (second)))
    {
      return false;
    }

  /* exactly one of them a collection: type checking refuses such a comparison only without host variables, so an
   * expression of a host variable reaches here in a fixed domain (COALESCE (s, ?) in VARCHAR, s - ? bound to NULL in
   * NULL); a pair like this is not hashable, since its values converted to a common domain need not compare as they
   * did */
  if (unlikely (TP_IS_SET_TYPE (TP_DOMAIN_TYPE (first)) != TP_IS_SET_TYPE (TP_DOMAIN_TYPE (second))))
    {
      return false;
    }

  /* two collection types: converted to the untyped collection (domain_resolve_hash_key ()), so the elements hash in
   * their own domains as in one collection type */
  if (TP_IS_SET_TYPE (TP_DOMAIN_TYPE (first)) && !domain_hashable_collections (first, second))
    {
      return false;
    }

  /* two hash types: hashed in the common domain, which the comparison converts both to */
  if (domain_resolve_hash_key (first, second, common) != NO_ERROR)
    {
      /* domain_resolve_hash_key () leaves it NULL on an error */
      assert (*common == NULL);
      er_clear ();
      return false;
    }
  assert (*common != NULL);

  /* two collection types: hashable, since their elements are judged above in the domains they declare; the check
   * below would refuse the common domain, an untyped collection, which has no element domains to judge */
  if (TP_IS_SET_TYPE (TP_DOMAIN_TYPE (first)))
    {
      return true;
    }

  if (!domain_hashable (*common, *common))
    {
      *common = NULL;
      return false;
    }
  return true;
}

/*
 * domain_hash_type () - CBRD-28060: the type mht_valhash () hashes a value of the type as
 *   return: NUMERIC for an exact number (SMALLINT, INTEGER, BIGINT, NUMERIC: by the value),
 *	     DOUBLE for a floating one (FLOAT, DOUBLE, MONETARY: by the DOUBLE the value equals),
 *	     VARCHAR for a string (CHAR, VARCHAR: by its collation, the trailing pad left out),
 *	     OID for an OBJECT (by the OID its values are on the server, where they hash),
 *	     the type itself for any other
 *   type(in): the type of a value
 *
 * Behavior:
 *   Values of two types of one hash type hash alike when they compare equal, strings when they are also of one
 *   collation. domain_hashable () decides which pairs of one hash type hash as they are.
 */
static DB_TYPE
domain_hash_type (DB_TYPE type)
{
  switch (type)
    {
    case DB_TYPE_SMALLINT:
    case DB_TYPE_INTEGER:
    case DB_TYPE_BIGINT:
    case DB_TYPE_NUMERIC:
      return DB_TYPE_NUMERIC;

    case DB_TYPE_FLOAT:
    case DB_TYPE_DOUBLE:
    case DB_TYPE_MONETARY:
      return DB_TYPE_DOUBLE;

    case DB_TYPE_CHAR:
    case DB_TYPE_VARCHAR:
      return DB_TYPE_VARCHAR;

    case DB_TYPE_OBJECT:
    case DB_TYPE_OID:
      return DB_TYPE_OID;

    default:
      return type;
    }
}

/*
 * domain_hashable () - CBRD-28060: whether two domains' values hash alike as they are (mht_valhash ()) whenever their
 *   comparison finds them equal
 *   return: true for two types of one hash type (domain_hash_type ()) among:
 *	       - numbers, bit strings, dates and times, JSON, OBJECTs and OIDs, view objects, BFILEs and CFILEs, of any
 *		 domains
 *	       - strings of one collation, an ENUM of one value list, collections domain_hashable_collections () takes
 *	     false for any other pair, internal LOBs (BLOB, CLOB) among them
 *   first(in), second(in): the two domains
 */
static bool
domain_hashable (const TP_DOMAIN * first, const TP_DOMAIN * second)
{
  const DB_TYPE hash_type = domain_hash_type (TP_DOMAIN_TYPE (first));

  /* two hash types can hash equal values apart */
  if (domain_hash_type (TP_DOMAIN_TYPE (second)) != hash_type)
    {
      return false;
    }

  switch (hash_type)
    {
      /* a type whose hash follows its comparison whatever its domain */
    case DB_TYPE_NUMERIC:	/* the hash type of SMALLINT, INTEGER, BIGINT and NUMERIC */
    case DB_TYPE_DOUBLE:	/* the hash type of FLOAT, DOUBLE and MONETARY */
      /* an exact number by value, a floating one by the DOUBLE it equals (domain_hash_type ()) */
    case DB_TYPE_BIT:
    case DB_TYPE_VARBIT:
      /* a bit string by its bytes */
    case DB_TYPE_DATE:
    case DB_TYPE_TIME:
    case DB_TYPE_TIMESTAMP:
    case DB_TYPE_TIMESTAMPTZ:
    case DB_TYPE_TIMESTAMPLTZ:
    case DB_TYPE_DATETIME:
    case DB_TYPE_DATETIMETZ:
    case DB_TYPE_DATETIMELTZ:
      /* a date or a time by its instant, one with a time zone by its UTC time */
    case DB_TYPE_JSON:
      /* a JSON value as mr_cmpval_json () compares it (mht_hash_json ()) */
    case DB_TYPE_OID:		/* the hash type of OBJECT and OID */
      /* an object by its OID, an OBJECT's too: a key passes domain_key_value_domain () first */
    case DB_TYPE_VOBJ:
      /* a view object by its key, the real OID pt_make_vid () puts in it (qexec_add_composite_lock () reads it so):
       * setvobj_compare () then compares only the key */
    case DB_TYPE_BFILE:
    case DB_TYPE_CFILE:
      /* an external LOB by the address of its DB_ELO, as mr_cmpval_elo () compares: two rows' LOBs never match */
      return true;

    case DB_TYPE_BLOB:
    case DB_TYPE_CLOB:
      /* an internal LOB hashes by the bytes of its value as it compares (mht_valhash64 ()), but no hash key is one:
       *   - SQL refuses to compare an internal LOB (CBRD-26782), so no join term or hash list scan key holds one
       *   - its bytes may be a locator envelope instead of the content, so two equal contents can compare apart;
       *     the result caches still hash it, where a key that misses is safe (domain_key_values_identical ()) */
      return false;

      /* a type whose hash follows its comparison only between some domains */
    case DB_TYPE_VARCHAR:	/* the hash type of CHAR and VARCHAR */
      /* a string by its collation, the trailing pad left out (domain_hash_type ()) */
      return first->collation_id == second->collation_id;

    case DB_TYPE_ENUMERATION:
      /* an ENUM by its index, so two ENUM types' equal strings would not hash alike */
      return tp_domain_match (first, second, TP_EXACT_MATCH);

    case DB_TYPE_SET:
    case DB_TYPE_MULTISET:
    case DB_TYPE_SEQUENCE:
      return domain_hashable_collections (first, second);

      /* a type whose hash is not known to follow its comparison */
    case DB_TYPE_NULL:
    case DB_TYPE_VARIABLE:
      /* no type fixed: the values decide it at the row */
    default:
      /* a type not listed: hashed only once a case here says that its hash follows its comparison */
      return false;
    }
}

/*
 * domain_hashable_collections () - CBRD-28060: whether two collection domains' values hash alike whenever their
 *   comparison finds them equal
 *   return: true for two collections whose declared scalar element types, of both, lie at one depth of nesting and
 *	     are of one hash type (domain_hash_type ()) that domain_hashable () takes
 *	     false for any other pair, an untyped collection among them
 *   first(in), second(in): the two collection domains
 *
 * Reason:
 *   - The comparison coerces the elements (tp_value_compare () with coercion): '1' equals 1, a DATE equals the DATETIME
 *     at its midnight, BIGINT 2^62 + 1 equals DOUBLE 2^62, and the element hash tells each of these pairs apart.
 *   - An untyped collection, or one whose element domains are of two hash types, can hold such elements in one column.
 *   - Elements of two hash types are not converted to a common domain: the parser domain of a column keeps only its
 *     leaf types (SEQUENCE OF SET OF INTEGER as SEQUENCE OF INTEGER), so a conversion could meet an element collection.
 */
static bool
domain_hashable_collections (const TP_DOMAIN * first, const TP_DOMAIN * second)
{
  /* only the elements are judged, which hash alike in any collection type (mht_hash_element ()) */
  assert (TP_IS_SET_TYPE (TP_DOMAIN_TYPE (first)) && TP_IS_SET_TYPE (TP_DOMAIN_TYPE (second)));

  /* every scalar element domain of both against the first one: domain_hashable () holds transitively in one hash
   * type */
  const TP_DOMAIN *base = first->setdomain;
  int base_depth = 0;
  while (base != NULL && TP_IS_SET_TYPE (TP_DOMAIN_TYPE (base)))
    {
      base = base->setdomain;
      base_depth++;
    }

  /* no scalar element domain: an untyped collection on the path to it */
  if (base == NULL)
    {
      return false;
    }
  return (domain_hashable_elements (base, base_depth, first->setdomain, 0)
	  && domain_hashable_elements (base, base_depth, second->setdomain, 0));
}

/*
 * domain_hashable_elements () - CBRD-28060: whether every element domain of the list hashes alike with base whenever
 *   the comparison finds two elements equal; an element collection by its own element domains
 *   return: true if every element domain does; false for an untyped collection (no element domains) among them
 *   base(in): the first scalar (non-collection) element domain
 *   base_depth(in): the depth of base
 *   elements(in): the element domains of a collection at depth
 *   depth(in): the depth of elements, 0 for a top-level key
 *
 * Method:
 *   The two depth checks keep every scalar element of both keys at base_depth and every element collection above it:
 *
 *     SEQUENCE OF (SET OF INTEGER, SET OF SET OF INTEGER)
 *       depth 0:  SET                    SET
 *       depth 1:  +- INTEGER  <- base    +- SET          <- a collection at base_depth: refused
 *       depth 2:                            +- INTEGER
 *
 *     SEQUENCE OF (SET OF INTEGER, INTEGER)
 *       depth 0:  SET                    INTEGER         <- a scalar above base_depth: refused
 *       depth 1:  +- INTEGER  <- base
 */
static bool
domain_hashable_elements (const TP_DOMAIN * base, int base_depth, const TP_DOMAIN * elements, int depth)
{
  /* an untyped collection: its elements may be of any type */
  if (elements == NULL)
    {
      return false;
    }

  for (const TP_DOMAIN * element = elements; element != NULL; element = element->next)
    {
      /* mht_hash_element () hashes an element collection by the sum of its elements' hashes and any other element as a
       * key (mht_valhash ()), so every scalar element of both keys must lie at the depth of base */
      if (TP_IS_SET_TYPE (TP_DOMAIN_TYPE (element)))
	{
	  /* depth == base_depth: a collection where the scalars of base lie, whose own scalars would lie deeper */
	  if (depth == base_depth || !domain_hashable_elements (base, base_depth, element->setdomain, depth + 1))
	    {
	      return false;
	    }
	  continue;
	}

      /* depth != base_depth: a scalar above the depth of base, where the side of base holds an element collection */
      if (depth != base_depth || !domain_hashable (base, element))
	{
	  return false;
	}
    }
  return true;
}

DB_VALUE_COMPARE_RESULT
domain_compare_in_domain (const TP_DOMAIN * domain, const DB_VALUE * value1, const DB_VALUE * value2, int do_coercion,
			  int total_order)
{
  if (DB_IS_NULL (value1))
    {
      return !total_order ? DB_UNK : DB_IS_NULL (value2) ? DB_EQ : DB_LT;
    }
  if (DB_IS_NULL (value2))
    {
      return total_order ? DB_GT : DB_UNK;
    }
  const DB_TYPE type = TP_DOMAIN_TYPE (domain) == DB_TYPE_OBJECT ? DB_TYPE_OID : TP_DOMAIN_TYPE (domain);
#if !defined (NDEBUG)
  const DB_VALUE *values[2] = { value1, value2 };
  for (int i = 0; i < 2; i++)
    {
      /* the compiler's claim: the key's values are of its domain */
      assert (TP_IS_CHAR_TYPE (type) ? TP_IS_CHAR_TYPE (DB_VALUE_DOMAIN_TYPE (values[i]))
	      && db_get_string_collation (values[i]) == domain->collation_id
	      : DB_VALUE_DOMAIN_TYPE (values[i]) == type);
    }
#endif
  return pr_type_from_id (type)->cmpval ((DB_VALUE *) value1, (DB_VALUE *) value2, do_coercion, total_order, NULL,
					 domain->collation_id);
}

int
domain_compare_key_row (const DOMAIN_COMPARE_KEY * key)
{
  const DOMAIN_TYPE_PAIR_TABLE *pairs = domain_key_pairs ();
  return pairs != NULL ? domain_key_pair_index_exact (pairs, key) : -1;
}

const DOMAIN_COMPARE *
domain_compare_row_entry (int row, const DB_VALUE * element)
{
  /* a row was given out, so the table was made; it lives until the server stops */
  const DOMAIN_TYPE_PAIR_TABLE *pairs = domain_key_pairs ();
  assert (pairs != NULL && row >= 0 && row < pairs->n_keys);
  DOMAIN_COMPARE_KEY key;
  domain_compare_key_of_value (element, &key);
  const int column = pairs != NULL ? domain_key_pair_index (pairs, &key) : -1;
  return column >= 0 ? &pairs->pool[pairs->entry[1][row * pairs->n_keys + column]] : NULL;
}

DB_VALUE_COMPARE_RESULT
domain_compare_by_type_pair (const DB_VALUE * value1, const DB_VALUE * value2, int do_coercion, int total_order,
			     bool * can_compare)
{
  const DB_TYPE type = DB_VALUE_DOMAIN_TYPE (value1);
  if (type == DB_VALUE_DOMAIN_TYPE (value2) && !TP_TYPE_HAS_COLLATION (type))
    {
      /* one type without a collation, a homogeneous collection's elements: tp_value_compare_with_error compares them
       * as they are, and resolves nothing */
      return tp_value_compare_with_error (value1, value2, do_coercion, total_order, can_compare);
    }
  if (can_compare != NULL)
    {
      *can_compare = true;
    }
  if (DB_IS_NULL (value1))
    {
      return DB_IS_NULL (value2) ? (total_order ? DB_EQ : DB_UNK) : (total_order ? DB_LT : DB_UNK);
    }
  if (DB_IS_NULL (value2))
    {
      return total_order ? DB_GT : DB_UNK;
    }
  DOMAIN_COMPARE_KEY key[2];
  domain_compare_key_of_value (value1, &key[0]);
  domain_compare_key_of_value (value2, &key[1]);
  if (key[0].type == key[1].type && key[0].collation == key[1].collation)
    {
      /* one type and one collation: tp_value_compare_with_error compares them as they are, and resolves nothing */
      return tp_value_compare_with_error (value1, value2, do_coercion, total_order, can_compare);
    }
  const DOMAIN_TYPE_PAIR_TABLE *pairs = domain_key_pairs ();
  const int row = pairs != NULL ? domain_key_pair_index (pairs, &key[0]) : -1;
  const int column = pairs != NULL ? domain_key_pair_index (pairs, &key[1]) : -1;
  if (row < 0 || column < 0)
    {
      /* every value of an element type has a key the table covers: the table is missing only when it could not be
       * made (no memory), and tp_value_compare_with_error answers */
      assert (pairs == NULL);
      return tp_value_compare_with_error (value1, value2, do_coercion, total_order, can_compare);
    }
  const DOMAIN_COMPARE *compare = &pairs->pool[pairs->entry[do_coercion ? 1 : 0][row * pairs->n_keys + column]];
  if (compare->method == DOMAIN_COMPARE_OBJECT)
    {
      /* an object side: tp_value_compare_with_error, which meets OIDs on the server */
      return tp_value_compare_with_error (value1, value2, do_coercion, total_order, can_compare);
    }
  /* a caller that does not ask whether the values compare takes the answer for an order, or for "not equal" */
  cubmem::no_refusal scope ((can_compare == NULL) ? SIZE_MAX : 0);
  const DB_VALUE_COMPARE_RESULT result = domain_compare_values (compare, value1, value2, total_order, can_compare);
#if !defined (NDEBUG)
  if (er_errid () != ER_OUT_OF_VIRTUAL_MEMORY)
    {
      /* only one of the two could find no memory */
      cubmem::no_refusal check_scope (SIZE_MAX);
      /* debug cross-check (optdebug): tp_value_compare_with_error on the same values gives the table's result,
       * comparability and error */
      const bool comparable = can_compare != NULL ? *can_compare : true;
      const int error = comparable ? NO_ERROR : er_errid ();
      bool expected_comparable = true;
      bool *const expected_comparable_p = can_compare != NULL ? &expected_comparable : NULL;
      er_stack_push ();
      const DB_VALUE_COMPARE_RESULT expected =
	tp_value_compare_with_error (value1, value2, do_coercion, total_order, expected_comparable_p);
      const int expected_error = expected_comparable ? NO_ERROR : er_errid ();
      er_stack_pop ();
      if (expected != result || expected_comparable != comparable || expected_error != error)
	{
	  fprintf (stderr, "key pair comparison: types %d/%d collations %d/%d coercion=%d kernel=%d result=%d/%d "
		   "comparable=%d/%d error=%d/%d\n", (int) key[0].type, (int) key[1].type, key[0].collation,
		   key[1].collation, do_coercion, (int) compare->method, (int) result, (int) expected, (int) comparable,
		   (int) expected_comparable, error, expected_error);
	}
      assert (expected == result && expected_comparable == comparable && expected_error == error);
    }
#endif
  return result;
}

DB_VALUE_COMPARE_RESULT
domain_compare_decided (const DOMAIN_COMPARE * compare, const DB_VALUE * value1, const DB_VALUE * value2,
			bool * can_compare)
{
  switch (compare->method)
    {
    case DOMAIN_COMPARE_DIRECT:
      return compare->cmp->cmpval ((DB_VALUE *) value1, (DB_VALUE *) value2, compare->coercion, 1, NULL,
				   compare->collation);
    case DOMAIN_COMPARE_CONVERT:
      /* a converted side's value has the type its converter converts (XASL generation decided from its domain) */
      assert (compare->conv[0] == NULL || DB_VALUE_DOMAIN_TYPE (value1) == compare->source[0]);
      assert (compare->conv[1] == NULL || DB_VALUE_DOMAIN_TYPE (value2) == compare->source[1]);
      return domain_compare_converted (compare, value1, value2, 1, can_compare);
    case DOMAIN_COMPARE_VALUES:
    case DOMAIN_COMPARE_OBJECT:
    case DOMAIN_COMPARE_KEYS:
      /* CBRD-27583: not reached - a key comparison is decided before the rows; a release build compares the values */
      assert (false);
      return tp_value_compare_with_error (value1, value2, 1, 1, can_compare);
    default:
      /* RANK, COLLATIONS */
      return domain_compare_values (compare, value1, value2, 1, can_compare);
    }
}

DB_VALUE_COMPARE_RESULT
domain_key_bound_element_compare (const void *context, int column, DB_VALUE * value1, DB_VALUE * value2,
				  int do_coercion, int total_order, bool * can_compare)
{
  assert (total_order == 1);
  return domain_compare_decided (&((const DOMAIN_COMPARE *) context)[column], value1, value2, can_compare);
}

DB_VALUE_COMPARE_RESULT
domain_key_ranges_element_compare (const void *context, int column, DB_VALUE * value1, DB_VALUE * value2,
				   int do_coercion, int total_order, bool * can_compare)
{
  assert (total_order == 1);
  const DOMAIN_KEY_RANGES_PAIR *pair = (const DOMAIN_KEY_RANGES_PAIR *) context;
  const int n = pair->ranges->n_classes[column];
  const DOMAIN_COMPARE *compare =
    pair->ranges->tables[column] + pair->classes[0][column] * n + pair->classes[1][column];
  return domain_compare_decided (compare, value1, value2, can_compare);
}

int
domain_resolve (DOMAIN_CTX context, int opcode, const DOMAIN_OPERAND * operands, int n_operands,
		const TP_DOMAIN * consumer_domain, RESOLVED_DOMAIN * result, bool * needs_late_bind)
{
  assert (operands != NULL && n_operands > 0 && result != NULL && needs_late_bind != NULL);

  *needs_late_bind = false;
  for (int i = 0; i < n_operands; i++)
    {
      if (operands[i].val_type == DB_TYPE_NULL
	  && (operands[i].domain == NULL || TP_DOMAIN_TYPE (operands[i].domain) == DB_TYPE_VARIABLE))
	{
	  *needs_late_bind = true;
	  return NO_ERROR;
	}
    }

  *result = RESOLVED_DOMAIN
  {
  };

  switch (context)
    {
    case DOMAIN_CTX_ARITH:
      return domain_resolve_arith (opcode, operands, n_operands, result);

    case DOMAIN_CTX_COMPARE:
      assert (n_operands == 2);
      return domain_resolve_compare (operands, result);

    case DOMAIN_CTX_COMMON_VALUE:
      return domain_resolve_common_value (operands, n_operands, result);

    case DOMAIN_CTX_AGG:
      return domain_resolve_aggregate (opcode, consumer_domain, &operands[0], result);

    case DOMAIN_CTX_ANALYTIC:
      return domain_resolve_analytic (opcode, consumer_domain, &operands[0], result);

    case DOMAIN_CTX_FUNC_ARG:
      return domain_resolve_function (opcode, operands, n_operands, consumer_domain, result);

    case DOMAIN_CTX_ASSIGN:
    case DOMAIN_CTX_KEY_ELEM:
      /* the consumer (assignment target, index element) is the target */
      assert (consumer_domain != NULL);
      result->domain = result->operand_domain[0] = consumer_domain;
      result->conv[0] =
	tp_value_find_converter (domain_operand_type (&operands[0]), consumer_domain, domain_convert_mode (context));
      return NO_ERROR;

    case DOMAIN_CTX_LIST_COLUMN:
      return domain_resolve_list_column (operands, n_operands, result);
    }

  assert (false);
  return ER_FAILED;
}

int
domain_unify_list_column (const TP_DOMAIN * first, const TP_DOMAIN * second, const TP_DOMAIN ** unified)
{
  *unified = NULL;
  if (first == NULL || second == NULL || TP_DOMAIN_TYPE (first) == DB_TYPE_VARIABLE
      || TP_DOMAIN_TYPE (second) == DB_TYPE_VARIABLE)
    {
      return NO_ERROR;
    }
  if (TP_DOMAIN_TYPE (first) == DB_TYPE_OBJECT && TP_DOMAIN_TYPE (second) == DB_TYPE_OBJECT)
    {
      /* objects of two classes are union compatible to type checking (qfile_unify_types checks their lists agree) */
      return NO_ERROR;
    }
  const DOMAIN_OPERAND operands[2] = {
    {first, TP_DOMAIN_TYPE (first), -1, false}, {second, TP_DOMAIN_TYPE (second), -1, false}
  };
  RESOLVED_DOMAIN result;
  bool needs_late_bind = false;
  const int error = domain_resolve (DOMAIN_CTX_LIST_COLUMN, 0, operands, 2, NULL, &result, &needs_late_bind);
  if (error == NO_ERROR && !needs_late_bind)
    {
      *unified = result.domain;
    }
  return error;
}

/* the regu writing column pos of the list output writes (hidden columns are not stored) */
static REGU_VARIABLE *
domain_output_regu (const OUTPTR_LIST * output, int pos)
{
  for (REGU_VARIABLE_LIST col = output != NULL ? output->valptrp : NULL; col != NULL; col = col->next)
    {
      if (!REGU_VARIABLE_IS_FLAGED (&col->value, REGU_VARIABLE_HIDDEN_COLUMN) && pos-- == 0)
	{
	  return &col->value;
	}
    }
  return NULL;
}

TP_DOMAIN *
domain_output_column (const OUTPTR_LIST * output, int pos)
{
  const REGU_VARIABLE *column = domain_output_regu (output, pos);
  return column != NULL ? column->domain : NULL;
}

REGU_VARIABLE *
domain_list_column_source (const XASL_NODE * xasl, int *pos, XASL_NODE * branch[2])
{
  branch[0] = branch[1] = NULL;
  if (xasl == NULL)
    {
      return NULL;
    }
  switch (xasl->type)
    {
    case UNION_PROC:
    case DIFFERENCE_PROC:
    case INTERSECTION_PROC:
      branch[0] = xasl->proc.union_.left;
      branch[1] = xasl->proc.union_.right;
      return NULL;
    case CTE_PROC:
      branch[0] = xasl->proc.cte.non_recursive_part;
      branch[1] = xasl->proc.cte.recursive_part;
      return NULL;
    case HASHBUILD_PROC:
      return domain_output_regu (xasl->outptr_list, *pos);
    case MERGELIST_PROC:
      {
	/* a merge join's list holds each output column from its outer or its inner list */
	const QFILE_LIST_MERGE_INFO *info = &xasl->proc.mergelist.ls_merge;
	if (*pos >= 0 && *pos < info->ls_pos_cnt)
	  {
	    branch[0] = info->ls_outer_inner_list[*pos] == QFILE_OUTER_LIST
	      ? xasl->proc.mergelist.outer_xasl : xasl->proc.mergelist.inner_xasl;
	    *pos = info->ls_pos_list[*pos];
	  }
	return NULL;
      }
    case BUILDLIST_PROC:
      /* the list holds the analytic or the GROUP BY output when the block has one */
      if (xasl->proc.buildlist.a_eval_list != NULL && xasl->proc.buildlist.a_outptr_list != NULL)
	{
	  return domain_output_regu (xasl->proc.buildlist.a_outptr_list, *pos);
	}
      if (xasl->proc.buildlist.groupby_list != NULL && xasl->proc.buildlist.g_outptr_list != NULL)
	{
	  return domain_output_regu (xasl->proc.buildlist.g_outptr_list, *pos);
	}
      /* CBRD-28839: or the output evaluated after the sort */
      if (xasl->ordby_post_outptr_list != NULL)
	{
	  return domain_output_regu (xasl->ordby_post_outptr_list, *pos);
	}
      return domain_output_regu (xasl->outptr_list, *pos);
    default:
      return domain_output_regu (xasl->outptr_list, *pos);
    }
}

TP_DOMAIN *
domain_list_column_of (const XASL_NODE * xasl, int pos)
{
  XASL_NODE *branch[2];
  const REGU_VARIABLE *column = domain_list_column_source (xasl, &pos, branch);
  if (column != NULL || branch[0] == NULL)
    {
      return column != NULL ? column->domain : NULL;
    }
  if (branch[1] == NULL)
    {
      /* a join's input, or a CTE without a recursive part */
      return domain_list_column_of (branch[0], pos);
    }
  const TP_DOMAIN *left = domain_list_column_of (branch[0], pos);
  const TP_DOMAIN *right = domain_list_column_of (branch[1], pos);
  const TP_DOMAIN *unified;
  if (left == NULL || right == NULL || domain_unify_list_column (left, right, &unified) != NO_ERROR
      || (TP_DOMAIN_TYPE (left) == DB_TYPE_OBJECT && TP_DOMAIN_TYPE (right) == DB_TYPE_OBJECT))
    {
      return NULL;
    }
  return unified != NULL ? (TP_DOMAIN *) unified : &tp_Variable_domain;
}

TP_DOMAIN *
domain_list_column_compared (const XASL_NODE * xasl, int pos)
{
  TP_DOMAIN *domain = domain_list_column_of (xasl, pos);
  return domain == NULL || domain_is_variable (domain) || TP_DOMAIN_TYPE (domain) == DB_TYPE_NULL ? NULL : domain;
}

/*
 * domain_list_column_joined () - CBRD-27583: a join key column's domain as domain_list_column_compared, but a NULL-typed
 *   column (a NULL bind under arithmetic) takes the other side's domain: its values match no row, and the pair is
 *   decided as that domain against itself (hjoin_init_domain_info used to do this at each execution)
 */
TP_DOMAIN *
domain_list_column_joined (const XASL_NODE * xasl, int pos, const XASL_NODE * other_xasl, int other_pos)
{
  TP_DOMAIN *domain = domain_list_column_of (xasl, pos);
  if (domain != NULL && TP_DOMAIN_TYPE (domain) == DB_TYPE_NULL)
    {
      return domain_list_column_compared (other_xasl, other_pos);
    }
  return domain_list_column_compared (xasl, pos);
}

/* MEDIAN/PERCENTILE: DOUBLE, then DATETIME, then TIME, as tp_value_cast (…, false) would. */
static DB_TYPE
domain_classify_interpolation (const DB_VALUE * value)
{
  static const DB_TYPE candidates[] = { DB_TYPE_DOUBLE, DB_TYPE_DATETIME, DB_TYPE_TIME };
  DB_TYPE type = DB_VALUE_DOMAIN_TYPE (value);

  if (domain_is_interpolation_type (type))
    {
      return type;
    }
for (DB_TYPE candidate:candidates)
    {
      const TP_DOMAIN *target = tp_domain_resolve_default (candidate);
      TP_VALUE_CONVERTER converter = tp_value_find_converter (type, target, DOMAIN_CONVERT_ASSIGN);
      if (converter == NULL)
	{
	  return candidate;
	}
      DB_VALUE converted;
      TP_DOMAIN_STATUS status = tp_value_convert (converter, target, value, &converted);
      pr_clear_value (&converted);
      if (status == DOMAIN_COMPATIBLE)
	{
	  return candidate;
	}
    }
  return DB_TYPE_NULL;
}

/* ADDTIME left string: DATETIMETZ with a zone, VARCHAR otherwise; not a time/date string → DB_TYPE_NULL. */
static DB_TYPE
domain_classify_addtime (const DB_VALUE * value)
{
  if (!TP_IS_CHAR_TYPE (DB_VALUE_DOMAIN_TYPE (value)))
    {
      return DB_VALUE_DOMAIN_TYPE (value);
    }

  const char *str = db_get_string (value);
  int size = db_get_string_size (value);
  date_conversion_error date_error;
  DB_DATETIMETZ datetimetz;
  bool has_zone = false;

  if (db_string_to_datetimetz_ex_core (str, size, &datetimetz, &has_zone, &date_error) == NO_ERROR && has_zone)
    {
      return DB_TYPE_DATETIMETZ;
    }

  DB_TIME time;
  int millisecond;
  if (db_date_parse_time_core (str, size, &time, &millisecond, &date_error) == NO_ERROR)
    {
      return DB_TYPE_VARCHAR;
    }

  DB_DATETIME datetime;
  bool has_explicit_time = false;
  if (db_date_parse_datetime_parts_core (str, size, &datetime, &has_explicit_time, NULL, NULL, NULL,
					 &date_error) != NO_ERROR)
    {
      return DB_TYPE_NULL;
    }
  return has_zone ? DB_TYPE_DATETIMETZ : DB_TYPE_VARCHAR;
}

/* STR_TO_DATE format: the specifiers left after removing white space resolve the result type. */
static DB_TYPE
domain_classify_str_to_date_format (const DB_VALUE * value)
{
  if (!TP_IS_CHAR_TYPE (DB_VALUE_DOMAIN_TYPE (value)))
    {
      return DB_TYPE_NULL;
    }

  const char *format = db_get_string (value);
  int length = db_get_string_size (value);
  length = length < 0 ? (int) strlen (format) : length;

  char *compact = (char *) db_private_alloc (NULL, length + 1);
  if (compact == NULL)
    {
      return DB_TYPE_NULL;
    }
  int k = 0;
  bool is_valid = true;
  for (int i = 0; i < length && is_valid; i++)
    {
      if (!char_isspace2 (format[i]))
	{
	  compact[k++] = format[i];
	}
      else if (i > 0 && format[i - 1] == '%')
	{
	  /* '%' without format specifier */
	  is_valid = false;
	}
    }
  compact[k] = '\0';

  DB_TYPE type = DB_TYPE_NULL;
  if (is_valid)
    {
      switch (db_check_time_date_format (compact))
	{
	case TIME_SPECIFIER:
	  type = DB_TYPE_TIME;
	  break;
	case DATE_SPECIFIER:
	  type = DB_TYPE_DATE;
	  break;
	case DATETIME_SPECIFIER:
	  type = DB_TYPE_DATETIME;
	  break;
	case DATETIMETZ_SPECIFIER:
	  type = DB_TYPE_DATETIMETZ;
	  break;
	default:
	  break;
	}
    }
  db_private_free (NULL, compact);
  return type;
}

/* Whether the rule takes this operand's type from its value (a value-dependent argument type): an interpolation
 * argument, the ADDTIME left string, the STR_TO_DATE format. An interpolation argument of a type that is neither a
 * number nor a date (a string, a BIT, a LOB, a collection) is typed as its first value would be, by the cascade to
 * DOUBLE, DATETIME and TIME, the aggregate's and the analytic's alike (no row types it; a value that takes none is the
 * compilation's error). */
bool
domain_argument_type_depends_on_value (DOMAIN_CTX context, int opcode, int arg_index, DB_TYPE type)
{
  if (context == DOMAIN_CTX_AGG || context == DOMAIN_CTX_ANALYTIC)
    {
      return arg_index == 0 && (opcode == PT_MEDIAN || opcode == PT_PERCENTILE_CONT || opcode == PT_PERCENTILE_DISC)
	&& !TP_IS_NUMERIC_TYPE (type) && !TP_IS_DATE_OR_TIME_TYPE (type);
    }
  return context == DOMAIN_CTX_FUNC_ARG && ((opcode == T_ADDTIME && arg_index == 0 && TP_IS_CHAR_TYPE (type))
					    || (opcode == T_STR_TO_DATE && arg_index == 1));
}

DB_TYPE
domain_classify_value (DOMAIN_CTX context, int opcode, int arg_index, const DB_VALUE * value)
{
  assert (value != NULL && !DB_IS_NULL (value));

  if ((context == DOMAIN_CTX_AGG || context == DOMAIN_CTX_ANALYTIC) && arg_index == 0
      && (opcode == PT_MEDIAN || opcode == PT_PERCENTILE_CONT || opcode == PT_PERCENTILE_DISC))
    {
      /* an analytic interpolation function types its first value as the aggregate does */
      return domain_classify_interpolation (value);
    }
  if (context == DOMAIN_CTX_FUNC_ARG && opcode == T_ADDTIME && arg_index == 0)
    {
      return domain_classify_addtime (value);
    }
  if (context == DOMAIN_CTX_FUNC_ARG && opcode == T_STR_TO_DATE && arg_index == 1)
    {
      return domain_classify_str_to_date_format (value);
    }
  return DB_VALUE_DOMAIN_TYPE (value);
}

/* The name of a session variable's type in its type error: a string's codeset too */
static const char *
domain_session_variable_type_name (DB_TYPE type, int codeset, char *buffer, size_t size)
{
  if (!TP_IS_CHAR_TYPE (type))
    {
      return pr_type_name (type);
    }
  snprintf (buffer, size, "%s charset %s", pr_type_name (type), lang_get_codeset_name (codeset));
  return buffer;
}

int
domain_session_variable_type_error (const char *name, DB_TYPE type, int codeset, DB_TYPE other_type, int other_codeset)
{
  char type_buffer[128], other_buffer[128];
  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_SES_VARIABLE_TYPE_FIXED, 3, name,
	  domain_session_variable_type_name (type, codeset, type_buffer, sizeof (type_buffer)),
	  domain_session_variable_type_name (other_type, other_codeset, other_buffer, sizeof (other_buffer)));
  return ER_SES_VARIABLE_TYPE_FIXED;
}

/*
 * the character results of compiled nodes whose collation the compiler left to the values (LEAVE) or enforced
 * over an operand it could not type (ENFORCE). Each rule is what the operator gives its value at execution
 * (string_opfunc.c, tp_value_cast_internal); XASL generation applies it once to the operands' domains, as
 * tp_domain_resolve_value would read the value.
 */

/* A variable string or bit string at floating precision reads as its maximum (tp_domain_resolve_value). */
static const TP_DOMAIN *
domain_variable_string_value (const TP_DOMAIN * domain)
{
  if (domain == NULL)
    {
      return NULL;
    }
  const bool floating = domain->precision == 0 || domain->precision == TP_FLOATING_PRECISION_VALUE;
  if (TP_DOMAIN_TYPE (domain) == DB_TYPE_VARCHAR && (floating || domain->precision > DB_MAX_VARCHAR_PRECISION))
    {
      return domain_character_domain (DB_TYPE_VARCHAR, DB_MAX_VARCHAR_PRECISION, domain->collation_id);
    }
  if (TP_DOMAIN_TYPE (domain) == DB_TYPE_VARBIT && (floating || domain->precision > DB_MAX_VARBIT_PRECISION))
    {
      return domain_character_domain (DB_TYPE_VARBIT, DB_MAX_VARBIT_PRECISION, 0);
    }
  return domain;
}

const TP_DOMAIN *
domain_as_value_domain (const TP_DOMAIN * domain)
{
  if (domain != NULL && TP_DOMAIN_TYPE (domain) == DB_TYPE_ENUMERATION)
    {
      /* a value carries no element list (tp_domain_resolve_value) */
      return tp_domain_resolve_default (DB_TYPE_ENUMERATION);
    }
  return domain_variable_string_value (domain);
}

/* Where an operator's result takes its collation (and codeset) from. */
enum DOMAIN_CHAR_SOURCE
{
  DOMAIN_CHAR_MERGE,		/* LANG_RT_COMMON_COLL over every character operand in operand order
				 * (db_string_concatenate, db_string_replace) */
  DOMAIN_CHAR_FIRST,		/* the first character operand: the string being cut, cased, trimmed, reversed,
				 * translated, repeated, hashed, padded or bounded keeps its codeset and collation */
  DOMAIN_CHAR_FIRST_MERGED,	/* the first character operand's, once every character operand merges
				 * (LANG_RT_COMMON_COLL rejects the pair): SUBSTRING_INDEX gives the source's
				 * collation and rejects a delimiter that does not merge with it */
  DOMAIN_CHAR_FORMAT,		/* the format argument, the second operand (db_date_format, db_time_format) */
  DOMAIN_CHAR_SYSTEM,		/* LANG_SYS: a string the operator makes itself (db_make_string, LANG_COERCIBLE_COLL) */
  DOMAIN_CHAR_BRANCH,		/* one operand's value, chosen per row (IF, CASE, DECODE, ELT) */
  DOMAIN_CHAR_FIRST_BINARY	/* the binary collation of the first character operand's codeset (db_from_unixtime) */
};

/* The precision the value takes. */
enum DOMAIN_CHAR_PRECISION
{
  DOMAIN_PREC_FLOATING,		/* the value's own length: floating */
  DOMAIN_PREC_SOURCE,		/* the first character operand's (db_string_substring, db_string_trim,
				 * db_string_reverse) */
  DOMAIN_PREC_SUM,		/* the character operands' added, floating if one is (db_string_concatenate) */
  DOMAIN_PREC_COMPILED,		/* the compiled one (MD5 and SHA1 give CHAR of the digest length, UUID_FORMAT 36) */
  DOMAIN_PREC_CHAR_SOURCE	/* a fixed CHAR source's, else floating */
};

struct DOMAIN_CHAR_RULE
{
  DB_TYPE type;			/* DB_TYPE_NULL: the first character operand's type (UPPER, LOWER keep CHAR);
				 * DB_TYPE_VARIABLE: the compiled type (NVL, COALESCE and the other common values) */
  unsigned char source;		/* DOMAIN_CHAR_SOURCE */
  unsigned char precision;	/* DOMAIN_CHAR_PRECISION */
};

/* The rule of a character operator. An operator not listed makes a new string from its character operands, merged
 * (db_string_concatenate, db_string_replace); every operator that returns one of its operands is listed
 * (the branches, the common values). */
/* *INDENT-OFF* */
static DOMAIN_CHAR_RULE
domain_character_rule (int opcode)
{
  switch (opcode)
    {
    case T_CONCAT:
    case T_STRCAT:
      return DOMAIN_CHAR_RULE { DB_TYPE_VARCHAR, DOMAIN_CHAR_MERGE, DOMAIN_PREC_SUM };
    case T_SUBSTRING:
    case T_MID:
    case T_LEFT:
    case T_RIGHT:
    case T_TRIM:
    case T_LTRIM:
    case T_RTRIM:
    case T_REVERSE:
      return DOMAIN_CHAR_RULE { DB_TYPE_VARCHAR, DOMAIN_CHAR_FIRST, DOMAIN_PREC_SOURCE };
    case T_UPPER:
    case T_LOWER:
      /* db_string_upper/lower keep the string's type; a fixed CHAR keeps its length (the count of the cased
       * characters), anything else its own length */
      return DOMAIN_CHAR_RULE { DB_TYPE_NULL, DOMAIN_CHAR_FIRST, DOMAIN_PREC_CHAR_SOURCE };
    case T_TRANSLATE:
    case T_LPAD:
    case T_RPAD:
      /* db_string_translate and db_string_pad make the result in the source string's codeset and collation; the pad
       * string's collation is not read (its codeset must be the source's) */
      return DOMAIN_CHAR_RULE { DB_TYPE_VARCHAR, DOMAIN_CHAR_FIRST, DOMAIN_PREC_FLOATING };
    case T_SUBSTRING_INDEX:
      return DOMAIN_CHAR_RULE { DB_TYPE_VARCHAR, DOMAIN_CHAR_FIRST_MERGED, DOMAIN_PREC_FLOATING };
    case T_UUID_FORMAT:
      return DOMAIN_CHAR_RULE { DB_TYPE_VARCHAR, DOMAIN_CHAR_FIRST, DOMAIN_PREC_COMPILED };
    case T_REPEAT:
    case T_LIKE_LOWER_BOUND:
    case T_LIKE_UPPER_BOUND:
    case T_SHA_TWO:
    case T_AES_ENCRYPT:
    case T_AES_DECRYPT:
    case T_TO_BASE64:
    case T_FROM_BASE64:
    case F_REGEXP_REPLACE:
    case F_REGEXP_SUBSTR:
      return DOMAIN_CHAR_RULE { DB_TYPE_VARCHAR, DOMAIN_CHAR_FIRST, DOMAIN_PREC_FLOATING };
    case T_MD5:
    case T_SHA_ONE:
      return DOMAIN_CHAR_RULE { DB_TYPE_CHAR, DOMAIN_CHAR_FIRST, DOMAIN_PREC_COMPILED };
    case T_DATE_FORMAT:
    case T_TIME_FORMAT:
      return DOMAIN_CHAR_RULE { DB_TYPE_VARCHAR, DOMAIN_CHAR_FORMAT, DOMAIN_PREC_FLOATING };
    case T_SPACE:
    case T_TZ_OFFSET:
    case T_DATE_ADD:
    case T_DATE_SUB:
    case T_ADDDATE:
    case T_SUBDATE:
    case T_DATE:
    case T_TIME:
      return DOMAIN_CHAR_RULE { DB_TYPE_VARCHAR, DOMAIN_CHAR_SYSTEM, DOMAIN_PREC_FLOATING };
    case T_FROM_UNIXTIME:
      return DOMAIN_CHAR_RULE { DB_TYPE_VARCHAR, DOMAIN_CHAR_FIRST_BINARY, DOMAIN_PREC_FLOATING };
    case T_IF:
    case T_CASE:
    case T_DECODE:
    case T_PRIOR:
    case T_CONNECT_BY_ROOT:
    case T_QPRIOR:
    case F_ELT:
      return DOMAIN_CHAR_RULE { DB_TYPE_NULL, DOMAIN_CHAR_BRANCH, DOMAIN_PREC_SOURCE };
    case T_NVL:
    case T_NVL2:
    case T_IFNULL:
    case T_COALESCE:
    case T_NULLIF:
    case T_LEAST:
    case T_GREATEST:
      /* the row casts the operand it returns to the node's compiled domain (fetch_cast_operand), as develop does: a
       * CHAR stays a CHAR and compares as one; the operands' collations merge */
      return DOMAIN_CHAR_RULE { DB_TYPE_VARIABLE, DOMAIN_CHAR_MERGE, DOMAIN_PREC_COMPILED };
    default:
      return DOMAIN_CHAR_RULE { DB_TYPE_VARCHAR, DOMAIN_CHAR_MERGE, DOMAIN_PREC_FLOATING };
    }
}
/* *INDENT-ON* */

/* The character operands' collation, merged as the string operators merge their argument values: operands without
 * a collation (NULL, a number, a date) take no part. return: false when two do not merge; *collation_id is -1 when no
 * operand has a collation. */
static bool
domain_merge_collations (const DOMAIN_OPERAND * operands, int n_operands, int *collation_id)
{
  int merged = -1;
  for (int i = 0; i < n_operands; i++)
    {
      const TP_DOMAIN *domain = domain_operand_domain (&operands[i]);
      if (domain == NULL || !TP_TYPE_HAS_COLLATION (TP_DOMAIN_TYPE (domain)))
	{
	  continue;
	}
      int common = domain->collation_id;
      if (merged >= 0)
	{
	  LANG_RT_COMMON_COLL (merged, domain->collation_id, common);
	  if (common == -1)
	    {
	      return false;
	    }
	}
      merged = common;
    }
  *collation_id = merged;
  return true;
}

/* The first operand that has a collation, or NULL. */
static const TP_DOMAIN *
domain_first_character_operand (const DOMAIN_OPERAND * operands, int n_operands)
{
  for (int i = 0; i < n_operands; i++)
    {
      const TP_DOMAIN *domain = domain_operand_domain (&operands[i]);
      if (domain != NULL && TP_TYPE_HAS_COLLATION (TP_DOMAIN_TYPE (domain)))
	{
	  return domain;
	}
    }
  return NULL;
}

/* CAST, CAST_WRAP, CAST_NOFAIL to a character target: tp_value_cast_internal. ENFORCE coerces a character source
 * into the value it initialized with the target type and precision, under the target's collation (the domain it
 * then makes from the source gives the converter alone), and leaves any other value but an ENUM as it is;
 * LEAVE makes the target type and precision under a character source's collation, or the target's own for any other
 * source. */
static const TP_DOMAIN *
domain_character_cast (const DOMAIN_OPERAND * source, const TP_DOMAIN * compiled)
{
  const TP_DOMAIN *from = domain_operand_domain (source);
  const bool char_source = from != NULL && TP_IS_CHAR_TYPE (TP_DOMAIN_TYPE (from));
  if (TP_DOMAIN_COLLATION_FLAG (compiled) == TP_DOMAIN_COLL_ENFORCE)
    {
      /* CBRD-27583: an ENUM takes the cast's string, as type checking declares the node and every consumer of the
       * node reads it as that string (an ENUM value's domain keeps no elements) */
      if (!char_source && (from == NULL || TP_DOMAIN_TYPE (from) != DB_TYPE_ENUMERATION))
	{
	  return from;
	}
      return domain_character_domain (TP_DOMAIN_TYPE (compiled), compiled->precision, compiled->collation_id);
    }
  /* neither the domain cache nor a string conversion reads a string domain's scale */
  return domain_character_domain (TP_DOMAIN_TYPE (compiled), compiled->precision,
				  char_source ? from->collation_id : compiled->collation_id);
}

/* The character result of opcode over the operands' resolved domains; compiled is the node's compiled domain (NULL
 * for a late-binding node: the rule's type and precision). */
static int
domain_character_result (int opcode, const DOMAIN_OPERAND * operands, int n_operands, const TP_DOMAIN * compiled,
			 RESOLVED_DOMAIN * result)
{
  const TP_DOMAIN *domain = NULL;
  if (compiled != NULL && (opcode == T_CAST || opcode == T_CAST_WRAP || opcode == T_CAST_NOFAIL))
    {
      domain = n_operands > 0 ? domain_character_cast (&operands[n_operands - 1], compiled) : NULL;
    }
  else if (compiled != NULL && opcode == T_TO_CHAR)
    {
      /* db_to_char over the node's compiled domain: a string is coerced to it, keeping its collation
       * (LEAVE); a number or a date prints into the compiled domain's codeset and collation */
      const TP_DOMAIN *value = n_operands > 0 ? domain_operand_domain (&operands[0]) : NULL;
      if (value != NULL && TP_IS_CHAR_TYPE (TP_DOMAIN_TYPE (value)))
	{
	  domain = domain_character_domain (TP_DOMAIN_TYPE (compiled), compiled->precision, value->collation_id);
	}
      else
	{
	  domain = domain_character_domain (DB_TYPE_VARCHAR, DB_MAX_VARCHAR_PRECISION, compiled->collation_id);
	}
    }
  else if (compiled != NULL && opcode == PT_GROUP_CONCAT)
    {
      /* a reader of a GROUP_CONCAT accumulator: qdata_group_concat_first_value makes the accumulator in its
       * compiled string type under the function domain's codeset and collation, of its own length; a function no
       * value reached gives no value */
      const TP_DOMAIN *function = n_operands > 0 ? domain_operand_domain (&operands[0]) : NULL;
      if (function == NULL || !TP_TYPE_HAS_COLLATION (TP_DOMAIN_TYPE (function)))
	{
	  result->domain = &tp_Null_domain;
	  return NO_ERROR;
	}
      domain = domain_character_domain (TP_DOMAIN_TYPE (compiled), TP_FLOATING_PRECISION_VALUE, function->collation_id);
    }
  else
    {
      const DOMAIN_CHAR_RULE rule = domain_character_rule (opcode);
      const TP_DOMAIN *first = domain_first_character_operand (operands, n_operands);
      int collation_id = -1;
      switch (rule.source)
	{
	case DOMAIN_CHAR_MERGE:
	  if (!domain_merge_collations (operands, n_operands, &collation_id))
	    {
	      return ER_QSTR_INCOMPATIBLE_COLLATIONS;
	    }
	  break;
	case DOMAIN_CHAR_FIRST:
	  collation_id = first != NULL ? first->collation_id : -1;
	  break;
	case DOMAIN_CHAR_FIRST_MERGED:
	  if (!domain_merge_collations (operands, n_operands, &collation_id))
	    {
	      return ER_QSTR_INCOMPATIBLE_COLLATIONS;
	    }
	  collation_id = first != NULL ? first->collation_id : -1;
	  break;
	case DOMAIN_CHAR_FORMAT:
	  {
	    const TP_DOMAIN *format = n_operands > 1 ? domain_operand_domain (&operands[1]) : NULL;
	    collation_id = format != NULL && TP_TYPE_HAS_COLLATION (TP_DOMAIN_TYPE (format))
	      ? format->collation_id : -1;
	  }
	  break;
	case DOMAIN_CHAR_SYSTEM:
	  collation_id = LANG_SYS_COLLATION;
	  break;
	case DOMAIN_CHAR_FIRST_BINARY:
	  collation_id = first != NULL ? LANG_GET_BINARY_COLLATION (first->codeset) : -1;
	  break;
	case DOMAIN_CHAR_BRANCH:
	  {
	    /* the row takes one branch's value: one domain for every character branch, or the row resolves */
	    const TP_DOMAIN *branch = NULL;
	    for (int i = 0; i < n_operands; i++)
	      {
		const TP_DOMAIN *d = domain_as_value_domain (domain_operand_domain (&operands[i]));
		if (d == NULL || !TP_TYPE_HAS_COLLATION (TP_DOMAIN_TYPE (d)))
		  {
		    continue;
		  }
		if (branch != NULL && branch != d)
		  {
		    return ER_QPROC_DOMAIN_UNRESOLVED;
		  }
		branch = d;
	      }
	    if (branch == NULL)
	      {
		result->domain = &tp_Null_domain;
		return NO_ERROR;
	      }
	    result->domain = branch;
	    return NO_ERROR;
	  }
	}
      if (collation_id < 0)
	{
	  /* no operand carries a collation: the value is NULL (the operators return NULL for NULL arguments) */
	  result->domain = &tp_Null_domain;
	  return NO_ERROR;
	}

      DB_TYPE type = rule.type;
      if (type == DB_TYPE_NULL)
	{
	  type = first != NULL && TP_IS_CHAR_TYPE (TP_DOMAIN_TYPE (first)) ? TP_DOMAIN_TYPE (first) : DB_TYPE_VARCHAR;
	}
      else if (type == DB_TYPE_VARIABLE)
	{
	  type = compiled != NULL && TP_IS_CHAR_TYPE (TP_DOMAIN_TYPE (compiled)) ? TP_DOMAIN_TYPE (compiled)
	    : DB_TYPE_VARCHAR;
	}
      int precision = TP_FLOATING_PRECISION_VALUE;
      switch (rule.precision)
	{
	case DOMAIN_PREC_SOURCE:
	  precision = first != NULL ? first->precision : TP_FLOATING_PRECISION_VALUE;
	  break;
	case DOMAIN_PREC_SUM:
	  precision = 0;
	  for (int i = 0; i < n_operands; i++)
	    {
	      const TP_DOMAIN *d = domain_operand_domain (&operands[i]);
	      if (d == NULL || !TP_TYPE_HAS_COLLATION (TP_DOMAIN_TYPE (d)))
		{
		  continue;
		}
	      if (d->precision == TP_FLOATING_PRECISION_VALUE || precision == TP_FLOATING_PRECISION_VALUE
		  || TP_DOMAIN_TYPE (d) == DB_TYPE_ENUMERATION)
		{
		  precision = TP_FLOATING_PRECISION_VALUE;
		}
	      else
		{
		  precision = (int) MIN ((INT64) DB_MAX_VARCHAR_PRECISION, (INT64) precision + d->precision);
		}
	    }
	  break;
	case DOMAIN_PREC_COMPILED:
	  precision = compiled != NULL ? compiled->precision : TP_FLOATING_PRECISION_VALUE;
	  break;
	case DOMAIN_PREC_CHAR_SOURCE:
	  precision = first != NULL && TP_DOMAIN_TYPE (first) == DB_TYPE_CHAR ? first->precision
	    : TP_FLOATING_PRECISION_VALUE;
	  break;
	default:
	  break;
	}
      if (type == DB_TYPE_CHAR && precision == 0)
	{
	  precision = TP_FLOATING_PRECISION_VALUE;
	}
      domain = domain_character_domain (type, precision, collation_id);
    }

  if (domain == NULL)
    {
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  result->domain = domain_as_value_domain (domain);
  return NO_ERROR;
}

int
domain_resolve_character (int opcode, const DOMAIN_OPERAND * operands, int n_operands, const TP_DOMAIN * compiled,
			  RESOLVED_DOMAIN * result)
{
  assert (compiled != NULL && TP_TYPE_HAS_COLLATION (TP_DOMAIN_TYPE (compiled)));
  assert (TP_DOMAIN_COLLATION_FLAG (compiled) != TP_DOMAIN_COLL_NORMAL);

  *result = RESOLVED_DOMAIN
  {
  };
  for (int i = 0; i < n_operands && i < 3; i++)
    {
      result->operand_domain[i] = operands[i].domain;
    }
  return domain_character_result (opcode, operands, n_operands, compiled, result);
}

int
domain_resolve_branch_pick (const DOMAIN_OPERAND * operands, int n_operands, int branch, RESOLVED_DOMAIN * result)
{
  *result = RESOLVED_DOMAIN
  {
  };
  const TP_DOMAIN *domain = branch > 0 && branch < n_operands
    ? domain_as_value_domain (domain_operand_domain (&operands[branch])) : NULL;
  /* no branch, or a branch without a string value (a NULL bind): every row gives NULL (qdata_elt) */
  result->domain = domain != NULL && TP_TYPE_HAS_COLLATION (TP_DOMAIN_TYPE (domain)) ? domain : &tp_Null_domain;
  return NO_ERROR;
}

int
domain_resolve_branch_merge (const DOMAIN_OPERAND * operands, int n_operands, RESOLVED_DOMAIN * result)
{
  *result = RESOLVED_DOMAIN
  {
  };
  int collation_id = -1;
  if (!domain_merge_collations (operands, n_operands, &collation_id))
    {
      return ER_QSTR_INCOMPATIBLE_COLLATIONS;
    }
  if (collation_id < 0)
    {
      result->domain = &tp_Null_domain;
      return NO_ERROR;
    }
  /* the branches' string type (the compiler casts every branch to it) of the value's own length */
  const TP_DOMAIN *first = domain_first_character_operand (operands, n_operands);
  const DB_TYPE type = first != NULL && TP_DOMAIN_TYPE (first) == DB_TYPE_CHAR ? DB_TYPE_CHAR : DB_TYPE_VARCHAR;
  const TP_DOMAIN *domain = domain_character_domain (type, TP_FLOATING_PRECISION_VALUE, collation_id);
  if (domain == NULL)
    {
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  result->domain = domain_as_value_domain (domain);
  result->conv[0] = tp_value_find_converter (DB_TYPE_VARCHAR, result->domain, DOMAIN_CONVERT_ASSIGN);
  result->conv[1] = tp_value_find_converter (DB_TYPE_CHAR, result->domain, DOMAIN_CONVERT_ASSIGN);
  return NO_ERROR;
}
