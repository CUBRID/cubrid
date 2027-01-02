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
 * type_checking.c - auxiliary functions for parse tree translation
 */

#ident "$Id$"

#include "config.h"

#include <assert.h>
#include <stdarg.h>
#include <ctype.h>
#include <float.h>
#include <math.h>
#include <limits.h>
#include <vector>

#if defined(WINDOWS)
#include "porting.h"
#include "wintcp.h"
#else /* ! WINDOWS */
#include <sys/time.h>
#endif /* ! WINDOWS */

#include "authenticate.h"
#include "dbtype_def.h"
#include "error_manager.h"
#include "parser.h"
#include "domain_rules.h"
#include "parser_message.h"
#include "parse_type.hpp"
#include "set_object.h"
#include "arithmetic.h"
#include "string_opfunc.h"
#include "numeric_opfunc.h"
#include "object_domain.h"
#include "object_primitive.h"
#include "object_representation.h"
#include "semantic_check.h"
#include "xasl_generation.h"
#include "language_support.h"
#include "schema_manager.h"
#include "system_parameter.h"
#include "network_interface_cl.h"
#include "object_template.h"
#include "db.h"
#include "tz_support.h"
#include "func_type.hpp"
#include "eval_prop_def.h"

#include "dbtype.h"

#define SET_EXPECTED_DOMAIN(node, dom) \
  do \
    { \
      (node)->expected_domain = (dom); \
      if ((node)->or_next) \
        { \
          PT_NODE *_or_next = (node)->or_next; \
          while (_or_next) \
            { \
              if (_or_next->type_enum == PT_TYPE_MAYBE && _or_next->expected_domain == NULL) \
                { \
                  _or_next->expected_domain = (dom); \
                } \
              _or_next = _or_next->or_next; \
            } \
        } \
    } \
  while (0)

#if defined(ENABLE_UNUSED_FUNCTION)
typedef struct generic_function_record
{
  const char *function_name;
  const char *return_type;
  int func_ptr_offset;
} GENERIC_FUNCTION_RECORD;

static int pt_Generic_functions_sorted = 0;

static GENERIC_FUNCTION_RECORD pt_Generic_functions[] = {
  /* Make sure that this table is in synch with the generic function table. Don't remove the first dummy position.
   * It's a place holder. */
  {"AAA_DUMMY", "integer", 0}
};
#endif /* ENABLE_UNUSED_FUNCTION */

#define PT_ARE_COMPARABLE_CHAR_TYPE(typ1, typ2)	\
   (PT_IS_SIMPLE_CHAR_STRING_TYPE (typ1) && PT_IS_SIMPLE_CHAR_STRING_TYPE (typ2))

#define PT_ARE_COMPARABLE_NUMERIC_TYPE(typ1, typ2) \
   ((PT_IS_NUMERIC_TYPE (typ1) && PT_IS_NUMERIC_TYPE (typ2)) \
    || (PT_IS_NUMERIC_TYPE (typ1) && typ2 == PT_TYPE_MAYBE) \
    || (typ1 == PT_TYPE_MAYBE && PT_IS_NUMERIC_TYPE (typ2)))

/* Two types are comparable if they are NUMBER types or same CHAR type */
#define PT_ARE_COMPARABLE(typ1, typ2) \
  ((typ1 == typ2) || PT_ARE_COMPARABLE_CHAR_TYPE(typ1, typ2) || PT_ARE_COMPARABLE_NUMERIC_TYPE (typ1, typ2))

/* Two types are comparable if they are NUMBER types without CHAR type */
#define PT_ARE_COMPARABLE_NO_CHAR(typ1, typ2) \
  ((typ1 == typ2) || PT_ARE_COMPARABLE_NUMERIC_TYPE (typ1, typ2))

#define PT_IS_RECURSIVE_EXPRESSION(node) \
  ((node)->node_type == PT_EXPR && (PT_IS_LEFT_RECURSIVE_EXPRESSION (node) || PT_IS_RIGHT_RECURSIVE_EXPRESSION (node)))

#define PT_IS_LEFT_RECURSIVE_EXPRESSION(node) \
  ((node)->info.expr.op == PT_GREATEST || (node)->info.expr.op == PT_LEAST || (node)->info.expr.op == PT_COALESCE)

#define PT_IS_RIGHT_RECURSIVE_EXPRESSION(node) \
  ((node)->info.expr.op == PT_CASE || (node)->info.expr.op == PT_DECODE)

#define PT_NODE_IS_SESSION_VARIABLE(node)   				      \
  ((((node) != NULL) &&							      \
    ((node)->node_type == PT_EXPR) &&					      \
    (((node)->info.expr.op == PT_EVALUATE_VARIABLE) ||			      \
    (((node)->info.expr.op == PT_CAST) &&				      \
    ((node)->info.expr.arg1 != NULL) &&					      \
    ((node)->info.expr.arg1->node_type == PT_EXPR) &&			      \
    ((node)->info.expr.arg1->info.expr.op == PT_EVALUATE_VARIABLE))	      \
    )) ? true : false )

typedef struct compare_between_operator
{
  PT_OP_TYPE left;
  PT_OP_TYPE right;
  PT_OP_TYPE between;
} COMPARE_BETWEEN_OPERATOR;

static COMPARE_BETWEEN_OPERATOR pt_Compare_between_operator_table[] = {
  {PT_GE, PT_LE, PT_BETWEEN_GE_LE},
  {PT_GE, PT_LT, PT_BETWEEN_GE_LT},
  {PT_GT, PT_LE, PT_BETWEEN_GT_LE},
  {PT_GT, PT_LT, PT_BETWEEN_GT_LT},
  {PT_EQ, PT_EQ, PT_BETWEEN_EQ_NA},
  {PT_GT_INF, PT_LE, PT_BETWEEN_INF_LE},
  {PT_GT_INF, PT_EQ, PT_BETWEEN_INF_LE},
  {PT_GT_INF, PT_LT, PT_BETWEEN_INF_LT},
  {PT_GE, PT_LT_INF, PT_BETWEEN_GE_INF},
  {PT_EQ, PT_LT_INF, PT_BETWEEN_GE_INF},
  {PT_GT, PT_LT_INF, PT_BETWEEN_GT_INF}
};

#define COMPARE_BETWEEN_OPERATOR_COUNT \
        sizeof(pt_Compare_between_operator_table) / \
        sizeof(COMPARE_BETWEEN_OPERATOR)

#define PT_COLL_WRAP_TYPE_FOR_MAYBE(type) \
  ((PT_IS_CHAR_STRING_TYPE (type)) ? (type) : PT_TYPE_VARCHAR)

/* maximum number of overloads for an expression */
#define MAX_OVERLOADS 16

/* SQL expression signature */
typedef struct expression_signature
{
  PT_ARG_TYPE return_type;
  PT_ARG_TYPE arg1_type;
  PT_ARG_TYPE arg2_type;
  PT_ARG_TYPE arg3_type;
  PT_EVAL_PROP prop;		/* how this overload behaves when evaluated (volatility, SI requirement,
				 * allow_default); not part of the type contract */
} EXPRESSION_SIGNATURE;

/* SQL expression definition */
typedef struct expression_definition
{
  PT_OP_TYPE op;
  int overloads_count;
  EXPRESSION_SIGNATURE overloads[MAX_OVERLOADS];
} EXPRESSION_DEFINITION;

/* collation for a parse tree node */
typedef enum collation_result
{
  ERROR_COLLATION = -1,
  NO_COLLATION = 0,
  HAS_COLLATION = 1
} COLLATION_RESULT;

static PT_TYPE_ENUM pt_infer_common_type (const PT_OP_TYPE op, PT_TYPE_ENUM * arg1, PT_TYPE_ENUM * arg2,
					  PT_TYPE_ENUM * arg3, const TP_DOMAIN * expected_domain);
static bool pt_get_expression_definition (const PT_OP_TYPE op, EXPRESSION_DEFINITION * def);
static bool pt_is_null_or_cast_of_null (const PT_NODE * node);
static bool pt_is_null_fold_operand (const PT_NODE * expr, const PT_NODE * opd);
static bool does_op_specially_treat_null_arg (PT_OP_TYPE op);
static int pt_apply_expressions_definition (PARSER_CONTEXT * parser, PT_NODE ** expr);
static PT_TYPE_ENUM pt_expr_get_return_type (PT_NODE * expr, const EXPRESSION_SIGNATURE sig);
static int pt_coerce_expression_argument (PARSER_CONTEXT * parser, PT_NODE * expr, PT_NODE ** arg,
					  const PT_TYPE_ENUM arg_type, PT_NODE * data_type);
static PT_NODE *pt_coerce_expr_arguments (PARSER_CONTEXT * parser, PT_NODE * expr, PT_NODE * arg1, PT_NODE * arg2,
					  PT_NODE * arg3, EXPRESSION_SIGNATURE sig);
static PT_NODE *pt_coerce_range_expr_arguments (PARSER_CONTEXT * parser, PT_NODE * expr, PT_NODE * arg1, PT_NODE * arg2,
						PT_NODE * arg3, EXPRESSION_SIGNATURE sig);
static bool pt_list_takes_eq_rule (PT_OP_TYPE op, const PT_NODE * arg1);
static PT_NODE *pt_in_list_eq_rule_elements (const PT_NODE * expr, const PT_NODE * arg1, PT_NODE * arg2);
static bool pt_string_constant_read_number (PARSER_CONTEXT * parser, PT_NODE * value, DB_VALUE * number);
static bool pt_string_constant_to_number (PARSER_CONTEXT * parser, PT_NODE * value, PT_TYPE_ENUM column_type,
					  DB_VALUE * number, bool * is_exact);
static int pt_string_constant_to_numeric_value (PARSER_CONTEXT * parser, PT_NODE * value, PT_TYPE_ENUM column_type);
static bool pt_string_constants_fit (PARSER_CONTEXT * parser, const std::vector < PT_NODE * >&strings,
				     PT_TYPE_ENUM type);
static int pt_number_column_constants_type (PARSER_CONTEXT * parser, PT_OP_TYPE op, PT_TYPE_ENUM column_type,
					    PT_NODE * value1, PT_NODE * value2, bool is_list, PT_TYPE_ENUM * eq_type);
static bool pt_is_range_comp_op (const PT_OP_TYPE op);
static bool pt_is_range_expression (const PT_OP_TYPE op);
static bool pt_are_unmatchable_types (const PT_ARG_TYPE def_type, const PT_TYPE_ENUM op_type);
static PT_TYPE_ENUM pt_get_equivalent_type_with_op (const PT_ARG_TYPE def_type, const PT_TYPE_ENUM arg_type,
						    PT_OP_TYPE op);
static PT_NODE *pt_evaluate_new_data_type (const PT_TYPE_ENUM old_type, const PT_TYPE_ENUM new_type,
					   PT_NODE * data_type);
static PT_TYPE_ENUM pt_get_common_collection_type (const PT_NODE * set, bool * is_multitype);
static bool pt_is_collection_of_type (const PT_NODE * collection, const PT_TYPE_ENUM collection_type,
				      const PT_TYPE_ENUM element_type);
static bool pt_is_symmetric_type (const PT_TYPE_ENUM type_enum);
static PT_NODE *pt_propagate_types (PARSER_CONTEXT * parser, PT_NODE * expr, PT_NODE * otype1, PT_NODE * otype2);
static int pt_union_sets (PARSER_CONTEXT * parser, TP_DOMAIN * domain, DB_VALUE * set1, DB_VALUE * set2,
			  DB_VALUE * result, PT_NODE * o2);
static int pt_difference_sets (PARSER_CONTEXT * parser, TP_DOMAIN * domain, DB_VALUE * set1, DB_VALUE * set2,
			       DB_VALUE * result, PT_NODE * o2);
static int pt_product_sets (PARSER_CONTEXT * parser, TP_DOMAIN * domain, DB_VALUE * set1, DB_VALUE * set2,
			    DB_VALUE * result, PT_NODE * o2);
static PT_NODE *pt_to_false_subquery (PARSER_CONTEXT * parser, PT_NODE * node);
static bool pt_has_false_subquery_operand (PT_NODE * expr);
static PT_NODE *pt_eval_recursive_expr_type (PARSER_CONTEXT * parser, PT_NODE * gl_expr);
static PT_NODE *pt_eval_type_pre (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk);
static void pt_mark_filter_terms (PT_NODE * cond);
static void pt_mark_filter_spine (PT_NODE * node);
static PT_NODE *pt_eval_type (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk);
static PT_NODE *pt_fold_constants_pre (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk);
static PT_NODE *pt_fold_constants_post (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk);
static void pt_chop_to_one_select_item (PARSER_CONTEXT * parser, PT_NODE * node);
static bool pt_is_int_value_at_least (PT_NODE * node, DB_BIGINT min_value);
static bool pt_exists_limit_is_removable (PT_NODE * node);
static void pt_remove_exists_limit (PARSER_CONTEXT * parser, PT_NODE * node);
static bool pt_query_has_intersect_or_difference (PT_NODE * node);
static void pt_record_host_var_bind_domain (PARSER_CONTEXT * parser, const PT_NODE * hv_node);
static void pt_preset_hostvar_domain (PARSER_CONTEXT * parser, PT_NODE * hv_node, bool record_bind_domain);
static int pt_coerce_auto_param_as_literal (PARSER_CONTEXT * parser, PT_NODE * hv_node, PT_TYPE_ENUM desired_type,
					    PT_NODE * data_type);
static bool pt_is_able_to_determine_return_type (const PT_OP_TYPE op);
static PT_NODE *pt_eval_expr_type (PARSER_CONTEXT * parser, PT_NODE * node);
static PT_NODE *pt_eval_opt_type (PARSER_CONTEXT * parser, PT_NODE * node);
static PT_TYPE_ENUM pt_common_type_op (PT_TYPE_ENUM t1, PT_OP_TYPE op, PT_TYPE_ENUM t2);
static int pt_upd_domain_info (PARSER_CONTEXT * parser, PT_NODE * arg1, PT_NODE * arg2, PT_OP_TYPE op,
			       PT_TYPE_ENUM common_type, PT_NODE * node);
static int pt_coerce_continued_case (PARSER_CONTEXT * parser, PT_NODE * prev, PT_TYPE_ENUM common_type);
static int pt_check_and_coerce_to_time (PARSER_CONTEXT * parser, PT_NODE * src);
static int pt_check_and_coerce_to_date (PARSER_CONTEXT * parser, PT_NODE * src);
static int pt_coerce_str_to_time_date_utime_datetime (PARSER_CONTEXT * parser, PT_NODE * src,
						      PT_TYPE_ENUM * result_type);
static int pt_coerce_3args (PARSER_CONTEXT * parser, PT_NODE * arg1, PT_NODE * arg2, PT_NODE * arg3);

static PT_NODE *pt_eval_function_type (PARSER_CONTEXT * parser, PT_NODE * node);
static PT_NODE *pt_eval_method_call_type (PARSER_CONTEXT * parser, PT_NODE * node);
static PT_NODE *pt_fold_const_expr (PARSER_CONTEXT * parser, PT_NODE * expr, void *arg);
static PT_NODE *pt_fold_const_function (PARSER_CONTEXT * parser, PT_NODE * func);
static const char *pt_class_name (const PT_NODE * type);
static int pt_set_default_data_type (PARSER_CONTEXT * parser, PT_TYPE_ENUM type, PT_NODE ** dtp);
static bool pt_is_explicit_coerce_allowed_for_default_value (PARSER_CONTEXT * parser, PT_TYPE_ENUM data_type,
							     PT_TYPE_ENUM desired_type);
static void pt_cast_error (PARSER_CONTEXT * parser, PT_NODE * node, PT_TYPE_ENUM type);
static int pt_coerce_value_internal (PARSER_CONTEXT * parser, PT_NODE * src, PT_NODE * dest,
				     PT_TYPE_ENUM desired_type, PT_NODE * data_type, bool check_string_precision,
				     bool implicit_coercion);
#if defined(ENABLE_UNUSED_FUNCTION)
static int generic_func_casecmp (const void *a, const void *b);
static void init_generic_funcs (void);
#endif /* ENABLE_UNUSED_FUNCTION */
static PT_NODE *pt_compare_bounds_to_value (PARSER_CONTEXT * parser, PT_NODE * expr, PT_OP_TYPE op,
					    PT_TYPE_ENUM lhs_type, DB_VALUE * rhs_val, PT_TYPE_ENUM rhs_type);
static PT_TYPE_ENUM pt_get_common_datetime_type (PARSER_CONTEXT * parser, PT_TYPE_ENUM common_type,
						 PT_TYPE_ENUM arg1_type, PT_TYPE_ENUM arg2_type, PT_NODE * arg1,
						 PT_NODE * arg2);
static int pt_character_length_for_node (PT_NODE * node, const PT_TYPE_ENUM coerce_type);
static int pt_evaluate_length_as_varchar (PARSER_CONTEXT * parser, PT_OP_TYPE op, DB_VALUE * arg,
					  PT_NODE * arg_node, DB_VALUE * result);
static PT_NODE *pt_wrap_expr_w_exp_dom_cast (PARSER_CONTEXT * parser, PT_NODE * expr);
static bool pt_is_op_with_forced_common_type (PT_OP_TYPE op);
static bool pt_check_const_fold_op_w_args (PT_OP_TYPE op, DB_VALUE * arg1, DB_VALUE * arg2, DB_VALUE * arg3,
					   TP_DOMAIN * domain);
static bool pt_limit_sum_overflows (const PT_NODE * expr, DB_VALUE * arg1, DB_VALUE * arg2, TP_DOMAIN * domain);
static bool pt_is_range_or_comp (PT_OP_TYPE op);
static bool pt_is_op_w_collation (const PT_OP_TYPE op);
static COLLATION_RESULT pt_get_collation_info_for_collection_type (PARSER_CONTEXT * parser, const PT_NODE * node,
								   PT_COLL_INFER * coll_infer);
static COLLATION_RESULT pt_get_collation_of_collection (PARSER_CONTEXT * parser, const PT_NODE * node,
							PT_COLL_INFER * coll_infer, const bool is_inner_collection,
							bool * is_first_element);
static PT_NODE *pt_coerce_node_collection_of_collection (PARSER_CONTEXT * parser, PT_NODE * node, const int coll_id,
							 const INTL_CODESET codeset, bool force_mode,
							 bool use_collate_modifier, PT_TYPE_ENUM wrap_type_for_maybe,
							 PT_TYPE_ENUM wrap_type_collection);
static int pt_check_expr_collation (PARSER_CONTEXT * parser, PT_NODE ** node);
static bool pt_is_collation_cast_of_maybe (const PT_NODE * node);
static int pt_check_recursive_expr_collation (PARSER_CONTEXT * parser, PT_NODE ** node);
static PT_NODE *pt_node_to_enumeration_expr (PARSER_CONTEXT * parser, PT_NODE * data_type, PT_NODE * node);
static PT_NODE *pt_select_list_to_enumeration_expr (PARSER_CONTEXT * parser, PT_NODE * data_type, PT_NODE * node);
static bool pt_is_enumeration_special_comparison (PT_NODE * arg1, PT_OP_TYPE op, PT_NODE * arg2);
static PT_NODE *pt_fix_enumeration_comparison (PARSER_CONTEXT * parser, PT_NODE * expr);
static PT_TYPE_ENUM pt_get_common_arg_type_of_width_bucket (PARSER_CONTEXT * parser, PT_NODE * node);
static bool pt_is_const_foldable_width_bucket (PARSER_CONTEXT * parser, PT_NODE * expr);
static PT_TYPE_ENUM pt_wrap_type_for_collation (const PT_NODE * arg1, const PT_NODE * arg2, const PT_NODE * arg3,
						PT_TYPE_ENUM * wrap_type_collection);
static void pt_fix_arguments_collation_flag (PT_NODE * expr);
static void pt_hv_consistent_data_type_with_domain (PARSER_CONTEXT * parser, PT_NODE * node);
static void pt_update_host_var_data_type (PARSER_CONTEXT * parser, PT_NODE * hv_node);
static bool pt_cast_needs_wrap_for_collation (PT_NODE * node, const INTL_CODESET codeset);
static bool pt_is_dblink_related (PT_NODE * p);

static PT_ALLOW_DEFAULT pt_get_op_allow_default (PT_OP_TYPE op);

/* the operators a DEFAULT expression is transparent through: a cast, and the holder of a function call; neither has
 * a signature, and their operand decides */
#define PT_IS_DEFAULT_TRANSPARENT_OP(op) ((op) == PT_CAST || (op) == PT_FUNCTION_HOLDER)

/*
 * pt_get_op_allow_default () - whether an operator may appear in a column DEFAULT
 *   return: the allow_default all the overloads of the operator share, UNSET if they differ or the operator has no
 *	     signature
 *   op(in): operator
 *
 * allow_default is a rule of the code, not of an overload: the completeness gate checks that the overloads agree.
 */
static PT_ALLOW_DEFAULT
pt_get_op_allow_default (PT_OP_TYPE op)
{
  EXPRESSION_DEFINITION def;
  PT_ALLOW_DEFAULT allow;
  int i;

  if (!pt_get_expression_definition (op, &def) || def.overloads_count <= 0)
    {
      return PT_ALLOW_DEFAULT_UNSET;
    }

  allow = def.overloads[0].prop.allow_default;
  for (i = 1; i < def.overloads_count; i++)
    {
      if (def.overloads[i].prop.allow_default != allow)
	{
	  return PT_ALLOW_DEFAULT_UNSET;
	}
    }
  return allow;
}

/*
 * pt_find_default_not_allowed () - the first node of a DEFAULT expression that may not appear in a column DEFAULT
 *   return: the node, NULL if the whole tree is allowed
 *   node(in): expression tree (a single value, not a list)
 *
 * Decided by code (pt_get_op_allow_default, pt_get_func_allow_default), so it needs no type checking and runs
 * before it: constant folding can dissolve a node into a literal and erase the evidence.  A literal is allowed, a
 * cast and the holder of a function call are transparent, and anything else (a name, a host variable, a query, a
 * held-back or forbidden operator or function) is not.
 * pt_find_not_value_expr_form walks the same shapes for a stored procedure parameter: keep the two in step.
 */
PT_NODE *
pt_find_default_not_allowed (PT_NODE * node)
{
  PT_NODE *found, *arg;

  if (node == NULL)
    {
      return NULL;
    }

  switch (node->node_type)
    {
    case PT_VALUE:
      return NULL;

    case PT_EXPR:
      if (!PT_IS_DEFAULT_TRANSPARENT_OP (node->info.expr.op)
	  && pt_get_op_allow_default (node->info.expr.op) != PT_DEFAULT_ALLOWED)
	{
	  return node;
	}
      found = pt_find_default_not_allowed (node->info.expr.arg1);
      if (found == NULL)
	{
	  found = pt_find_default_not_allowed (node->info.expr.arg2);
	}
      if (found == NULL)
	{
	  found = pt_find_default_not_allowed (node->info.expr.arg3);
	}
      return found;

    case PT_FUNCTION:
      if (pt_get_func_allow_default (node->info.function.function_type) != PT_DEFAULT_ALLOWED)
	{
	  return node;
	}
      for (arg = node->info.function.arg_list; arg != NULL; arg = arg->next)
	{
	  found = pt_find_default_not_allowed (arg);
	  if (found != NULL)
	    {
	      return found;
	    }
	}
      return NULL;

    default:
      return node;
    }
}

/*
 * pt_get_expr_tree_volatility () - effective volatility of an expression tree
 *   return: bottom-up MAX volatility over the tree
 *   node(in): expression tree (a single value, not a list), type-checked or restored from a Compact DEFAULT Tree
 *   unclassified_node(out): the first node found whose volatility is UNSET
 *			     (unclassified operator, function, or a node type this
 *			     walk does not understand); left untouched otherwise
 *
 * Literals are IMMUTABLE; an operator or function node is the MAX of its own volatility and its operands'.  Its own
 * volatility is the one of the overload type checking matched for its argument types (expr_volatility), so RAND ()
 * and RAND (seed) differ; there is no fallback to the code.  A cast is transparent, except that one into or out of a
 * type with a time zone is STABLE.  An operator that typed as NULL without matching an overload (a NULL argument) is
 * the constant NULL.  Anything not classified yields UNSET, which
 * taints the whole result so the caller will not fold it.  A pure query: no diagnosis here -- the caller reports
 * the recorded node.
 */
PT_VOLATILITY
pt_get_expr_tree_volatility (PT_NODE * node, PT_NODE ** unclassified_node)
{
  PT_VOLATILITY v;

  assert (unclassified_node != NULL);

  if (node == NULL)
    {
      /* a missing operand is the neutral element of MAX-propagation */
      return PT_VOLATILITY_IMMUTABLE;
    }

  switch (node->node_type)
    {
    case PT_VALUE:
      return PT_VOLATILITY_IMMUTABLE;

    case PT_EXPR:
      if (PT_IS_DEFAULT_TRANSPARENT_OP (node->info.expr.op))
	{
	  /* the holder keeps the PT_FUNCTION in arg1; a cast adds no volatility of its own, but one into or out of
	   * a type with a time zone may read the session time zone (a value without a zone takes it, an LTZ value
	   * is seen in it) */
	  v = pt_get_expr_tree_volatility (node->info.expr.arg1, unclassified_node);
	  if (node->info.expr.op == PT_CAST && node->info.expr.arg1 != NULL
	      && (PT_IS_DATE_TIME_WITH_TZ_TYPE (node->type_enum)
		  || PT_IS_DATE_TIME_WITH_TZ_TYPE (node->info.expr.arg1->type_enum)))
	    {
	      v = pt_volatility_max (v, PT_VOLATILITY_STABLE);
	    }
	  return v;
	}
      v = node->info.expr.expr_volatility;
      if (v == PT_VOLATILITY_UNSET && node->type_enum == PT_TYPE_NULL)
	{
	  v = PT_VOLATILITY_IMMUTABLE;
	}
      if (v == PT_VOLATILITY_UNSET && *unclassified_node == NULL)
	{
	  /* record the unclassified operator itself; a parent tainted only through
	   * MAX-propagation keeps its own (set) volatility and is not recorded */
	  *unclassified_node = node;
	}
      v = pt_volatility_max (v, pt_get_expr_tree_volatility (node->info.expr.arg1, unclassified_node));
      v = pt_volatility_max (v, pt_get_expr_tree_volatility (node->info.expr.arg2, unclassified_node));
      v = pt_volatility_max (v, pt_get_expr_tree_volatility (node->info.expr.arg3, unclassified_node));
      return v;

    case PT_FUNCTION:
      {
	PT_NODE *arg;

	v = node->info.function.expr_volatility;
	if (v == PT_VOLATILITY_UNSET && *unclassified_node == NULL)
	  {
	    *unclassified_node = node;
	  }
	for (arg = node->info.function.arg_list; arg != NULL; arg = arg->next)
	  {
	    v = pt_volatility_max (v, pt_get_expr_tree_volatility (arg, unclassified_node));
	  }
	return v;
      }

    default:
      /* names (column refs), host vars, sub-queries: not classified for DEFAULT
       * folding in this scope */
      if (*unclassified_node == NULL)
	{
	  *unclassified_node = node;
	}
      return PT_VOLATILITY_UNSET;
    }
}

/*
 * pt_get_expression_definition () - get the expression definition for the
 *				     expression op.
 *   return: true if the expression has a definition, false otherwise
 *   op(in)	: the expression operator
 *   def(in/out): the expression definition
 */
static bool
pt_get_expression_definition (const PT_OP_TYPE op, EXPRESSION_DEFINITION * def)
{
  EXPRESSION_SIGNATURE sig;
  int num;

  assert (def != NULL);

  def->op = op;

  sig.arg1_type.type = pt_arg_type::NORMAL;
  sig.arg1_type.val.type = PT_TYPE_NONE;

  sig.arg2_type.type = pt_arg_type::NORMAL;
  sig.arg2_type.val.type = PT_TYPE_NONE;

  sig.arg3_type.type = pt_arg_type::NORMAL;
  sig.arg3_type.val.type = PT_TYPE_NONE;

  sig.return_type.type = pt_arg_type::NORMAL;
  sig.return_type.val.type = PT_TYPE_NONE;

  /* default: the overload is held back (unclassified).  A reviewed case sets sig.prop before storing each
   * overload. */
  sig.prop.volatility = PT_VOLATILITY_UNSET;
  sig.prop.si_requirement = PT_SI_NONE;
  sig.prop.allow_default = PT_ALLOW_DEFAULT_UNSET;

  switch (op)
    {
    case PT_AND:
    case PT_OR:
    case PT_XOR:
      num = 0;

      /* one overload */

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_LOGICAL;

      /* arg2 */
      sig.arg2_type.type = pt_arg_type::NORMAL;
      sig.arg2_type.val.type = PT_TYPE_LOGICAL;

      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_LOGICAL;

      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_NOT:
      num = 0;

      /* one overload */

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_LOGICAL;

      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_LOGICAL;

      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_ACOS:
    case PT_ASIN:
    case PT_ATAN:
    case PT_COS:
    case PT_COT:
    case PT_DEGREES:
    case PT_EXP:
    case PT_LN:
    case PT_LOG10:
    case PT_LOG2:
    case PT_SQRT:
    case PT_RADIANS:
    case PT_SIN:
    case PT_TAN:
      num = 0;

      /* one overload */

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_DOUBLE;

      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_DOUBLE;

      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_ABS:
      num = 0;

      /* one overload */

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_NUMBER;

      /* return type */
      sig.return_type.type = pt_arg_type::GENERIC;
      sig.return_type.val.generic_type = PT_GENERIC_TYPE_NUMBER;

      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_ATAN2:
    case PT_LOG:
    case PT_POWER:
      num = 0;

      /* one overload */

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_DOUBLE;

      /* arg2 */
      sig.arg2_type.type = pt_arg_type::NORMAL;
      sig.arg2_type.val.type = PT_TYPE_DOUBLE;

      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_DOUBLE;

      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_RAND:
      num = 0;
      sig.prop.allow_default = PT_DEFAULT_ALLOWED;

      /* RAND (): one value for the whole statement */
      sig.prop.volatility = PT_VOLATILITY_STABLE;

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_NONE;

      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_INTEGER;

      def->overloads[num++] = sig;

      /* RAND (seed): the next value of its sequence on every evaluation */
      sig.prop.volatility = PT_VOLATILITY_VOLATILE;

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_INTEGER;

      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_INTEGER;

      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_RANDOM:
      num = 0;

      /* row-level random: both overloads (with or without a seed) recompute on
       * every evaluation, so the whole operator is VOLATILE */
      sig.prop.volatility = PT_VOLATILITY_VOLATILE;
      sig.prop.allow_default = PT_DEFAULT_ALLOWED;

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_NONE;

      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_INTEGER;

      def->overloads[num++] = sig;

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_INTEGER;

      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_INTEGER;

      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_DRAND:
      num = 0;
      sig.prop.allow_default = PT_DEFAULT_ALLOWED;

      /* DRAND (seed): the next value of its sequence on every evaluation */
      sig.prop.volatility = PT_VOLATILITY_VOLATILE;

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_INTEGER;

      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_DOUBLE;

      def->overloads[num++] = sig;

      /* DRAND (): one value for the whole statement */
      sig.prop.volatility = PT_VOLATILITY_STABLE;

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_NONE;

      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_DOUBLE;

      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_DRANDOM:
      num = 0;

      /* row-level random: both overloads (with or without a seed) recompute on
       * every evaluation, so the whole operator is VOLATILE */
      sig.prop.volatility = PT_VOLATILITY_VOLATILE;
      sig.prop.allow_default = PT_DEFAULT_ALLOWED;

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_INTEGER;

      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_DOUBLE;

      def->overloads[num++] = sig;

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_NONE;

      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_DOUBLE;

      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_BIT_AND:
    case PT_BIT_XOR:
    case PT_BIT_OR:
    case PT_BITSHIFT_LEFT:
    case PT_BITSHIFT_RIGHT:
      num = 0;

      /* one overload */

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_BIGINT;

      /* arg2 */
      sig.arg2_type.type = pt_arg_type::NORMAL;
      sig.arg2_type.val.type = PT_TYPE_BIGINT;

      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_BIGINT;

      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_BIT_LENGTH:
    case PT_OCTET_LENGTH:
      num = 0;

      /* two overloads */
      /* arg1 */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_STRING;

      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_INTEGER;
      def->overloads[num++] = sig;

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_BIT;
      /* return type */
      def->overloads[num++] = sig;

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_BFILE;
      /* return type */
      def->overloads[num++] = sig;

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_BLOB;
      /* return type */
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_BIT_COUNT:
      num = 0;

      /* one overload */

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_NUMBER;

      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_INTEGER;

      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_BIT_NOT:
      num = 0;

      /* one overload */

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_BIGINT;

      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_BIGINT;

      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_BETWEEN:
    case PT_NOT_BETWEEN:
      num = 0;

      /* one overload */

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_ANY;

      /* arg2 */
      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_ANY;

      /* arg3 */
      sig.arg3_type.type = pt_arg_type::GENERIC;
      sig.arg3_type.val.generic_type = PT_GENERIC_TYPE_ANY;

      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_LOGICAL;

      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_LIKE:
    case PT_NOT_LIKE:
      num = 0;

      /* four overloads */

      /* BOOL PT_LIKE([VAR]CHAR, [VAR]CHAR); */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_CHAR;

      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_CHAR;

      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_LOGICAL;

      def->overloads[num++] = sig;

      /* BOOL PT_LIKE([VAR]CHAR, [VAR]CHAR, [VAR]CHAR); */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_CHAR;

      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_CHAR;

      sig.arg3_type.type = pt_arg_type::GENERIC;
      sig.arg3_type.val.generic_type = PT_GENERIC_TYPE_CHAR;

      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_LOGICAL;

      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_RLIKE:
    case PT_NOT_RLIKE:
    case PT_RLIKE_BINARY:
    case PT_NOT_RLIKE_BINARY:
      num = 0;

      /* two overloads */

      /* BOOL PT_RLIKE([VAR]CHAR, [VAR]CHAR, INT); */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_CHAR;

      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_CHAR;

      sig.arg3_type.type = pt_arg_type::NORMAL;
      sig.arg3_type.val.type = PT_TYPE_INTEGER;

      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_LOGICAL;

      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_CEIL:
    case PT_FLOOR:
      num = 0;

      /* one overload */

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_NUMBER;

      /* return type */
      sig.return_type.type = pt_arg_type::GENERIC;
      sig.return_type.val.generic_type = PT_GENERIC_TYPE_NUMBER;

      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_CHR:
      num = 0;

      /* one overload */

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_NUMBER;

      /* arg2 */
      sig.arg2_type.type = pt_arg_type::NORMAL;
      sig.arg2_type.val.type = PT_TYPE_INTEGER;

      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_VARCHAR;

      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_CHAR_LENGTH:
      num = 0;

      /* one overload */

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_STRING;

      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_INTEGER;

      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_REPEAT:
      num = 0;

      /* one overload */

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_STRING;

      /* arg2 */
      sig.arg2_type.type = pt_arg_type::NORMAL;
      sig.arg2_type.val.type = PT_TYPE_INTEGER;

      /* return type */
      sig.return_type.type = pt_arg_type::GENERIC;
      sig.return_type.val.generic_type = PT_GENERIC_TYPE_STRING_VARYING;

      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_ADD_MONTHS:
      num = 0;

      /* one overload */
      /* arg1 */
      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_DATE;

      /* arg2 */
      sig.arg2_type.type = pt_arg_type::NORMAL;
      sig.arg2_type.val.type = PT_TYPE_INTEGER;

      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_DATE;

      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_FROMDAYS:
      num = 0;

      /* two overload */

      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_STRING_VARYING;
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_DATE;
      def->overloads[num++] = sig;

      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_INTEGER;
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_DATE;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_LOWER:
    case PT_UPPER:
      num = 0;

      /* one overload */

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_STRING;

      /* return type */
      sig.return_type.type = pt_arg_type::GENERIC;
      sig.return_type.val.generic_type = PT_GENERIC_TYPE_STRING;

      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_HEX:
      num = 0;

      /* three overloads */

      /* HEX (STRING) */
      /* arg1 */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_STRING;
      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_VARCHAR;
      def->overloads[num++] = sig;

      /* HEX (NUMBER) */
      /* arg1 */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_NUMBER;
      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_VARCHAR;
      def->overloads[num++] = sig;

      /* HEX (BIT) */
      /* arg1 */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_BIT;
      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_VARCHAR;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_ASCII:
      num = 0;

      /* two overloads */

      /* ASCII (STRING) */
      /* arg1 */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_STRING;
      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_SMALLINT;
      def->overloads[num++] = sig;

      /* ASCII (BIT) */
      /* arg1 */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_BIT;
      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_SMALLINT;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_CONV:
      num = 0;

      /* three overloads */

      /* CONV(NUMBER, SMALLINT, SMALLINT) */
      /* arg1 */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_NUMBER;
      /* arg2 */
      sig.arg2_type.type = pt_arg_type::NORMAL;
      sig.arg2_type.val.type = PT_TYPE_SMALLINT;
      /* arg3 */
      sig.arg3_type.type = pt_arg_type::NORMAL;
      sig.arg3_type.val.type = PT_TYPE_SMALLINT;
      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_VARCHAR;
      def->overloads[num++] = sig;

      /* CONV(VARCHAR, SMALLINT, SMALLINT) */
      /* arg1 */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_STRING;
      /* arg2 */
      sig.arg2_type.type = pt_arg_type::NORMAL;
      sig.arg2_type.val.type = PT_TYPE_SMALLINT;
      /* arg3 */
      sig.arg3_type.type = pt_arg_type::NORMAL;
      sig.arg3_type.val.type = PT_TYPE_SMALLINT;
      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_VARCHAR;
      def->overloads[num++] = sig;

      /* CONV(BIT, SMALLINT, SMALLINT) */
      /* arg1 */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_BIT;
      /* arg2 */
      sig.arg2_type.type = pt_arg_type::NORMAL;
      sig.arg2_type.val.type = PT_TYPE_SMALLINT;
      /* arg3 */
      sig.arg3_type.type = pt_arg_type::NORMAL;
      sig.arg3_type.val.type = PT_TYPE_SMALLINT;
      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_VARCHAR;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_DATEF:
    case PT_REVERSE:
      num = 0;

      /* one overload */

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_STRING;

      /* return type */
      sig.return_type.type = pt_arg_type::GENERIC;
      sig.return_type.val.generic_type = PT_GENERIC_TYPE_STRING_VARYING;

      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;
    case PT_DISK_SIZE:
      num = 0;

      /* one overload */

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_ANY;

      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_INTEGER;

      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;
    case PT_LIKE_LOWER_BOUND:
    case PT_LIKE_UPPER_BOUND:
      num = 0;

      /* two overloads */

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_CHAR;
      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_VARCHAR;
      def->overloads[num++] = sig;

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_CHAR;
      /* arg2 */
      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_CHAR;
      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_VARCHAR;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_BIN:
      num = 0;

      /* one overload */

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_BIGINT;
      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_VARCHAR;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_ADDTIME:
      num = 0;

      /* 12 overloads */

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_DATETIME;
      /* arg2 */
      sig.arg2_type.type = pt_arg_type::NORMAL;
      sig.arg2_type.val.type = PT_TYPE_TIME;
      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_DATETIME;
      def->overloads[num++] = sig;

      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_DATETIMELTZ;
      /* arg2 */
      sig.arg2_type.type = pt_arg_type::NORMAL;
      sig.arg2_type.val.type = PT_TYPE_TIME;
      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_DATETIMELTZ;
      def->overloads[num++] = sig;

      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_DATETIMETZ;
      /* arg2 */
      sig.arg2_type.type = pt_arg_type::NORMAL;
      sig.arg2_type.val.type = PT_TYPE_TIME;
      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_DATETIMETZ;
      def->overloads[num++] = sig;

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_TIMESTAMP;
      /* arg2 */
      sig.arg2_type.type = pt_arg_type::NORMAL;
      sig.arg2_type.val.type = PT_TYPE_TIME;
      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_DATETIME;
      def->overloads[num++] = sig;

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_TIMESTAMPLTZ;
      /* arg2 */
      sig.arg2_type.type = pt_arg_type::NORMAL;
      sig.arg2_type.val.type = PT_TYPE_TIME;
      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_DATETIMELTZ;
      def->overloads[num++] = sig;

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_TIMESTAMPTZ;
      /* arg2 */
      sig.arg2_type.type = pt_arg_type::NORMAL;
      sig.arg2_type.val.type = PT_TYPE_TIME;
      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_DATETIMETZ;
      def->overloads[num++] = sig;

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_STRING;
      /* arg2 */
      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_STRING;
      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_VARCHAR;
      def->overloads[num++] = sig;

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_STRING;
      /* arg2 */
      sig.arg2_type.type = pt_arg_type::NORMAL;
      sig.arg2_type.val.type = PT_TYPE_TIME;
      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_VARCHAR;
      def->overloads[num++] = sig;

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_DATE;
      /* arg2 */
      sig.arg2_type.type = pt_arg_type::NORMAL;
      sig.arg2_type.val.type = PT_TYPE_TIME;
      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_DATETIME;
      def->overloads[num++] = sig;

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_TIME;
      /* arg2 */
      sig.arg2_type.type = pt_arg_type::NORMAL;
      sig.arg2_type.val.type = PT_TYPE_TIME;
      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_TIME;
      def->overloads[num++] = sig;

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_TIME;
      /* arg2 */
      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_STRING;
      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_TIME;
      def->overloads[num++] = sig;

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_MAYBE;
      /* arg2 */
      sig.arg2_type.type = pt_arg_type::NORMAL;
      sig.arg2_type.val.type = PT_TYPE_TIME;
      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_MAYBE;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_TRIM:
    case PT_LTRIM:
    case PT_RTRIM:
      num = 0;

      /* two overloads */

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_STRING;
      /* return type */
      sig.return_type.type = pt_arg_type::GENERIC;
      sig.return_type.val.generic_type = PT_GENERIC_TYPE_STRING_VARYING;
      def->overloads[num++] = sig;

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_STRING;
      /* arg2 */
      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_STRING;
      /* return type */
      sig.return_type.type = pt_arg_type::GENERIC;
      sig.return_type.val.generic_type = PT_GENERIC_TYPE_STRING_VARYING;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_MAKEDATE:
      num = 0;

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_STRING_VARYING;
      /* arg2 */
      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_STRING_VARYING;
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_DATE;
      def->overloads[num++] = sig;

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_INTEGER;
      /* arg2 */
      sig.arg2_type.type = pt_arg_type::NORMAL;
      sig.arg2_type.val.type = PT_TYPE_INTEGER;
      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_DATE;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_MAKETIME:
      num = 0;

      /* two overloads */

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_STRING_VARYING;
      /* arg2 */
      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_STRING_VARYING;
      /* arg3 */
      sig.arg3_type.type = pt_arg_type::GENERIC;
      sig.arg3_type.val.generic_type = PT_GENERIC_TYPE_STRING_VARYING;
      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_TIME;
      def->overloads[num++] = sig;

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_INTEGER;
      /* arg2 */
      sig.arg2_type.type = pt_arg_type::NORMAL;
      sig.arg2_type.val.type = PT_TYPE_INTEGER;
      /* arg3 */
      sig.arg3_type.type = pt_arg_type::NORMAL;
      sig.arg3_type.val.type = PT_TYPE_INTEGER;
      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_TIME;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_SECTOTIME:
      num = 0;

      /* two overloads */

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_STRING_VARYING;
      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_TIME;
      def->overloads[num++] = sig;

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_INTEGER;
      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_TIME;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_YEARF:
    case PT_DAYF:
    case PT_MONTHF:
    case PT_DAYOFMONTH:
    case PT_DAYOFWEEK:
    case PT_DAYOFYEAR:
    case PT_QUARTERF:
    case PT_TODAYS:
    case PT_WEEKDAY:
      num = 0;

      /* two overloads */

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_STRING_VARYING;
      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_INTEGER;
      def->overloads[num++] = sig;

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_DATE;
      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_INTEGER;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_LAST_DAY:
      num = 0;

      /* one overload */

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_DATE;

      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_DATE;

      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_CONCAT:
    case PT_SYS_CONNECT_BY_PATH:
      num = 0;
      if (op == PT_SYS_CONNECT_BY_PATH)
	{
	  /* reads the rows of a hierarchical query, which a DEFAULT has none of */
	  sig.prop.allow_default = PT_DEFAULT_NOT_ALLOWED;
	}
      else
	{
	  sig.prop.volatility = PT_VOLATILITY_IMMUTABLE;
	  sig.prop.allow_default = PT_DEFAULT_ALLOWED;
	}

      /* two overloads */

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_CHAR;
      /* arg2 */
      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_CHAR;
      /* return type */
      sig.return_type.type = pt_arg_type::GENERIC;
      sig.return_type.val.generic_type = PT_GENERIC_TYPE_STRING_VARYING;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_CONCAT_WS:
      num = 0;

      /* two overloads */

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_CHAR;
      /* arg2 */
      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_CHAR;
      /* arg3 */
      sig.arg3_type.type = pt_arg_type::GENERIC;
      sig.arg3_type.val.generic_type = PT_GENERIC_TYPE_CHAR;
      /* return type */
      sig.return_type.type = pt_arg_type::GENERIC;
      sig.return_type.val.generic_type = PT_GENERIC_TYPE_STRING_VARYING;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_SYS_GUID:
      num = 0;

      /* row-determined: a fresh GUID on every evaluation */
      sig.prop.volatility = PT_VOLATILITY_VOLATILE;
      sig.prop.allow_default = PT_DEFAULT_ALLOWED;

      /* one overload: no arguments, just a return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_VARCHAR;

      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_DATABASE:
    case PT_SCHEMA:
    case PT_VERSION:
    case PT_CURRENT_USER:
    case PT_LIST_DBS:
    case PT_USER:
      num = 0;

      /* session dependent: constant within a statement, not foldable at DDL time */
      if (op == PT_LIST_DBS)
	{
	  /* the client cannot evaluate it */
	  sig.prop.allow_default = PT_DEFAULT_NOT_ALLOWED;
	}
      else
	{
	  sig.prop.volatility = PT_VOLATILITY_STABLE;
	  sig.prop.allow_default = PT_DEFAULT_ALLOWED;
	}

      /* one overload */

      /* no arguments, just a return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_VARCHAR;

      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_UUID:
      num = 0;

      /* row-determined: a fresh UUID on every evaluation */
      sig.prop.volatility = PT_VOLATILITY_VOLATILE;
      sig.prop.allow_default = PT_DEFAULT_ALLOWED;

      /* first overload: UUID() -> BIT (defaults to UUID(4)) */
      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_NONE;
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_BIT;

      def->overloads[num++] = sig;

      /* second overload: UUID(int) -> BIT */
      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_INTEGER;
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_BIT;

      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_LOCAL_TRANSACTION_ID:
      num = 0;

      /* one overload */

      /* no arguments, just a return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_INTEGER;

      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_CURRENT_VALUE:
      num = 0;

      /* one overload */

      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_STRING;

      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_NUMERIC;

      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_CURRENT_VALUE_BY_OID:
      num = 0;

      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_OBJECT;

      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_NUMERIC;

      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_NEXT_VALUE:
      num = 0;

      /* one overload */

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_STRING;

      /* arg2 */
      sig.arg2_type.type = pt_arg_type::NORMAL;
      sig.arg2_type.val.type = PT_TYPE_INTEGER;

      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_NUMERIC;

      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_DATE_FORMAT:
      num = 0;

      /* two overloads */

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_STRING;
      /* arg2 */
      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_STRING;
      /* arg3 */
      sig.arg3_type.type = pt_arg_type::NORMAL;
      sig.arg3_type.val.type = PT_TYPE_INTEGER;
      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_VARCHAR;
      def->overloads[num++] = sig;

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_DATETIME;
      /* arg2 */
      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_STRING;
      /* arg3 */
      sig.arg3_type.type = pt_arg_type::NORMAL;
      sig.arg3_type.val.type = PT_TYPE_INTEGER;
      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_VARCHAR;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_TIME_FORMAT:
      num = 0;

      /* three overloads */

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_DATETIME;
      /* arg2 */
      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_STRING;
      /* arg3 */
      sig.arg3_type.type = pt_arg_type::NORMAL;
      sig.arg3_type.val.type = PT_TYPE_INTEGER;
      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_VARCHAR;
      def->overloads[num++] = sig;

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_CHAR;
      /* arg2 */
      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_STRING;
      /* arg3 */
      sig.arg3_type.type = pt_arg_type::NORMAL;
      sig.arg3_type.val.type = PT_TYPE_INTEGER;
      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_VARCHAR;
      def->overloads[num++] = sig;

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_ANY;
      /* arg2 */
      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_STRING;
      /* arg3 */
      sig.arg3_type.type = pt_arg_type::NORMAL;
      sig.arg3_type.val.type = PT_TYPE_INTEGER;
      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_VARCHAR;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_DIV:
    case PT_MOD:
      num = 0;

      sig.prop.volatility = PT_VOLATILITY_IMMUTABLE;
      sig.prop.allow_default = PT_DEFAULT_ALLOWED;

      /* one overload */

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_DISCRETE_NUMBER;
      /* arg2 */
      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_DISCRETE_NUMBER;

      sig.return_type.type = pt_arg_type::GENERIC;
      sig.return_type.val.generic_type = PT_GENERIC_TYPE_DISCRETE_NUMBER;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_DIVIDE:
    case PT_MODULUS:
      num = 0;

      sig.prop.volatility = PT_VOLATILITY_IMMUTABLE;
      sig.prop.allow_default = PT_DEFAULT_ALLOWED;

      /* one overload */

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_NUMBER;
      /* arg2 */
      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_NUMBER;

      sig.return_type.type = pt_arg_type::GENERIC;
      sig.return_type.val.generic_type = PT_GENERIC_TYPE_NUMBER;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_TIMES:
      num = 0;

      sig.prop.volatility = PT_VOLATILITY_IMMUTABLE;
      sig.prop.allow_default = PT_DEFAULT_ALLOWED;

      /* two overloads */

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_NUMBER;
      /* arg2 */
      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_NUMBER;

      sig.return_type.type = pt_arg_type::GENERIC;
      sig.return_type.val.generic_type = PT_GENERIC_TYPE_NUMBER;
      def->overloads[num++] = sig;

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_SEQUENCE;
      /* arg2 */
      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_SEQUENCE;

      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_MULTISET;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_PLUS:
      num = 0;

      /* arithmetic/string/collection addition is a pure function of its
       * operands -- same inputs always yield the same output. */
      sig.prop.volatility = PT_VOLATILITY_IMMUTABLE;
      sig.prop.allow_default = PT_DEFAULT_ALLOWED;

      /* number + number */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_NUMBER;
      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_NUMBER;
      sig.return_type.type = pt_arg_type::GENERIC;
      sig.return_type.val.generic_type = PT_GENERIC_TYPE_NUMBER;
      def->overloads[num++] = sig;

      if (prm_get_bool_value (PRM_ID_PLUS_AS_CONCAT))
	{
	  /* char + char */
	  sig.arg1_type.type = pt_arg_type::GENERIC;
	  sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_CHAR;
	  sig.arg2_type.type = pt_arg_type::GENERIC;
	  sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_CHAR;
	  sig.return_type.type = pt_arg_type::GENERIC;
	  sig.return_type.val.generic_type = PT_GENERIC_TYPE_STRING_VARYING;
	  def->overloads[num++] = sig;

	  /* bit + bit */
	  sig.arg1_type.type = pt_arg_type::GENERIC;
	  sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_BIT;
	  sig.arg2_type.type = pt_arg_type::GENERIC;
	  sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_BIT;
	  sig.return_type.type = pt_arg_type::GENERIC;
	  sig.return_type.val.generic_type = PT_GENERIC_TYPE_BIT;
	  def->overloads[num++] = sig;
	}

      /* collection + collection */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_SEQUENCE;
      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_SEQUENCE;
      sig.return_type.type = pt_arg_type::GENERIC;
      sig.return_type.val.generic_type = PT_GENERIC_TYPE_SEQUENCE;
      def->overloads[num++] = sig;

      def->overloads_count = num;

      break;

    case PT_MINUS:
      num = 0;

      sig.prop.volatility = PT_VOLATILITY_IMMUTABLE;
      sig.prop.allow_default = PT_DEFAULT_ALLOWED;

      /* 4 overloads */

      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_NUMBER;
      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_NUMBER;
      sig.return_type.type = pt_arg_type::GENERIC;
      sig.return_type.val.generic_type = PT_GENERIC_TYPE_NUMBER;
      def->overloads[num++] = sig;

      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_DATE;
      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_DATE;
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_BIGINT;
      def->overloads[num++] = sig;

      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_TIME;
      sig.arg2_type.type = pt_arg_type::NORMAL;
      sig.arg2_type.val.type = PT_TYPE_TIME;
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_BIGINT;
      def->overloads[num++] = sig;

      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_SEQUENCE;
      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_SEQUENCE;
      sig.return_type.type = pt_arg_type::GENERIC;
      sig.return_type.val.generic_type = PT_GENERIC_TYPE_SEQUENCE;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_HOURF:
    case PT_MINUTEF:
    case PT_SECONDF:
    case PT_TIMETOSEC:
      num = 0;

      /* 2 overloads */

      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_STRING_VARYING;
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_INTEGER;
      def->overloads[num++] = sig;

      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_TIME;
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_INTEGER;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_INSTR:
      num = 0;

      /* two overloads */

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_CHAR;
      /* arg2 */
      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_CHAR;
      /* arg3 */
      sig.arg3_type.type = pt_arg_type::NORMAL;
      sig.arg3_type.val.type = PT_TYPE_INTEGER;
      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_INTEGER;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_LEFT:
    case PT_RIGHT:
      num = 0;

      /* two overloads */

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_CHAR;
      /* arg2 */
      sig.arg2_type.type = pt_arg_type::NORMAL;
      sig.arg2_type.val.type = PT_TYPE_INTEGER;

      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_VARCHAR;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_LOCATE:
      num = 0;

      /* four overloads */

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_CHAR;
      /* arg2 */
      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_CHAR;
      /* arg3 */
      sig.arg3_type.type = pt_arg_type::NORMAL;
      sig.arg3_type.val.type = PT_TYPE_NONE;

      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_INTEGER;
      def->overloads[num++] = sig;

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_CHAR;
      /* arg2 */
      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_CHAR;
      /* arg3 */
      sig.arg3_type.type = pt_arg_type::NORMAL;
      sig.arg3_type.val.type = PT_TYPE_INTEGER;

      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_INTEGER;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_POSITION:
    case PT_STRCMP:
    case PT_FINDINSET:
      num = 0;

      /* two overloads */

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_CHAR;
      /* arg2 */
      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_CHAR;

      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_INTEGER;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_SUBSTRING_INDEX:
      num = 0;

      /* two overloads */

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_CHAR;
      /* arg2 */
      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_CHAR;
      /* arg3 */
      sig.arg3_type.type = pt_arg_type::NORMAL;
      sig.arg3_type.val.type = PT_TYPE_INTEGER;

      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_VARCHAR;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_LPAD:
    case PT_RPAD:
      num = 0;

      /* two overloads */

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_CHAR;

      /* arg2 */
      sig.arg2_type.type = pt_arg_type::NORMAL;
      sig.arg2_type.val.type = PT_TYPE_INTEGER;

      /* arg3 */
      sig.arg3_type.type = pt_arg_type::GENERIC;
      sig.arg3_type.val.generic_type = PT_GENERIC_TYPE_CHAR;

      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_VARCHAR;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_MD5:
      num = 0;

      /* one overload */

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_STRING;

      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_CHAR;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_UUID_FORMAT:
      num = 0;

      sig.prop.volatility = PT_VOLATILITY_IMMUTABLE;
      sig.prop.allow_default = PT_DEFAULT_ALLOWED;

      /* UUID_FORMAT (STRING) */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_STRING;
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_VARCHAR;
      def->overloads[num++] = sig;

      /* UUID_FORMAT (BIT) */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_BIT;
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_VARCHAR;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_SHA_ONE:
      num = 0;

      /* one overload */

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_STRING;

      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_CHAR;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_SHA_TWO:
      num = 0;

      /* one overload */

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_STRING;

      /* arg2 */
      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_DISCRETE_NUMBER;

      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_VARCHAR;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_AES_ENCRYPT:
      num = 0;

      /* one overload */

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_STRING;

      /* arg2 */
      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_STRING;

      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_VARCHAR;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_AES_DECRYPT:
      num = 0;

      /* one overload */

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_STRING;

      /* arg2 */
      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_STRING;

      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_VARCHAR;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_TO_BASE64:
    case PT_FROM_BASE64:
      num = 0;

      /* one overload */

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_STRING;

      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_VARCHAR;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_MID:
      num = 0;

      /* one overload */

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_STRING;

      /* arg2 */
      sig.arg2_type.type = pt_arg_type::NORMAL;
      sig.arg2_type.val.type = PT_TYPE_INTEGER;

      /* arg3 */
      sig.arg3_type.type = pt_arg_type::NORMAL;
      sig.arg3_type.val.type = PT_TYPE_INTEGER;

      /* return type */
      sig.return_type.type = pt_arg_type::GENERIC;
      sig.return_type.val.generic_type = PT_GENERIC_TYPE_STRING_VARYING;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_SUBSTRING:
      num = 0;

      /* two overloads */

      /* SUBSTRING (string, int, int) */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_STRING;
      sig.arg2_type.type = pt_arg_type::NORMAL;
      sig.arg2_type.val.type = PT_TYPE_INTEGER;
      sig.arg3_type.type = pt_arg_type::NORMAL;
      sig.arg3_type.val.type = PT_TYPE_INTEGER;
      sig.return_type.type = pt_arg_type::GENERIC;
      sig.return_type.val.generic_type = PT_GENERIC_TYPE_STRING_VARYING;
      def->overloads[num++] = sig;

      /* SUBSTRING (string, int) */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_STRING;
      sig.arg2_type.type = pt_arg_type::NORMAL;
      sig.arg2_type.val.type = PT_TYPE_INTEGER;
      sig.arg3_type.type = pt_arg_type::NORMAL;
      sig.arg3_type.val.type = PT_TYPE_NONE;
      sig.return_type.type = pt_arg_type::GENERIC;
      sig.return_type.val.generic_type = PT_GENERIC_TYPE_STRING_VARYING;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_MONTHS_BETWEEN:
      num = 0;

      /* one overload */

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_DATE;

      /* arg2 */
      sig.arg2_type.type = pt_arg_type::NORMAL;
      sig.arg2_type.val.type = PT_TYPE_DATE;

      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_DOUBLE;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_PI:
      num = 0;

      /* one overload */

      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_DOUBLE;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_REPLACE:
    case PT_TRANSLATE:
      num = 0;

      /* two overloads */

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_CHAR;
      /* arg2 */
      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_CHAR;
      /* arg3 */
      sig.arg3_type.type = pt_arg_type::GENERIC;
      sig.arg3_type.val.generic_type = PT_GENERIC_TYPE_CHAR;
      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_VARCHAR;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_SPACE:
      num = 0;

      /* one overload */

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_DISCRETE_NUMBER;

      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_VARCHAR;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_STRCAT:
      num = 0;
      /* the same concatenation as CONCAT of two arguments */
      sig.prop.volatility = PT_VOLATILITY_IMMUTABLE;
      sig.prop.allow_default = PT_DEFAULT_ALLOWED;

      /* two overloads */

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_CHAR;

      /* arg2 */
      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_CHAR;

      /* return type */
      sig.return_type.type = pt_arg_type::GENERIC;
      sig.return_type.val.generic_type = PT_GENERIC_TYPE_STRING_VARYING;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_UTC_DATE:
    case PT_SYS_DATE:
    case PT_CURRENT_DATE:
      num = 0;

      /* constant within a statement, differs across statements */
      sig.prop.volatility = PT_VOLATILITY_STABLE;
      sig.prop.allow_default = PT_DEFAULT_ALLOWED;
      sig.prop.si_requirement = PT_SI_SYS_DATETIME;

      /* one overload */

      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_DATE;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_SYS_DATETIME:
    case PT_CURRENT_DATETIME:
      num = 0;

      /* constant within a statement, differs across statements */
      sig.prop.volatility = PT_VOLATILITY_STABLE;
      sig.prop.allow_default = PT_DEFAULT_ALLOWED;
      sig.prop.si_requirement = PT_SI_SYS_DATETIME;

      /* one overload */

      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_DATETIME;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_UTC_TIME:
    case PT_SYS_TIME:
    case PT_CURRENT_TIME:
      num = 0;

      /* constant within a statement, differs across statements */
      sig.prop.volatility = PT_VOLATILITY_STABLE;
      sig.prop.allow_default = PT_DEFAULT_ALLOWED;
      sig.prop.si_requirement = PT_SI_SYS_DATETIME;

      /* one overload */

      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_TIME;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_SYS_TIMESTAMP:
    case PT_UTC_TIMESTAMP:
    case PT_CURRENT_TIMESTAMP:
      num = 0;

      /* constant within a statement, differs across statements */
      sig.prop.volatility = PT_VOLATILITY_STABLE;
      sig.prop.allow_default = PT_DEFAULT_ALLOWED;
      sig.prop.si_requirement = PT_SI_SYS_DATETIME;

      /* one overload */

      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_TIMESTAMP;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_TIMEF:
      num = 0;

      /* four overloads */

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_STRING;
      /* return type */
      sig.return_type.type = pt_arg_type::GENERIC;
      sig.return_type.val.generic_type = PT_GENERIC_TYPE_STRING_VARYING;
      def->overloads[num++] = sig;

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_TIME;
      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_VARCHAR;
      def->overloads[num++] = sig;

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_DATETIME;
      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_VARCHAR;
      def->overloads[num++] = sig;

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_TIMESTAMP;
      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_VARCHAR;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_TO_DATE:
      num = 0;

      /* two overload */

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_STRING;
      /* arg2 */
      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_STRING;
      /* arg3 */
      sig.arg3_type.type = pt_arg_type::GENERIC;
      sig.arg3_type.val.generic_type = PT_GENERIC_TYPE_STRING;
      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_DATE;
      def->overloads[num++] = sig;

      /* arg1 */
      /* arg2 */
      /* arg3 */
      sig.arg3_type.type = pt_arg_type::NORMAL;
      sig.arg3_type.val.type = PT_TYPE_INTEGER;
      /* return type */
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_TO_DATETIME:
    case PT_TO_DATETIME_TZ:
      num = 0;

      /* four overloads */

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_CHAR;
      /* arg2 */
      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_CHAR;
      /* arg3 */
      sig.arg3_type.type = pt_arg_type::GENERIC;
      sig.arg3_type.val.generic_type = PT_GENERIC_TYPE_STRING;
      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = (op == PT_TO_DATETIME) ? PT_TYPE_DATETIME : PT_TYPE_DATETIMETZ;
      def->overloads[num++] = sig;

      /* arg1 */
      /* arg2 */
      /* arg3 */
      sig.arg3_type.type = pt_arg_type::NORMAL;
      sig.arg3_type.val.type = PT_TYPE_INTEGER;
      /* return type */
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_TO_TIME:
      num = 0;

      /* four overloads */

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_CHAR;
      /* arg2 */
      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_CHAR;
      /* arg3 */
      sig.arg3_type.type = pt_arg_type::GENERIC;
      sig.arg3_type.val.generic_type = PT_GENERIC_TYPE_STRING;

      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_TIME;
      def->overloads[num++] = sig;

      /* arg1 */
      /* arg2 */
      /* arg3 */
      sig.arg3_type.type = pt_arg_type::NORMAL;
      sig.arg3_type.val.type = PT_TYPE_INTEGER;
      /* return type */
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_TO_TIMESTAMP:
    case PT_TO_TIMESTAMP_TZ:
      num = 0;

      /* four overloads */

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_CHAR;
      /* arg2 */
      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_CHAR;
      /* arg3 */
      sig.arg3_type.type = pt_arg_type::GENERIC;
      sig.arg3_type.val.generic_type = PT_GENERIC_TYPE_STRING;
      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = (op == PT_TO_TIMESTAMP) ? PT_TYPE_TIMESTAMP : PT_TYPE_TIMESTAMPTZ;
      def->overloads[num++] = sig;

      /* arg1 */
      /* arg2 */
      /* arg3 */
      sig.arg3_type.type = pt_arg_type::NORMAL;
      sig.arg3_type.val.type = PT_TYPE_INTEGER;
      /* return type */
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_TO_NUMBER:
      num = 0;

      /* one overload */

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_STRING;
      /* arg2 */
      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_STRING;
      /* arg3 */
      sig.arg3_type.type = pt_arg_type::NORMAL;
      sig.arg3_type.val.type = PT_TYPE_INTEGER;

      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_NUMERIC;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_WEEKF:
      num = 0;

      /* the parser writes the default_week_format of the session as the mode WEEK (d) leaves out, and a NULL mode
       * gives NULL, so the value depends on the arguments alone */
      sig.prop.volatility = PT_VOLATILITY_IMMUTABLE;
      sig.prop.allow_default = PT_DEFAULT_ALLOWED;

      /* two overloads */

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_STRING_VARYING;
      /* arg2 */
      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_STRING_VARYING;
      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_INTEGER;
      def->overloads[num++] = sig;

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_DATE;
      /* arg2 */
      sig.arg2_type.type = pt_arg_type::NORMAL;
      sig.arg2_type.val.type = PT_TYPE_INTEGER;
      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_INTEGER;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_CFILE_LENGTH:
      num = 0;

      /* one overload */

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_CFILE;

      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_BIGINT;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_BFILE_LENGTH:
      num = 0;

      /* one overload */

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_BFILE;

      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_BIGINT;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_BIT_TO_BFILE:
      num = 0;

      /* one overload */

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_BIT;

      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_BFILE;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_CHAR_TO_CFILE:
      num = 0;

      /* one overload */

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_STRING;

      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_CFILE;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_CHAR_TO_BFILE:
      num = 0;

      /* one overload */

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_STRING;

      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_BFILE;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_BFILE_FROM_FILE:
      num = 0;

      /* one overload */

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_STRING;

      /* arg2: the parser-added result type tag, kept through coercion (see PT_BLOB_FROM_FILE) */
      sig.arg2_type.type = pt_arg_type::NORMAL;
      sig.arg2_type.val.type = PT_TYPE_BFILE;

      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_BFILE;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_CFILE_FROM_FILE:
      num = 0;

      /* one overload */

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_STRING;

      /* arg2: the parser-added result type tag, kept through coercion (see PT_BLOB_FROM_FILE) */
      sig.arg2_type.type = pt_arg_type::NORMAL;
      sig.arg2_type.val.type = PT_TYPE_CFILE;

      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_CFILE;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_BFILE_TO_BIT:
      num = 0;

      /* one overload */

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_BFILE;

      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_VARBIT;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_CFILE_TO_CHAR:
      num = 0;

      /* one overload */

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_CFILE;

      /* arg2 */
      sig.arg2_type.type = pt_arg_type::NORMAL;
      sig.arg2_type.val.type = PT_TYPE_INTEGER;

      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_VARCHAR;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_CLOB_LENGTH:
      num = 0;

      /* one overload */

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_CLOB;

      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_BIGINT;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_BLOB_LENGTH:
      num = 0;

      /* one overload */

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_BLOB;

      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_BIGINT;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_BIT_TO_BLOB:
      num = 0;

      /* one overload */

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_BIT;

      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_BLOB;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_CHAR_TO_CLOB:
      num = 0;

      /* one overload */

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_STRING;

      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_CLOB;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_CHAR_TO_BLOB:
      num = 0;

      /* one overload */

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_STRING;

      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_BLOB;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_BLOB_FROM_FILE:
      num = 0;

      /* one overload */

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_STRING;

      /* arg2: the parser-added tag of the result type.  Declared so that coercion keeps it: the expression is
       * evaluated only at XASL generation, so later type checks see arg2 again and would otherwise take a coerced,
       * untyped arg2 for a NULL argument and type the whole expression NULL. */
      sig.arg2_type.type = pt_arg_type::NORMAL;
      sig.arg2_type.val.type = PT_TYPE_BLOB;

      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_BLOB;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_CLOB_FROM_FILE:
      num = 0;

      /* one overload */

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_STRING;

      /* arg2: the parser-added tag of the result type.  Declared so that coercion keeps it: the expression is
       * evaluated only at XASL generation, so later type checks see arg2 again and would otherwise take a coerced,
       * untyped arg2 for a NULL argument and type the whole expression NULL. */
      sig.arg2_type.type = pt_arg_type::NORMAL;
      sig.arg2_type.val.type = PT_TYPE_CLOB;

      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_CLOB;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_BFILE_TO_BLOB:
      num = 0;

      /* one overload: BFILE -> BLOB */
      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_BFILE;
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_BLOB;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_BLOB_TO_BFILE:
      num = 0;

      /* one overload: BLOB -> BFILE */
      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_BLOB;
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_BFILE;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_CFILE_TO_CLOB:
      num = 0;

      /* one overload: CFILE -> CLOB */
      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_CFILE;
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_CLOB;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_CLOB_TO_CFILE:
      num = 0;

      /* one overload: CLOB -> CFILE */
      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_CLOB;
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_CFILE;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_BLOB_TO_BIT:
      num = 0;

      /* one overload */

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_BLOB;

      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_VARBIT;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_CLOB_TO_CHAR:
      num = 0;

      /* one overload */

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_CLOB;

      /* arg2 */
      sig.arg2_type.type = pt_arg_type::NORMAL;
      sig.arg2_type.val.type = PT_TYPE_INTEGER;

      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_VARCHAR;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_INST_NUM:
    case PT_ROWNUM:
    case PT_ORDERBY_NUM:
      num = 0;

      /* one overload */

      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_BIGINT;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_LEVEL:
    case PT_CONNECT_BY_ISCYCLE:
    case PT_CONNECT_BY_ISLEAF:
    case PT_ROW_COUNT:
      num = 0;

      /* one overload */

      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_INTEGER;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_LAST_INSERT_ID:
      num = 0;

      /* one overload */

      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_NUMERIC;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_DATEDIFF:
      num = 0;

      /* one overload */

      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_DATE;

      sig.arg2_type.type = pt_arg_type::NORMAL;
      sig.arg2_type.val.type = PT_TYPE_DATE;

      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_INTEGER;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_TIMEDIFF:
      num = 0;

      /* 3 overloads */

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_STRING;
      /* arg2 */
      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_STRING;
      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_TIME;
      def->overloads[num++] = sig;

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_DATE;
      /* arg2 */
      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_DATE;
      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_TIME;
      def->overloads[num++] = sig;

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_TIME;
      /* arg2 */
      sig.arg2_type.type = pt_arg_type::NORMAL;
      sig.arg2_type.val.type = PT_TYPE_TIME;
      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_TIME;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_INCR:
    case PT_DECR:
      num = 0;

      /* two overloads */

      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_DISCRETE_NUMBER;
      /* return type */
      sig.return_type.type = pt_arg_type::GENERIC;
      sig.return_type.val.generic_type = PT_GENERIC_TYPE_DISCRETE_NUMBER;
      def->overloads[num++] = sig;

      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_DISCRETE_NUMBER;
      sig.arg2_type.type = pt_arg_type::NORMAL;
      sig.arg2_type.val.type = PT_TYPE_OBJECT;
      sig.arg3_type.type = pt_arg_type::GENERIC;
      sig.arg3_type.val.generic_type = PT_GENERIC_TYPE_DISCRETE_NUMBER;
      /* return type */
      sig.return_type.type = pt_arg_type::GENERIC;
      sig.return_type.val.generic_type = PT_GENERIC_TYPE_DISCRETE_NUMBER;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_FORMAT:
      num = 0;

      /* one overload */

      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_NUMBER;

      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_DISCRETE_NUMBER;

      sig.arg3_type.type = pt_arg_type::NORMAL;
      sig.arg3_type.val.type = PT_TYPE_INTEGER;

      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_VARCHAR;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_ROUND:
      num = 0;
      /* nine overloads */
      /* first overload for number: */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_NUMBER;

      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_NUMBER;

      /* return type */
      sig.return_type.type = pt_arg_type::GENERIC;
      sig.return_type.val.generic_type = PT_GENERIC_TYPE_NUMBER;

      def->overloads[num++] = sig;

      /* overload for round('123', '1') */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_NUMBER;

      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_STRING;

      /* return type */
      sig.return_type.type = pt_arg_type::GENERIC;
      sig.return_type.val.generic_type = PT_GENERIC_TYPE_NUMBER;

      def->overloads[num++] = sig;

      /* overload for round(date, 'year|month|day') */
      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_DATE;

      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_STRING;

      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_DATE;

      def->overloads[num++] = sig;

      /* overload for round(datetime, 'year|month|day') */
      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_DATETIME;

      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_STRING;

      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_DATE;

      def->overloads[num++] = sig;

      /* overload for round(timestamp, 'year|month|day') */
      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_TIMESTAMP;

      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_STRING;

      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_DATE;

      def->overloads[num++] = sig;

      /* overload for round(timestamptz, 'year|month|day') */
      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_TIMESTAMPTZ;

      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_STRING;

      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_DATE;

      def->overloads[num++] = sig;

      /* overload for round(timestampltz, 'year|month|day') */
      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_TIMESTAMPLTZ;

      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_STRING;

      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_DATE;

      def->overloads[num++] = sig;

      /* overload for round(datetimetz, 'year|month|day') */
      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_DATETIMETZ;

      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_STRING;

      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_DATE;

      def->overloads[num++] = sig;

      /* overload for round(datetimeltz, 'year|month|day') */
      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_DATETIMELTZ;

      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_STRING;

      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_DATE;

      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_TRUNC:
      num = 0;

      /* nine overloads */

      /* number types */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_NUMBER;

      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_NUMBER;

      /* return type */
      sig.return_type.type = pt_arg_type::GENERIC;
      sig.return_type.val.generic_type = PT_GENERIC_TYPE_NUMBER;
      def->overloads[num++] = sig;

      /* number types 2 */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_NUMBER;

      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_STRING;

      /* return type */
      sig.return_type.type = pt_arg_type::GENERIC;
      sig.return_type.val.generic_type = PT_GENERIC_TYPE_NUMBER;
      def->overloads[num++] = sig;

      /* date */
      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_DATE;

      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_STRING;

      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_DATE;
      def->overloads[num++] = sig;

      /* datetime */
      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_DATETIME;

      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_STRING;

      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_DATE;
      def->overloads[num++] = sig;

      /* timestamp */
      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_TIMESTAMP;

      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_STRING;

      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_DATE;
      def->overloads[num++] = sig;

      /* datetimeltz */
      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_DATETIMELTZ;

      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_STRING;

      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_DATE;
      def->overloads[num++] = sig;

      /* datetimetz */
      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_DATETIMETZ;

      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_STRING;

      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_DATE;
      def->overloads[num++] = sig;

      /* timestampltz */
      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_TIMESTAMPLTZ;

      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_STRING;

      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_DATE;
      def->overloads[num++] = sig;

      /* timestamptz */
      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_TIMESTAMPTZ;

      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_STRING;

      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_DATE;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_DEFAULTF:
      num = 0;

      /* one overload */

      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_ANY;

      /* return type */
      sig.return_type.type = pt_arg_type::GENERIC;
      sig.return_type.val.generic_type = PT_GENERIC_TYPE_ANY;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_INDEX_CARDINALITY:
      num = 0;

      /* one overload */

      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_CHAR;
      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_CHAR;
      sig.arg3_type.type = pt_arg_type::NORMAL;
      sig.arg3_type.val.type = PT_TYPE_INTEGER;
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_INTEGER;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_ESTIMATED_TABLE_ROWS:
    case PT_ESTIMATED_AVG_ROW_LENGTH:
    case PT_ESTIMATED_DATA_LENGTH:
    case PT_ESTIMATED_DATA_FREE:
      num = 0;

      /* one overload */

      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_CHAR;
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_BIGINT;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_SENSITIVITY_LABEL_GRADE_LEVEL:
      num = 0;

      /* one overload */

      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_CHAR;
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_INTEGER;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_CLASS_LAST_ANALYZED_BY_OID:
    case PT_CLASS_STATS_STRATEGY_BY_OID:
      num = 0;

      /* one overload */

      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_OBJECT;
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = (op == PT_CLASS_LAST_ANALYZED_BY_OID) ? PT_TYPE_DATETIME : PT_TYPE_INTEGER;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_SIGN:
      num = 0;

      /* one overload */

      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_NUMBER;

      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_INTEGER;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_SETEQ:
    case PT_SETNEQ:
    case PT_SUBSET:
    case PT_SUBSETEQ:
    case PT_SUPERSET:
    case PT_SUPERSETEQ:
      num = 0;

      /* one overload */

      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_SEQUENCE;

      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_SEQUENCE;

      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_LOGICAL;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_GE:
    case PT_GT:
    case PT_LT:
    case PT_LE:
      num = 0;

      /* two overloads */

      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_PRIMITIVE;

      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_PRIMITIVE;

      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_LOGICAL;
      def->overloads[num++] = sig;

      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_LOBFILE;

      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_LOBFILE;

      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_LOGICAL;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_EQ:
    case PT_NE:
    case PT_NULLSAFE_EQ:
      num = 0;

      /* one overload */

      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_ANY;

      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_ANY;

      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_LOGICAL;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_NVL:
    case PT_IFNULL:
    case PT_COALESCE:
      num = 0;

      /* arg1 : generic string , arg2 : generic string */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_STRING;
      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_STRING;
      sig.return_type.type = pt_arg_type::GENERIC;
      sig.return_type.val.generic_type = PT_GENERIC_TYPE_STRING;
      def->overloads[num++] = sig;

      /* arg1 : generic string , arg2 : generic any */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_STRING;
      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_ANY;
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_VARCHAR;
      def->overloads[num++] = sig;

      /* arg1 : generic bit , arg2 : generic bit */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_BIT;
      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_BIT;
      sig.return_type.type = pt_arg_type::GENERIC;
      sig.return_type.val.generic_type = PT_GENERIC_TYPE_BIT;
      def->overloads[num++] = sig;

      /* arg1 : generic bit , arg2 : generic any */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_BIT;
      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_ANY;
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_VARCHAR;
      def->overloads[num++] = sig;

      /* arg1 : generic number , arg2 : generic number */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_NUMBER;
      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_NUMBER;
      sig.return_type.type = pt_arg_type::GENERIC;
      sig.return_type.val.generic_type = PT_GENERIC_TYPE_NUMBER;
      def->overloads[num++] = sig;

      /* arg1 : generic number , arg2 : generic any */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_NUMBER;
      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_ANY;
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_VARCHAR;
      def->overloads[num++] = sig;

      /* arg1 : generic date , arg2 : generic date */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_DATE;
      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_DATE;
      sig.return_type.type = pt_arg_type::GENERIC;
      sig.return_type.val.generic_type = PT_GENERIC_TYPE_DATE;
      def->overloads[num++] = sig;

      /* arg1 : generic date , arg2 : generic any */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_DATE;
      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_ANY;
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_VARCHAR;
      def->overloads[num++] = sig;

      /* arg1 : PT_TYPE_TIME , arg2 : PT_TYPE_TIME */
      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_TIME;
      sig.arg2_type.type = pt_arg_type::NORMAL;
      sig.arg2_type.val.type = PT_TYPE_TIME;
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_TIME;
      def->overloads[num++] = sig;

      /* arg1 : PT_TYPE_TIME , arg2 : generic any */
      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_TIME;
      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_ANY;
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_VARCHAR;
      def->overloads[num++] = sig;

      /* arg1 : generic sequence, arg2 : generic sequence */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_SEQUENCE;
      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_SEQUENCE;
      sig.return_type.type = pt_arg_type::GENERIC;
      sig.return_type.val.generic_type = PT_GENERIC_TYPE_SEQUENCE;
      def->overloads[num++] = sig;

      /* arg1 : generic sequence, arg2 : generic type any */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_SEQUENCE;
      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_ANY;
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_VARCHAR;
      def->overloads[num++] = sig;

      /* arg1 : generic lobfile, arg2 : generic lobfile */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_LOBFILE;
      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_LOBFILE;
      sig.return_type.type = pt_arg_type::GENERIC;
      sig.return_type.val.generic_type = PT_GENERIC_TYPE_LOBFILE;
      def->overloads[num++] = sig;

      /* arg1 : generic sequence, arg2 : generic type any */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_LOBFILE;
      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_ANY;
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_VARCHAR;
      def->overloads[num++] = sig;

      /* arg1 : generic any, arg2 : generic any */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_ANY;

      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_ANY;

      sig.return_type.type = pt_arg_type::GENERIC;
      sig.return_type.val.generic_type = PT_GENERIC_TYPE_ANY;
      def->overloads[num++] = sig;

      def->overloads_count = num;

      break;

    case PT_NULLIF:
    case PT_LEAST:
    case PT_GREATEST:
      num = 0;

      /* pure selection over the operands: no environment, session, clock, or
       * server state is read, so the operators are IMMUTABLE (an operand's own
       * volatility still propagates over them) */
      sig.prop.volatility = PT_VOLATILITY_IMMUTABLE;
      sig.prop.allow_default = PT_DEFAULT_ALLOWED;

      /* one overload */

      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_ANY;

      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_ANY;

      sig.return_type.type = pt_arg_type::GENERIC;
      sig.return_type.val.generic_type = PT_GENERIC_TYPE_ANY;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_NVL2:
      num = 0;

      /* arg1, arg1, arg3 : generic string */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_STRING;
      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_STRING;
      sig.arg3_type.type = pt_arg_type::GENERIC;
      sig.arg3_type.val.generic_type = PT_GENERIC_TYPE_STRING;
      sig.return_type.type = pt_arg_type::GENERIC;
      sig.return_type.val.generic_type = PT_GENERIC_TYPE_STRING;
      def->overloads[num++] = sig;

      /* arg1 : generic string , arg2, arg3 : generic any */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_STRING;
      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_ANY;
      sig.arg3_type.type = pt_arg_type::GENERIC;
      sig.arg3_type.val.generic_type = PT_GENERIC_TYPE_ANY;
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_VARCHAR;
      def->overloads[num++] = sig;

      /* arg1, arg2, arg3 : generic bit */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_BIT;
      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_BIT;
      sig.arg3_type.type = pt_arg_type::GENERIC;
      sig.arg3_type.val.generic_type = PT_GENERIC_TYPE_BIT;
      sig.return_type.type = pt_arg_type::GENERIC;
      sig.return_type.val.generic_type = PT_GENERIC_TYPE_BIT;
      def->overloads[num++] = sig;

      /* arg1 : generic bit , arg2, arg3 : generic any */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_BIT;
      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_ANY;
      sig.arg3_type.type = pt_arg_type::GENERIC;
      sig.arg3_type.val.generic_type = PT_GENERIC_TYPE_ANY;
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_VARCHAR;
      def->overloads[num++] = sig;

      /* arg1, arg2, arg3 : generic number */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_NUMBER;
      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_NUMBER;
      sig.arg3_type.type = pt_arg_type::GENERIC;
      sig.arg3_type.val.generic_type = PT_GENERIC_TYPE_NUMBER;
      sig.return_type.type = pt_arg_type::GENERIC;
      sig.return_type.val.generic_type = PT_GENERIC_TYPE_NUMBER;
      def->overloads[num++] = sig;

      /* arg1 : generic number , arg2, arg3 : generic any */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_NUMBER;
      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_ANY;
      sig.arg3_type.type = pt_arg_type::GENERIC;
      sig.arg3_type.val.generic_type = PT_GENERIC_TYPE_ANY;
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_VARCHAR;
      def->overloads[num++] = sig;

      /* arg1, arg2, arg3 : generic date */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_DATE;
      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_DATE;
      sig.arg3_type.type = pt_arg_type::GENERIC;
      sig.arg3_type.val.generic_type = PT_GENERIC_TYPE_DATE;
      sig.return_type.type = pt_arg_type::GENERIC;
      sig.return_type.val.generic_type = PT_GENERIC_TYPE_DATE;
      def->overloads[num++] = sig;

      /* arg1 : generic date , arg2, arg3 : generic any */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_DATE;
      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_ANY;
      sig.arg3_type.type = pt_arg_type::GENERIC;
      sig.arg3_type.val.generic_type = PT_GENERIC_TYPE_ANY;
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_VARCHAR;
      def->overloads[num++] = sig;

      /* arg1, arg2, arg3 : PT_TYPE_TIME */
      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_TIME;
      sig.arg2_type.type = pt_arg_type::NORMAL;
      sig.arg2_type.val.type = PT_TYPE_TIME;
      sig.arg3_type.type = pt_arg_type::NORMAL;
      sig.arg3_type.val.type = PT_TYPE_TIME;
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_TIME;
      def->overloads[num++] = sig;

      /* arg1 : PT_TYPE_TIME , arg2, arg3 : generic any */
      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_TIME;
      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_ANY;
      sig.arg3_type.type = pt_arg_type::GENERIC;
      sig.arg3_type.val.generic_type = PT_GENERIC_TYPE_ANY;
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_VARCHAR;
      def->overloads[num++] = sig;

      /* arg1, arg2, arg3 : generic sequence */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_SEQUENCE;
      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_SEQUENCE;
      sig.arg3_type.type = pt_arg_type::GENERIC;
      sig.arg3_type.val.generic_type = PT_GENERIC_TYPE_SEQUENCE;
      sig.return_type.type = pt_arg_type::GENERIC;
      sig.return_type.val.generic_type = PT_GENERIC_TYPE_SEQUENCE;
      def->overloads[num++] = sig;

      /* arg1 : generic sequence, arg2, arg3 : generic type any */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_SEQUENCE;
      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_ANY;
      sig.arg3_type.type = pt_arg_type::GENERIC;
      sig.arg3_type.val.generic_type = PT_GENERIC_TYPE_ANY;
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_VARCHAR;
      def->overloads[num++] = sig;

      /* arg1, arg2, arg3 : generic lobfile */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_LOBFILE;
      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_LOBFILE;
      sig.arg3_type.type = pt_arg_type::GENERIC;
      sig.arg3_type.val.generic_type = PT_GENERIC_TYPE_LOBFILE;
      sig.return_type.type = pt_arg_type::GENERIC;
      sig.return_type.val.generic_type = PT_GENERIC_TYPE_LOBFILE;
      def->overloads[num++] = sig;

      /* arg1 : generic lobfile, arg2, arg3 : generic type any */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_LOBFILE;
      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_ANY;
      sig.arg3_type.type = pt_arg_type::GENERIC;
      sig.arg3_type.val.generic_type = PT_GENERIC_TYPE_ANY;
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_VARCHAR;
      def->overloads[num++] = sig;

      /* arg1, arg2, arg3 : generic any */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_ANY;
      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_ANY;
      sig.arg3_type.type = pt_arg_type::GENERIC;
      sig.arg3_type.val.generic_type = PT_GENERIC_TYPE_ANY;
      sig.return_type.type = pt_arg_type::GENERIC;
      sig.return_type.val.generic_type = PT_GENERIC_TYPE_ANY;
      def->overloads[num++] = sig;

      def->overloads_count = num;

      break;
    case PT_CONNECT_BY_ROOT:
    case PT_PRIOR:
    case PT_QPRIOR:
      num = 0;

      /* one overload */

      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_ANY;

      sig.return_type.type = pt_arg_type::GENERIC;
      sig.return_type.val.generic_type = PT_GENERIC_TYPE_ANY;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_UNARY_MINUS:
      num = 0;

      /* pure function of its argument */
      sig.prop.volatility = PT_VOLATILITY_IMMUTABLE;
      sig.prop.allow_default = PT_DEFAULT_ALLOWED;

      /* one overload */

      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_NUMBER;

      sig.return_type.type = pt_arg_type::GENERIC;
      sig.return_type.val.generic_type = PT_GENERIC_TYPE_NUMBER;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_TO_CHAR:
      num = 0;

      /* NLS/format-environment dependent: re-evaluated rather than folded at DDL time */
      sig.prop.volatility = PT_VOLATILITY_STABLE;
      sig.prop.allow_default = PT_DEFAULT_ALLOWED;

      /* four overloads */

      /* arg1, arg2, arg3, return type */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_NUMBER;
      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_STRING;
      sig.arg3_type.type = pt_arg_type::GENERIC;
      sig.arg3_type.val.generic_type = PT_GENERIC_TYPE_STRING;
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_VARCHAR;
      def->overloads[num++] = sig;

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_DATETIME;
      /* arg2, arg3, return type  */
      def->overloads[num++] = sig;

      /* arg1, arg2, arg3, return type */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_NUMBER;
      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_STRING;
      sig.arg3_type.type = pt_arg_type::NORMAL;
      sig.arg3_type.val.type = PT_TYPE_INTEGER;
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_VARCHAR;
      def->overloads[num++] = sig;

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_DATETIME;
      /* arg2, arg3, return type  */
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_ISNULL:
    case PT_IS_NULL:
    case PT_IS_NOT_NULL:
      num = 0;

      /* one overload */

      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_ANY;

      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_LOGICAL;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_IS:
    case PT_IS_NOT:
      num = 0;

      /* one overload */

      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_LOGICAL;

      sig.arg2_type.type = pt_arg_type::NORMAL;
      sig.arg2_type.val.type = PT_TYPE_LOGICAL;

      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_LOGICAL;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_SUBDATE:
    case PT_ADDDATE:
      num = 0;

      /* 8 overloads */

      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_CHAR;

      sig.arg2_type.type = pt_arg_type::NORMAL;
      sig.arg2_type.val.type = PT_TYPE_INTEGER;

      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_VARCHAR;
      def->overloads[num++] = sig;

      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_DATE;

      sig.arg2_type.type = pt_arg_type::NORMAL;
      sig.arg2_type.val.type = PT_TYPE_INTEGER;

      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_DATE;
      def->overloads[num++] = sig;

      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_DATETIME;

      sig.arg2_type.type = pt_arg_type::NORMAL;
      sig.arg2_type.val.type = PT_TYPE_INTEGER;

      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_DATETIME;
      def->overloads[num++] = sig;

      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_TIMESTAMP;

      sig.arg2_type.type = pt_arg_type::NORMAL;
      sig.arg2_type.val.type = PT_TYPE_INTEGER;

      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_DATETIME;
      def->overloads[num++] = sig;

      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_DATETIMELTZ;

      sig.arg2_type.type = pt_arg_type::NORMAL;
      sig.arg2_type.val.type = PT_TYPE_INTEGER;

      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_DATETIMELTZ;
      def->overloads[num++] = sig;

      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_DATETIMETZ;

      sig.arg2_type.type = pt_arg_type::NORMAL;
      sig.arg2_type.val.type = PT_TYPE_INTEGER;

      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_DATETIMETZ;
      def->overloads[num++] = sig;

      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_TIMESTAMPLTZ;

      sig.arg2_type.type = pt_arg_type::NORMAL;
      sig.arg2_type.val.type = PT_TYPE_INTEGER;

      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_DATETIMELTZ;
      def->overloads[num++] = sig;

      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_TIMESTAMPTZ;

      sig.arg2_type.type = pt_arg_type::NORMAL;
      sig.arg2_type.val.type = PT_TYPE_INTEGER;

      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_DATETIMETZ;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_GE_SOME:
    case PT_GT_SOME:
    case PT_LT_SOME:
    case PT_LE_SOME:
    case PT_GE_ALL:
    case PT_GT_ALL:
    case PT_LT_ALL:
    case PT_LE_ALL:
      num = 0;

      /* two overloads */

      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_PRIMITIVE;

      sig.arg2_type.type = pt_arg_type::NORMAL;
      sig.arg2_type.val.type = PT_TYPE_SET;

      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_LOGICAL;
      def->overloads[num++] = sig;

      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_PRIMITIVE;

      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_QUERY;

      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_LOGICAL;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_EQ_SOME:
    case PT_NE_SOME:
    case PT_EQ_ALL:
    case PT_NE_ALL:
    case PT_IS_IN:
    case PT_IS_NOT_IN:
      num = 0;

      /* two overloads */

      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_ANY;

      sig.arg2_type.type = pt_arg_type::NORMAL;
      sig.arg2_type.val.type = PT_TYPE_SET;

      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_LOGICAL;
      def->overloads[num++] = sig;

      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_ANY;

      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_QUERY;

      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_LOGICAL;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_BETWEEN_EQ_NA:
    case PT_BETWEEN_GE_INF:
    case PT_BETWEEN_GT_INF:
    case PT_BETWEEN_INF_LE:
    case PT_BETWEEN_INF_LT:
    case PT_LT_INF:
    case PT_GT_INF:
      /* these expressions are introduced during query rewriting and are used in the range operator. we should set the
       * return type to the type of the argument */

      num = 0;

      /* one overload */

      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_ANY;

      sig.return_type.type = pt_arg_type::GENERIC;
      sig.return_type.val.generic_type = PT_GENERIC_TYPE_ANY;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_UNIX_TIMESTAMP:
      num = 0;

      /* UNIX_TIMESTAMP () reads the statement clock; the one-argument forms
       * convert through the session timezone, so all overloads are STABLE
       * (looks-immutable-but-environment-dependent must not fold at DDL). */
      sig.prop.volatility = PT_VOLATILITY_STABLE;
      sig.prop.allow_default = PT_DEFAULT_ALLOWED;

      /* three overloads */

      /* UNIX_TIMESTAMP(string) */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_STRING;
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_INTEGER;
      def->overloads[num++] = sig;

      /* UNIX_TIMESTAMP(date/time type) */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_DATE;
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_INTEGER;
      def->overloads[num++] = sig;

      /* UNIX_TIMESTAMP (void): the only overload that reads the statement clock */
      sig.prop.si_requirement = PT_SI_SYS_DATETIME;
      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_NONE;
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_INTEGER;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_FROM_UNIXTIME:
      num = 0;

      /* two overloads */

      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_INTEGER;

      sig.arg2_type.type = pt_arg_type::NORMAL;
      sig.arg2_type.val.type = PT_TYPE_NONE;

      sig.arg3_type.type = pt_arg_type::NORMAL;
      sig.arg3_type.val.type = PT_TYPE_INTEGER;

      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_TIMESTAMP;
      def->overloads[num++] = sig;

      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_INTEGER;

      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_STRING;

      sig.arg3_type.type = pt_arg_type::NORMAL;
      sig.arg3_type.val.type = PT_TYPE_INTEGER;

      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_VARCHAR;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_TIMESTAMP:
      num = 0;

      /* eight overloads */

      /* TIMESTAMP(STRING) */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_STRING;
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_DATETIME;
      def->overloads[num++] = sig;

      /* TIMESTAMP(DATETIME) */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_DATE;
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_DATETIME;
      def->overloads[num++] = sig;

      /* TIMESTAMP(STRING,STRING) */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_STRING;
      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_STRING;
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_DATETIME;
      def->overloads[num++] = sig;

      /* TIMESTAMP(STRING,NUMBER) */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_STRING;
      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_NUMBER;
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_DATETIME;
      def->overloads[num++] = sig;


      /* TIMESTAMP(STRING,TIME) */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_STRING;
      sig.arg2_type.type = pt_arg_type::NORMAL;
      sig.arg2_type.val.type = PT_TYPE_TIME;
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_DATETIME;
      def->overloads[num++] = sig;

      /* TIMESTAMP(DATETIME,STRING) */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_DATE;
      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_STRING;
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_DATETIME;
      def->overloads[num++] = sig;

      /* TIMESTAMP(DATETIME,TIME) */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_DATE;
      sig.arg2_type.type = pt_arg_type::NORMAL;
      sig.arg2_type.val.type = PT_TYPE_TIME;
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_DATETIME;
      def->overloads[num++] = sig;

      /* TIMESTAMP(DATETIME,NUMBER) */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_DATE;
      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_NUMBER;
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_DATETIME;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_TYPEOF:
      num = 0;

      /* one overload */

      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_ANY;
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_VARCHAR;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_EXTRACT:
      num = 0;

      /* five overloads */

      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_ANY;
      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_INTEGER;
      def->overloads[num++] = sig;

      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_TIME;
      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_INTEGER;
      def->overloads[num++] = sig;

      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_DATE;
      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_INTEGER;
      def->overloads[num++] = sig;

      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_TIMESTAMP;
      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_INTEGER;
      def->overloads[num++] = sig;

      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_DATETIME;
      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_INTEGER;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_EVALUATE_VARIABLE:
      num = 0;

      /* one overload */

      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_CHAR;

      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_MAYBE;

      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_DEFINE_VARIABLE:
      num = 0;

      /* two overloads */

      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_CHAR;

      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_STRING;

      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_MAYBE;
      def->overloads[num++] = sig;

      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_CHAR;

      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_NUMBER;

      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_MAYBE;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_EXEC_STATS:
      num = 0;

      /* one overload */

      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_CHAR;
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_BIGINT;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_TO_ENUMERATION_VALUE:
      num = 0;

      /* one overload */

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_ANY;

      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_ENUMERATION;

      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_INET_ATON:
      num = 0;

      /* one overload */

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_CHAR;

      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_BIGINT;

      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_INET_NTOA:
      num = 0;

      /* one overload */

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_BIGINT;

      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_VARCHAR;

      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_COERCIBILITY:
      num = 0;

      /* one overload */

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_ANY;

      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_INTEGER;

      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_CHARSET:
    case PT_COLLATION:
      num = 0;

      /* one overload */

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_ANY;

      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_VARCHAR;

      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_WIDTH_BUCKET:
      num = 0;

      /* 10 overloads */

      /* generic number */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_NUMBER;

      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_NUMBER;	/* between */

      sig.arg3_type.type = pt_arg_type::NORMAL;
      sig.arg3_type.val.type = PT_TYPE_DOUBLE;

      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_INTEGER;

      def->overloads[num++] = sig;

      /* generic string */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_STRING;

      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_STRING;	/* between */

      sig.arg3_type.type = pt_arg_type::NORMAL;
      sig.arg3_type.val.type = PT_TYPE_DOUBLE;

      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_INTEGER;

      def->overloads[num++] = sig;

      /* date */
      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_DATE;

      sig.arg2_type.type = pt_arg_type::NORMAL;
      sig.arg2_type.val.type = PT_TYPE_DATE;	/* between */

      sig.arg3_type.type = pt_arg_type::NORMAL;
      sig.arg3_type.val.type = PT_TYPE_DOUBLE;

      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_INTEGER;

      def->overloads[num++] = sig;

      /* datetime */
      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_DATETIME;

      sig.arg2_type.type = pt_arg_type::NORMAL;
      sig.arg2_type.val.type = PT_TYPE_DATETIME;	/* between */

      sig.arg3_type.type = pt_arg_type::NORMAL;
      sig.arg3_type.val.type = PT_TYPE_DOUBLE;

      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_INTEGER;

      def->overloads[num++] = sig;

      /* timestamp */
      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_TIMESTAMP;

      sig.arg2_type.type = pt_arg_type::NORMAL;
      sig.arg2_type.val.type = PT_TYPE_TIMESTAMP;	/* between */

      sig.arg3_type.type = pt_arg_type::NORMAL;
      sig.arg3_type.val.type = PT_TYPE_DOUBLE;

      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_INTEGER;

      def->overloads[num++] = sig;

      /* time */
      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_TIME;

      sig.arg2_type.type = pt_arg_type::NORMAL;
      sig.arg2_type.val.type = PT_TYPE_TIME;	/* between */

      sig.arg3_type.type = pt_arg_type::NORMAL;
      sig.arg3_type.val.type = PT_TYPE_DOUBLE;

      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_INTEGER;

      def->overloads[num++] = sig;

      /* datetime with local timezone */
      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_DATETIMELTZ;

      sig.arg2_type.type = pt_arg_type::NORMAL;
      sig.arg2_type.val.type = PT_TYPE_DATETIMELTZ;	/* between */

      sig.arg3_type.type = pt_arg_type::NORMAL;
      sig.arg3_type.val.type = PT_TYPE_DOUBLE;

      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_INTEGER;

      def->overloads[num++] = sig;

      /* datetime with timezone */
      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_DATETIMETZ;

      sig.arg2_type.type = pt_arg_type::NORMAL;
      sig.arg2_type.val.type = PT_TYPE_DATETIMETZ;	/* between */

      sig.arg3_type.type = pt_arg_type::NORMAL;
      sig.arg3_type.val.type = PT_TYPE_DOUBLE;

      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_INTEGER;

      def->overloads[num++] = sig;

      /* timestamp with local timezone */
      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_TIMESTAMPLTZ;

      sig.arg2_type.type = pt_arg_type::NORMAL;
      sig.arg2_type.val.type = PT_TYPE_TIMESTAMPLTZ;	/* between */

      sig.arg3_type.type = pt_arg_type::NORMAL;
      sig.arg3_type.val.type = PT_TYPE_DOUBLE;

      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_INTEGER;

      def->overloads[num++] = sig;

      /* timestamp with timezone */
      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_TIMESTAMPTZ;

      sig.arg2_type.type = pt_arg_type::NORMAL;
      sig.arg2_type.val.type = PT_TYPE_TIMESTAMPTZ;	/* between */

      sig.arg3_type.type = pt_arg_type::NORMAL;
      sig.arg3_type.val.type = PT_TYPE_DOUBLE;

      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_INTEGER;

      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_TRACE_STATS:
      num = 0;

      /* one overload */

      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_VARCHAR;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_INDEX_PREFIX:
      num = 0;

      /* three overloads */

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_CHAR;
      /* arg2 */
      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_CHAR;
      /* arg3 */
      sig.arg3_type.type = pt_arg_type::GENERIC;
      sig.arg3_type.val.generic_type = PT_GENERIC_TYPE_CHAR;
      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_VARCHAR;
      def->overloads[num++] = sig;

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_BIT;
      /* arg2 */
      sig.arg2_type.type = pt_arg_type::GENERIC;
      sig.arg2_type.val.generic_type = PT_GENERIC_TYPE_BIT;
      /* arg3 */
      sig.arg3_type.type = pt_arg_type::GENERIC;
      sig.arg3_type.val.generic_type = PT_GENERIC_TYPE_CHAR;
      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_VARBIT;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_SLEEP:
      num = 0;

      /* one overload */

      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_DOUBLE;

      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_INTEGER;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_DBTIMEZONE:
    case PT_SESSIONTIMEZONE:
      num = 0;

      /* one overload */

      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_VARCHAR;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_TZ_OFFSET:
      num = 0;

      /* one overload */

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_VARCHAR;

      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_VARCHAR;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_NEW_TIME:
      num = 0;
      /* three overloads */

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_DATETIME;

      /* arg2 */
      sig.arg2_type.type = pt_arg_type::NORMAL;
      sig.arg2_type.val.type = PT_TYPE_VARCHAR;

      /* arg3 */
      sig.arg3_type.type = pt_arg_type::NORMAL;
      sig.arg3_type.val.type = PT_TYPE_VARCHAR;

      /* return type */
      sig.return_type.type = pt_arg_type::GENERIC;
      sig.return_type.val.generic_type = PT_GENERIC_TYPE_DATETIME;
      def->overloads[num++] = sig;

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_DATETIME;

      /* arg2 */
      sig.arg2_type.type = pt_arg_type::NORMAL;
      sig.arg2_type.val.type = PT_TYPE_VARCHAR;

      /* arg3 */
      sig.arg3_type.type = pt_arg_type::NORMAL;
      sig.arg3_type.val.type = PT_TYPE_VARCHAR;

      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_DATETIME;
      def->overloads[num++] = sig;

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_TIME;

      /* arg2 */
      sig.arg2_type.type = pt_arg_type::NORMAL;
      sig.arg2_type.val.type = PT_TYPE_VARCHAR;

      /* arg3 */
      sig.arg3_type.type = pt_arg_type::NORMAL;
      sig.arg3_type.val.type = PT_TYPE_VARCHAR;

      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_TIME;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_FROM_TZ:
      num = 0;
      /* two overloads */

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_DATETIME;

      /* arg2 */
      sig.arg2_type.type = pt_arg_type::NORMAL;
      sig.arg2_type.val.type = PT_TYPE_VARCHAR;

      /* return type */
      sig.return_type.type = pt_arg_type::GENERIC;
      sig.return_type.val.generic_type = PT_GENERIC_TYPE_DATETIME;
      def->overloads[num++] = sig;

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_DATETIME;

      /* arg2 */
      sig.arg2_type.type = pt_arg_type::NORMAL;
      sig.arg2_type.val.type = PT_TYPE_VARCHAR;

      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_DATETIMETZ;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_CONV_TZ:
      num = 0;
      /* four overloads */

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_DATETIMETZ;

      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_DATETIMETZ;
      def->overloads[num++] = sig;

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_DATETIMELTZ;

      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_DATETIMELTZ;
      def->overloads[num++] = sig;

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_TIMESTAMPTZ;

      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_TIMESTAMPTZ;
      def->overloads[num++] = sig;

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::NORMAL;
      sig.arg1_type.val.type = PT_TYPE_TIMESTAMPLTZ;

      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_TIMESTAMPLTZ;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_CRC32:
      num = 0;

      /* one overload */

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_STRING;

      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_INTEGER;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;
    case PT_SCHEMA_DEF:
      num = 0;

      /* one overload */

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_STRING;

      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_VARCHAR;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    case PT_COLLECTION_TO_STRING:
      num = 0;

      /* one overload */

      /* arg1 */
      sig.arg1_type.type = pt_arg_type::GENERIC;
      sig.arg1_type.val.generic_type = PT_GENERIC_TYPE_SEQUENCE;

      /* return type */
      sig.return_type.type = pt_arg_type::NORMAL;
      sig.return_type.val.type = PT_TYPE_VARCHAR;
      def->overloads[num++] = sig;

      def->overloads_count = num;
      break;

    default:
      return false;
    }

  assert (def->overloads_count <= MAX_OVERLOADS);

  return true;
}

/*
 * pt_bind_comparison_mate () - CBRD-27583: the operand the row compares a host variable with: the other side of a
 *   relational comparison, else the left side of the BETWEEN or RANGE whose bound it is (type checking's three-operand
 *   BETWEEN included) or of the IN, SOME or ALL whose list holds it. parent holds hv, grandparent holds parent (NULL
 *   when not known). NULL when hv is not compared with a single operand.
 */
PT_NODE *
pt_bind_comparison_mate (PT_NODE * hv, PT_NODE * parent, PT_NODE * grandparent, bool * bind_is_lhs)
{
  *bind_is_lhs = false;
  if (parent == NULL)
    {
      return NULL;
    }
  if (parent->node_type == PT_EXPR)
    {
      switch (parent->info.expr.op)
	{
	case PT_EQ:
	case PT_NE:
	case PT_GE:
	case PT_GT:
	case PT_LT:
	case PT_LE:
	case PT_NULLSAFE_EQ:
	  *bind_is_lhs = parent->info.expr.arg1 == hv;
	  return *bind_is_lhs ? parent->info.expr.arg2 : (parent->info.expr.arg2 == hv ? parent->info.expr.arg1 : NULL);
	case PT_BETWEEN:
	case PT_NOT_BETWEEN:
	  return parent->info.expr.arg2 == hv || parent->info.expr.arg3 == hv ? parent->info.expr.arg1 : NULL;
	default:
	  break;
	}
      if (pt_is_between_range_op (parent->info.expr.op) && grandparent != NULL && grandparent->node_type == PT_EXPR
	  && (grandparent->info.expr.op == PT_BETWEEN || grandparent->info.expr.op == PT_NOT_BETWEEN
	      || grandparent->info.expr.op == PT_RANGE)
	  && (parent->info.expr.arg1 == hv || parent->info.expr.arg2 == hv))
	{
	  return grandparent->info.expr.arg1;
	}
      return NULL;
    }
  if (PT_IS_COLLECTION_TYPE (parent->type_enum) && (parent->node_type == PT_VALUE || parent->node_type == PT_FUNCTION)
      && grandparent != NULL && grandparent->node_type == PT_EXPR && pt_is_range_expression (grandparent->info.expr.op)
      && grandparent->info.expr.arg2 == parent)
    {
      return grandparent->info.expr.arg1;
    }
  return NULL;
}

/*
 * pt_bind_comparison_target () - CBRD-27583: the type rule module the executor shares decides the comparison of a host
 *   variable arriving in bind_domain with the operand mate as the row decides it (the row's rule, not the literal's:
 *   int_col = '1.5' compares 1.5). *target is the bind side's target when the rule converts the bind side, else NULL
 *   (the term converts the other side or nothing). Returns false when the mate's type is not fixed: nothing decided.
 *   Type checking and the derived positions (pt_assign_host_var_positions) decide with this one function.
 */
bool
pt_bind_comparison_target (PARSER_CONTEXT * parser, const TP_DOMAIN * bind_domain, PT_NODE * mate, bool bind_is_lhs,
			   TP_DOMAIN ** target)
{
  *target = NULL;
  if (bind_domain == NULL || mate == NULL || mate->type_enum == PT_TYPE_MAYBE || mate->type_enum == PT_TYPE_NONE
      || mate->type_enum == PT_TYPE_NULL || PT_IS_COLLECTION_TYPE (mate->type_enum))
    {
      return false;
    }
  TP_DOMAIN *mate_domain = pt_xasl_node_to_domain (parser, mate);
  if (mate_domain == NULL || TP_DOMAIN_TYPE (mate_domain) == DB_TYPE_VARIABLE)
    {
      return false;
    }

  DOMAIN_COMPARE_KEY key[2];
  DOMAIN_COMPARE compare;
  domain_compare_key_of (bind_is_lhs ? bind_domain : mate_domain, &key[0]);
  domain_compare_key_of (bind_is_lhs ? mate_domain : bind_domain, &key[1]);
  if (domain_resolve_comparison (&key[0], &key[1], &compare) == NO_ERROR
      && (compare.method == DOMAIN_COMPARE_DIRECT || compare.method == DOMAIN_COMPARE_CONVERT)
      && compare.conv[bind_is_lhs ? 0 : 1] != NULL)
    {
      *target = (TP_DOMAIN *) compare.target[bind_is_lhs ? 0 : 1];
    }
  return true;
}

/*
 * pt_bind_operand_target () - CBRD-27583: the domain the comparison holding a host variable arriving in bind_domain
 *   converts it into, as the type rule module decides it (pt_bind_comparison_mate, pt_bind_comparison_target): the
 *   target, or NULL when the comparison takes the bind as it is or there is no comparison. A value consumer (an
 *   operator, a function, an aggregate) converts a bind on the server, as any operand (REGU_VARIABLE.conv).
 */
TP_DOMAIN *
pt_bind_operand_target (PARSER_CONTEXT * parser, const TP_DOMAIN * bind_domain, PT_NODE * hv, PT_NODE * parent,
			PT_NODE * grandparent)
{
  TP_DOMAIN *target = NULL;
  bool hv_is_lhs;

  PT_NODE *mate = pt_bind_comparison_mate (hv, parent, grandparent, &hv_is_lhs);
  if (mate != NULL)
    {
      (void) pt_bind_comparison_target (parser, bind_domain, mate, hv_is_lhs, &target);
    }
  return target;
}

/*
 * pt_typed_bind_comparison () - CBRD-27583: a user host variable compared with an operand of a known type, in the
 *   compilation of a bind type signature (its value, or the NULL carrying only the value's type that the SELECT
 *   compilation binds; never under set_host_var, the compilation that consumes values), takes the type of its value
 *   (a NULL at a COMPARE position its mate's, pt_host_var_stand_in), and pt_bind_comparison_target decides the
 *   pair: when the rule converts the bind side, the node's expected domain is the target (a rule cast:
 *   pt_assign_host_var_positions moves the node to a derived position of the target, which the client fills); else
 *   the term converts the other side. Either way the position stays value-typed and records the value's domain: a
 *   later value of another type recompiles the statement for its own signature instead of being cast into this plan's
 *   domain (int_col = ? with 1.5 stays 1.5). Returns false when this is not such a bind: the caller types it as before.
 */
static bool
pt_typed_bind_comparison (PARSER_CONTEXT * parser, PT_NODE * hv, PT_NODE * parent, PT_NODE * grandparent)
{
  if (parser->flag.set_host_var != 0 || hv->node_type != PT_HOST_VAR || hv->info.host_var.var_type != PT_HOST_IN
      || hv->info.host_var.index >= parser->host_var_count || parser->host_variables == NULL
      || parser->host_var_expected_domains == NULL || parser->host_var_compiled_domains == NULL)
    {
      return false;
    }
  bool hv_is_lhs;
  PT_NODE *mate = pt_bind_comparison_mate (hv, parent, grandparent, &hv_is_lhs);
  if (mate == NULL)
    {
      return false;
    }
  const int index = hv->info.host_var.index;
  if (TP_DOMAIN_TYPE (parser->host_var_expected_domains[index]) != DB_TYPE_UNKNOWN)
    {
      return false;
    }
  if (DB_VALUE_DOMAIN_TYPE (&parser->host_variables[index]) == DB_TYPE_NULL
      && (parser->host_var_derived_from != NULL || parser->host_var_format_classes == NULL
	  || PT_HOST_VAR_CLASS (parser->host_var_format_classes[index]) != PT_HOST_VAR_CLASS_COMPARE
	  || mate->type_enum == PT_TYPE_MAYBE || mate->type_enum == PT_TYPE_NONE || mate->type_enum == PT_TYPE_NULL
	  || !pt_host_var_stand_in (parser, index, pt_xasl_node_to_domain (parser, mate))))
    {
      /* a comparison operand's NULL compiles as a value of its mate's domain, unless no client binds one */
      return false;
    }
  TP_DOMAIN *source = pt_host_var_value_domain (parser, index);
  TP_DOMAIN *target;
  if (!pt_bind_comparison_target (parser, source, mate, hv_is_lhs, &target))
    {
      return false;
    }
  parser->host_var_compiled_domains[index] = source;
  if (target != NULL)
    {
      SET_EXPECTED_DOMAIN (hv, target);
      hv->info.host_var.rule_cast = true;
    }
  return true;
}

/*
 * pt_type_bind_by_comparison () - CBRD-27583: a host variable of a list or a range the context leaves untyped (an IN,
 *   SOME or ALL element, a RANGE bound), typed by the comparison with the list's left side
 */
static void
pt_type_bind_by_comparison (PARSER_CONTEXT * parser, PT_NODE * hv, PT_NODE * parent, PT_NODE * grandparent)
{
  if (hv != NULL && hv->node_type == PT_HOST_VAR && hv->type_enum == PT_TYPE_MAYBE && hv->expected_domain == NULL)
    {
      (void) pt_typed_bind_comparison (parser, hv, parent, grandparent);
    }
}

/*
 * pt_collation_rule_cast () - CBRD-27583: a value-typed string bind of a bind type signature coerced into
 *   another collation or string type (pt_coerce_node_collation: the common collation of its operation) takes it by a
 *   rule cast - its node targets the expected string type (else the value's) in that collation, a derived position
 *   the client fills - as an ENFORCE expected domain converts the value at the bind. Returns false when this is not
 *   such a bind: the caller coerces it as before.
 */
static bool
pt_collation_rule_cast (PARSER_CONTEXT * parser, PT_NODE * hv, const int coll_id, const INTL_CODESET codeset)
{
  if (parser->flag.set_host_var != 0 || parser->host_var_compiled_domains == NULL || parser->host_variables == NULL
      || hv->node_type != PT_HOST_VAR || hv->info.host_var.var_type != PT_HOST_IN
      || hv->info.host_var.index >= parser->host_var_count || hv->type_enum != PT_TYPE_MAYBE
      || (!hv->info.host_var.rule_cast && pt_host_var_is_context_typed (hv->expected_domain)))
    {
      return false;
    }
  const TP_DOMAIN *value = pt_host_var_value_domain (parser, hv->info.host_var.index);
  /* the bind gives a CHAR value an expected VARCHAR's type even in its own collation, and keeps a VARCHAR value */
  DB_TYPE type = TP_DOMAIN_TYPE (value);
  if (type != DB_TYPE_VARCHAR && hv->expected_domain != NULL && TP_IS_CHAR_TYPE (TP_DOMAIN_TYPE (hv->expected_domain)))
    {
      type = TP_DOMAIN_TYPE (hv->expected_domain);
    }
  if (!TP_IS_CHAR_TYPE (TP_DOMAIN_TYPE (value)) || (value->collation_id == coll_id && TP_DOMAIN_TYPE (value) == type))
    {
      return false;
    }
  if (hv->info.host_var.rule_cast && !TP_IS_CHAR_TYPE (TP_DOMAIN_TYPE (hv->expected_domain)))
    {
      /* the comparison's rule converts the value into a type without collation */
      return true;
    }
  /* the type's default precision: the signature carries no string precision */
  TP_DOMAIN *target = tp_domain_copy (tp_domain_resolve_default (type), false);
  if (target == NULL)
    {
      return false;
    }
  target->codeset = (unsigned char) codeset;
  target->collation_id = coll_id;
  target->collation_flag = TP_DOMAIN_COLL_NORMAL;
  if (hv->expected_domain != NULL)
    {
      /* the position's bind domain is the one the bind is coerced into */
      pt_record_host_var_bind_domain (parser, hv);
    }
  hv->expected_domain = tp_domain_cache (target);
  hv->info.host_var.rule_cast = true;
  return true;
}

/*
 * pt_type_null_signature_binds () - CBRD-27583: before an operator node types its operands, an operand of an
 *   AGNOSTIC position (pt_classify_host_var_positions) is the INTEGER of whether its value is NULL; and in the
 *   compilation of a bind type signature, the NULL bound at an operand of an NVL_ARG position compiles as a value of
 *   the domain the node has with it NULL (pt_host_var_stand_in), of a type whose NULL plans the node as a value does
 */
static void
pt_type_null_signature_binds (PARSER_CONTEXT * parser, PT_NODE * node)
{
  PT_NODE *arg[3] = { node->info.expr.arg1, node->info.expr.arg2, node->info.expr.arg3 };
  for (int j = 0; j < 3 && parser->host_var_format_classes != NULL; j++)
    {
      PT_NODE *hv = arg[j];
      if (hv == NULL || hv->node_type != PT_HOST_VAR || hv->info.host_var.var_type != PT_HOST_IN
	  || hv->info.host_var.index >= parser->host_var_count || hv->type_enum != PT_TYPE_MAYBE)
	{
	  continue;
	}
      const int index = hv->info.host_var.index;
      const int kind = PT_HOST_VAR_CLASS (parser->host_var_format_classes[index]);
      if (kind == 0 || pt_host_var_occurrence_class (parser, hv, node, NULL) != kind)
	{
	  continue;
	}
      if (kind == PT_HOST_VAR_CLASS_AGNOSTIC)
	{
	  hv->type_enum = PT_TYPE_INTEGER;
	  SET_EXPECTED_DOMAIN (hv, tp_domain_resolve_default (DB_TYPE_INTEGER));
	  pt_preset_hostvar_domain (parser, hv, false);
	}
      else if (kind == PT_HOST_VAR_CLASS_NVL_ARG && parser->flag.set_host_var == 0
	       && parser->host_var_compiled_domains != NULL && parser->host_variables != NULL
	       && parser->host_var_derived_from == NULL && !pt_host_var_is_context_typed (hv->expected_domain)
	       && DB_VALUE_DOMAIN_TYPE (&parser->host_variables[index]) == DB_TYPE_NULL)
	{
	  const TP_DOMAIN *domain = pt_nvl_node_domain (parser, node, j, &tp_Null_domain);
	  const DB_TYPE type = domain != NULL ? TP_DOMAIN_TYPE (domain) : DB_TYPE_NULL;
	  /* only where a client's value plans the node as the NULL does; a NUMERIC's precision, a CHAR's or BIT's
	   * length, a TIMESTAMP's zone, an ENUM's elements ... are the value's own */
	  if ((type == DB_TYPE_SHORT || type == DB_TYPE_INTEGER || type == DB_TYPE_BIGINT || type == DB_TYPE_FLOAT
	       || type == DB_TYPE_DOUBLE || type == DB_TYPE_DATE || type == DB_TYPE_TIME || type == DB_TYPE_DATETIME
	       || type == DB_TYPE_VARCHAR) && pt_host_var_stand_in (parser, index, domain))
	    {
	      const TP_DOMAIN *with = pt_nvl_node_domain (parser, node, j, pt_host_var_value_domain (parser, index));
	      if (with == NULL || !tp_domain_match (with, domain, TP_EXACT_MATCH))
		{
		  /* the NULL would not take the plan the stand-in compiles (pt_check_null_takes_plan): a VARCHAR (20)
		   * operand's node is a VARCHAR (20), a client string's the longest: it keeps a signature of its own */
		  pr_clear_value (&parser->host_variables[index]);
		  db_make_null (&parser->host_variables[index]);
		}
	    }
	}
    }
}

/*
 * pt_type_signature_binds_by_value () - CBRD-25678: in the compilation of a bind type signature, the untyped user host
 *   variable operands of an operator whose rule depends on its operands' types take the types of their values, as
 *   literals of those values would have: the rule then converts the operands as it converts the literals. FIELD
 *   compares the search value with each candidate by the types of both, so all its operands count. FORMAT formats
 *   the number in its own type, so only the number (arg1) counts: the rule makes the decimals a BIGINT whatever their
 *   type, and a value-typed decimals position would only recompile the statement for each type of it.
 *   The positions stay value-typed: a later value of another type recompiles the statement for its own signature.
 *   pt_type_host_var_by_value () leaves out the compilation under set_host_var, which consumes the values.
 */
static void
pt_type_signature_binds_by_value (PARSER_CONTEXT * parser, PT_NODE * node)
{
  PT_NODE *number = node->info.expr.arg1;

  if (node->info.expr.op == PT_FORMAT && number != NULL && number->node_type == PT_HOST_VAR
      && number->info.host_var.var_type == PT_HOST_IN && parser->host_variables != NULL
      && number->info.host_var.index < parser->host_var_count
      && DB_VALUE_DOMAIN_TYPE (&parser->host_variables[number->info.host_var.index]) == DB_TYPE_NULL)
    {
      /* a NULL formats to NULL in any type, so it keeps the type of the PREPARE. Typed NULL, the result would be a
       * string of another domain than the PREPARE gave */
      return;
    }
  (void) pt_type_host_var_by_value (parser, node->info.expr.arg1);
  if (node->info.expr.op == PT_FIELD)
    {
      (void) pt_type_host_var_by_value (parser, node->info.expr.arg2);
      (void) pt_type_host_var_by_value (parser, node->info.expr.arg3);
    }
}

/*
 * pt_coerce_expression_argument () - check if arg has the correct type and
 *				      wrap arg with a cast node to def_type
 *				      if needed.
 *   return	  : NO_ERROR on success, ER_FAILED on error
 *   parser(in)	  : the parser context
 *   expr(in)	  : the expression to which arg belongs to
 *   arg (in/out) : the expression argument that will be checked
 *   def_type(in) : the type that was evaluated from the expression definition
 *   data_type(in): precision and scale information for arg
 */
static int
pt_coerce_expression_argument (PARSER_CONTEXT * parser, PT_NODE * expr, PT_NODE ** arg, const PT_TYPE_ENUM def_type,
			       PT_NODE * data_type)
{
  PT_NODE *node = *arg;
  PT_NODE *new_node = NULL, *new_dt = NULL;
  TP_DOMAIN *d;
  int scale = DB_DEFAULT_SCALE, precision = DB_DEFAULT_PRECISION;

  if (node == NULL)
    {
      if (def_type != PT_TYPE_NONE)
	{
	  return ER_FAILED;
	}
      return NO_ERROR;
    }

  if (node->type_enum == PT_TYPE_NULL)
    {
      /* no coercion needed for NULL arguments */
      return NO_ERROR;
    }

  if (node->node_type == PT_HOST_VAR && node->type_enum == PT_TYPE_MAYBE && def_type == PT_TYPE_MAYBE
      && pt_typed_bind_comparison (parser, node, expr, NULL))
    {
      /* CBRD-27583: a comparison bind the context leaves untyped (def_type MAYBE for a numeric mate), typed from
       * its value in the compilation of a bind type signature */
      return NO_ERROR;
    }

  if (def_type == node->type_enum)
    {
      return NO_ERROR;
    }

  if (def_type == PT_TYPE_LOGICAL)
    {
      /* no cast for type logical. this is an error and we should report it */
      return ER_FAILED;
    }

  /* a BFILE/CFILE converts only explicitly, except a CFILE in LIKE (read as text, as the manual shows);
   * a CLOB/BLOB is wrapped in a CAST below, as develop's LOB was */
  if (PT_IS_LOBFILE_TYPE (node->type_enum) && !PT_IS_LOB_FAMILY_TYPE (def_type) && expr != NULL
      && expr->node_type == PT_EXPR
      && !(node->type_enum == PT_TYPE_CFILE && (expr->info.expr.op == PT_LIKE || expr->info.expr.op == PT_NOT_LIKE)))
    {
      PT_ERRORmf2 (parser, expr, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_OP_NOT_DEFINED_ON_1,
		   pt_show_binopcode (expr->info.expr.op), pt_show_type_enum (node->type_enum));
      return ER_FAILED;
    }

  /* set default scale and precision for parametrized types */
  switch (def_type)
    {
    case PT_TYPE_BIGINT:
      precision = DB_DEFAULT_PRECISION;
      scale = DB_DEFAULT_SCALE;
      break;

    case PT_TYPE_NUMERIC:
      precision = DB_DEFAULT_NUMERIC_PRECISION;
      scale = DB_DEFAULT_NUMERIC_SCALE;
      break;

    case PT_TYPE_VARCHAR:
      precision = TP_FLOATING_PRECISION_VALUE;
      scale = 0;
      break;

    case PT_TYPE_ENUMERATION:
      {
	/* Because enumerations should always be casted to a fully specified type, we only accept casting to an
	 * enumeration type if we have a symmetrical expression (meaning that the arguments of the expression should
	 * have the same type) and one of the arguments is already an enumeration. In this case, we will cast the
	 * argument that is not an enumeration to the enumeration type of the other argument */
	PT_NODE *arg1, *arg2, *arg3;
	if (expr == NULL)
	  {
	    assert (false);
	    return ER_FAILED;
	  }
	if (!pt_is_symmetric_op (expr->info.expr.op))
	  {
	    assert (false);
	    return ER_FAILED;
	  }

	arg1 = expr->info.expr.arg1;
	arg2 = expr->info.expr.arg2;
	arg3 = expr->info.expr.arg3;
	/* we already know that arg is not an enumeration so we have to look for an enumeration between the other
	 * arguments of expr */
	if (arg1 != NULL && arg1->type_enum == PT_TYPE_ENUMERATION)
	  {
	    new_dt = arg1->data_type;
	  }
	else if (arg2 != NULL && arg2->type_enum == PT_TYPE_ENUMERATION)
	  {
	    new_dt = arg2->data_type;
	  }
	else if (arg3 != NULL && arg3->type_enum == PT_TYPE_ENUMERATION)
	  {
	    new_dt = arg3->data_type;
	  }
	if (new_dt == NULL)
	  {
	    assert (false);
	    PT_ERRORmf2 (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_OP_NOT_DEFINED_ON_1,
			 pt_show_binopcode (expr->info.expr.op), pt_show_type_enum (PT_TYPE_ENUMERATION));
	    return ER_FAILED;
	  }
	break;
      }
    default:
      precision = DB_DEFAULT_PRECISION;
      scale = DB_DEFAULT_SCALE;
      break;
    }

  if (node->type_enum == PT_TYPE_MAYBE)
    {
      if ((node->node_type == PT_EXPR && pt_is_op_hv_late_bind (node->info.expr.op))
	  || (node->node_type == PT_SELECT && node->info.query.is_subquery == PT_IS_SUBQUERY))
	{
	  /* wrap with cast, instead of setting expected domain */
	  new_node = pt_wrap_with_cast_op (parser, node, def_type, precision, scale, new_dt);

	  if (new_node == NULL)
	    {
	      return ER_FAILED;
	    }
	  /* reset expected domain of wrapped argument to NULL: it will be replaced at XASL generation with
	   * DB_TYPE_VARIABLE domain */
	  node->expected_domain = NULL;

	  *arg = new_node;
	}
      else
	{
	  if (new_dt != NULL)
	    {
	      d = pt_data_type_to_db_domain (parser, new_dt, NULL);
	    }
	  else
	    {
	      d =
		tp_domain_resolve_default_w_coll (pt_type_enum_to_db (def_type), LANG_SYS_COLLATION,
						  TP_DOMAIN_COLL_LEAVE);
	    }
	  if (d == NULL)
	    {
	      return ER_FAILED;
	    }
	  /* make sure the returned domain is cached */
	  d = tp_domain_cache (d);
	  SET_EXPECTED_DOMAIN (node, d);
	}

      if (node->node_type == PT_HOST_VAR)
	{
	  pt_preset_hostvar (parser, node);
	}
    }
  else
    {
      if (PT_IS_COLLECTION_TYPE (def_type))
	{
	  if (data_type == NULL)
	    {
	      if (PT_IS_COLLECTION_TYPE (node->type_enum))
		{
		  data_type = parser_copy_tree_list (parser, node->data_type);
		}
	      else
		{
		  /* this is might not be an error and we might do more damage if we cast it */
		  return NO_ERROR;
		}
	    }
	  new_node = pt_wrap_collection_with_cast_op (parser, node, def_type, data_type, false, false);
	}
      else
	{
	  new_node = pt_wrap_with_cast_op (parser, node, def_type, precision, scale, new_dt);
	}
      if (new_node == NULL)
	{
	  return ER_FAILED;
	}
      if (prm_get_bool_value (PRM_ID_RETURN_NULL_ON_FUNCTION_ERRORS))
	{
	  assert (new_node->node_type == PT_EXPR);
	  PT_EXPR_INFO_SET_FLAG (new_node, PT_EXPR_INFO_CAST_NOFAIL);
	}

      *arg = new_node;
    }

  return NO_ERROR;
}

/*
 * pt_are_unmatchable_types () - check if the two types cannot be matched
 *   return	  : true if the two types cannot be matched
 *   def_type(in) : an expression definition type
 *   op_type(in)  : an argument type
 */
static bool
pt_are_unmatchable_types (const PT_ARG_TYPE def_type, const PT_TYPE_ENUM op_type)
{
  /* PT_TYPE_NONE does not match anything */
  if (def_type.type == pt_arg_type::NORMAL && def_type.val.type == PT_TYPE_NONE)
    {
      return (op_type != PT_TYPE_NONE);
    }
  else
    {
      return (op_type == PT_TYPE_NONE);
    }
}

static PT_NODE *
pt_evaluate_new_data_type (const PT_TYPE_ENUM old_type, const PT_TYPE_ENUM new_type, PT_NODE * data_type)
{
  if (new_type == PT_TYPE_NUMERIC)
    {
      switch (old_type)
	{
	case PT_TYPE_SMALLINT:
	case PT_TYPE_INTEGER:
	case PT_TYPE_BIGINT:
	  return data_type;
	default:
	  /* any other type should set maximum scale and precision since we cannot correctly evaluate them during type
	   * checking */
	  return NULL;
	}
    }
  return NULL;
}


/*
 * pt_infer_common_type - get the common type of the three arguments
 *
 *  return	  : the common type
 *  op(in)	  : expression identifier
 *  arg1(in/out)  : type of the first argument
 *  arg2(in/out)  : type of the second argument
 *  arg3(in/out)  : type of the third argument
 *
 * Notes: Unlike pt_common_type_op, this function infers a type for host
 *	  variables also. We can do this here because this function is called
 *	  after the expression signature has been applied. This means that
 *	  a type is left as PT_TYPE_MAYBE because the expression is symmetric
 *	  and the signature defines PT_GENERIC_TYPE_ANY or
 *	  PT_GENERIC_TYPE_PRIMITIVE for this argument.
 *	  There are some issues with collection types that this function does
 *	  not address. Collections are composed types so it's not enough to
 *	  decide that the common type is a collection type. We should also
 *	  infer the common type of the collection elements. This should be
 *	  done in the calling function because we have access to the actual
 *	  arguments there.
 */
static PT_TYPE_ENUM
pt_infer_common_type (const PT_OP_TYPE op, PT_TYPE_ENUM * arg1, PT_TYPE_ENUM * arg2, PT_TYPE_ENUM * arg3,
		      const TP_DOMAIN * expected_domain)
{
  PT_TYPE_ENUM common_type = PT_TYPE_NONE;
  PT_TYPE_ENUM arg1_eq_type = *arg1;
  PT_TYPE_ENUM arg2_eq_type = *arg2;
  PT_TYPE_ENUM arg3_eq_type = *arg3;
  PT_TYPE_ENUM expected_type = PT_TYPE_NONE;
  assert (pt_is_symmetric_op (op));

  /* We ignore PT_TYPE_NONE arguments because, in the context of this function, if an argument is of type PT_TYPE_NONE
   * then it is not defined in the signature that we have decided to use. */

  if (expected_domain != NULL)
    {
      expected_type = pt_db_to_type_enum (TP_DOMAIN_TYPE (expected_domain));
    }

  common_type = arg1_eq_type;
  if (arg1_eq_type != PT_TYPE_NONE)
    {
      /* arg1 is defined */
      if (arg2_eq_type != PT_TYPE_NONE)
	{
	  /* arg2 is defined */
	  common_type = pt_common_type_op (arg1_eq_type, op, arg2_eq_type);
	  if (common_type == PT_TYPE_MAYBE && op != PT_COALESCE)
	    {
	      /* "mirror" the known argument type to the other argument if the later is PT_TYPE_MAYBE */
	      if (!pt_is_op_hv_late_bind (op))
		{
		  if (arg1_eq_type != PT_TYPE_MAYBE)
		    {
		      /* then arg2_eq_type is PT_TYPE_MAYBE */
		      arg2_eq_type = arg1_eq_type;
		      common_type = arg1_eq_type;
		    }
		  else if (arg2_eq_type != PT_TYPE_MAYBE)
		    {
		      arg1_eq_type = arg2_eq_type;
		      common_type = arg2_eq_type;
		    }
		}
	    }
	}
    }
  if (arg3_eq_type != PT_TYPE_NONE)
    {
      /* at this point either all arg1_eq_type, arg2_eq_type and common_type are PT_TYPE_MAYBE, or are already set to a
       * PT_TYPE_ENUM */
      common_type = pt_common_type_op (common_type, op, arg3_eq_type);
      if (common_type == PT_TYPE_MAYBE)
	{
	  /* either arg3_eq_type is PT_TYPE_MABYE or arg1, arg2 and common_type were PT_TYPE_MABYE */
	  if (arg3_eq_type == PT_TYPE_MAYBE)
	    {
	      if (arg1_eq_type != PT_TYPE_MAYBE)
		{
		  common_type = arg1_eq_type;
		  arg3_eq_type = common_type;
		}
	    }
	  else
	    {
	      arg1_eq_type = arg3_eq_type;
	      arg2_eq_type = arg3_eq_type;
	      common_type = arg3_eq_type;
	    }
	}
    }
  if (common_type == PT_TYPE_MAYBE && expected_type != PT_TYPE_NONE && !pt_is_op_hv_late_bind (op))
    {
      /* if expected type if not PT_TYPE_NONE then a expression higher up in the parser tree has set an expected domain
       * for this node and we can use it to set the expected domain of the arguments */
      common_type = expected_type;
    }

  /* final check : common_type should be PT_TYPE_MAYBE at this stage only for a small number of operators (PLUS,
   * MINUS,..) and only when at least one of the arguments is PT_TYPE_MAYBE; -when common type is PT_TYPE_MAYBE, then
   * leave all arguments as they are: either TYPE_MAYBE, either a concrete TYPE - without cast. The operator's
   * arguments will be resolved at execution in this case -if common type is a concrete type, then force all other
   * arguments to the common type (this should apply for most operators) */
  if (common_type != PT_TYPE_MAYBE)
    {
      *arg1 = (arg1_eq_type == PT_TYPE_NONE) ? PT_TYPE_NONE : common_type;
      *arg2 = (arg2_eq_type == PT_TYPE_NONE) ? PT_TYPE_NONE : common_type;
      *arg3 = (arg3_eq_type == PT_TYPE_NONE) ? PT_TYPE_NONE : common_type;
    }
  return common_type;
}

/*
 * pt_get_common_collection_type - get the common type of the elements in a
 *				   collection
 *  return	: the common type
 *  set(in)	: the collection
 *  is_multitype : specifies that there are at least two different types in
 *  collection's elements.
 *
 *  Note: The PT_TYPE_MAYBE is ignored and all numeric types
 *  are counted as one. A NULL element is left out: it is a value of
 *  any type, so it gives the collection no type and needs no cast.
 */
static PT_TYPE_ENUM
pt_get_common_collection_type (const PT_NODE * set, bool * is_multitype)
{
  PT_TYPE_ENUM common_type = PT_TYPE_NONE, temp_type = PT_TYPE_NONE;
  bool is_multitype_temp = false;
  PT_NODE *data_type = NULL;
  assert (set != NULL);
  assert (PT_IS_COLLECTION_TYPE (set->type_enum));

  if (set->node_type == PT_EXPR && set->info.expr.op == PT_CAST)
    {
      /* cast nodes keep element information in the cast_type node */
      data_type = set->info.expr.cast_type;
    }
  else
    {
      data_type = set->data_type;
    }

  for (; data_type != NULL; data_type = data_type->next)
    {
      temp_type = data_type->type_enum;
      if (temp_type == PT_TYPE_NULL)
	{
	  /* a NULL gives the list no type (see the note above): a cast taken from NULLs alone has no precision */
	  continue;
	}
      if (common_type == PT_TYPE_NONE)
	{
	  common_type = temp_type;
	}
      else
	{
	  if (common_type != temp_type && temp_type != PT_TYPE_MAYBE
	      && (!PT_IS_NUMERIC_TYPE (temp_type) || !PT_IS_NUMERIC_TYPE (common_type)))
	    {
	      is_multitype_temp = true;
	    }
	  common_type = pt_common_type (common_type, temp_type);
	}
    }

  if (is_multitype)
    {
      *is_multitype = is_multitype_temp;
    }

  return common_type;
}

/*
 * pt_is_collection_of_type - check if a node is of type
 *			      collection_type of element_type
 *  return	: true if the node is of type collection of element_type
 *  node(in)		: the node to be checked
 *  collection_type(in)	: the type of the collection (SET, MULTISET, etc)
 *  element_type(in)	: the type of the elements in the collection
 */
static bool
pt_is_collection_of_type (const PT_NODE * node, const PT_TYPE_ENUM collection_type, const PT_TYPE_ENUM element_type)
{
  PT_NODE *temp = NULL;
  assert (node != NULL);

  if (!PT_IS_COLLECTION_TYPE (node->type_enum))
    {
      /* if it's not a collection return false */
      return false;
    }

  if (node->type_enum != collection_type)
    {
      /* if it's not the same type of collection return false */
      return false;
    }

  for (temp = node->data_type; temp; temp = temp->next)
    {
      if (element_type != temp->type_enum)
	{
	  /* if collection has an element of different type than element_type return false */
	  return false;
	}
    }

  return true;
}

/*
 * pt_list_takes_eq_rule () - whether the values of a [NOT] IN, = or <> SOME or ALL list are typed as left = value is
 *  return	: true for those operators with a scalar left side
 *  op(in)	: the operator
 *  arg1(in)	: left side
 */
static bool
pt_list_takes_eq_rule (PT_OP_TYPE op, const PT_NODE * arg1)
{
  switch (op)
    {
    case PT_IS_IN:
    case PT_IS_NOT_IN:
    case PT_EQ_SOME:
    case PT_EQ_ALL:
    case PT_NE_SOME:
    case PT_NE_ALL:
      break;
    default:
      return false;
    }

  if (PT_IS_COLLECTION_TYPE (arg1->type_enum))
    {
      return false;
    }

  switch (arg1->type_enum)
    {
    case PT_TYPE_ENUMERATION:
    case PT_TYPE_OBJECT:
    case PT_TYPE_NA:
    case PT_TYPE_NULL:
    case PT_TYPE_MAYBE:
    case PT_TYPE_NONE:
      return false;
    default:
      return true;
    }
}

/*
 * pt_in_list_eq_rule_elements () - the elements of a list that are typed as left = element is
 *  return	: the elements when the operator takes the rule (pt_list_takes_eq_rule ()) and the list holds only
 *		  host variables and, with a column on the left side, constants that = compares with it, else NULL
 *  expr(in)	: the [NOT] IN, = or <> SOME or ALL expression
 *  arg1(in)	: left side
 *  arg2(in)	: the list, a value or a constructor with a host variable
 */
static PT_NODE *
pt_in_list_eq_rule_elements (const PT_NODE * expr, const PT_NODE * arg1, PT_NODE * arg2)
{
  PT_NODE *elems;

  if (!pt_list_takes_eq_rule (expr->info.expr.op, arg1))
    {
      return NULL;
    }

  if (arg2->node_type == PT_VALUE)
    {
      elems = arg2->info.value.data_value.set;
    }
  else if (PT_IS_FUNCTION (arg2))
    {
      elems = arg2->info.function.arg_list;
    }
  else
    {
      return NULL;
    }

  for (const PT_NODE * elem = elems; elem != NULL; elem = elem->next)
    {
      if (elem->node_type != PT_VALUE && elem->node_type != PT_HOST_VAR)
	{
	  return NULL;
	}
      /* = types a constant to a column only, and not to a type it does not compare with (pt_coerce_expr_arguments ()) */
      if (elem->node_type == PT_VALUE
	  && (!PT_IS_NAME_NODE (arg1)
	      || (elem->type_enum != PT_TYPE_NULL
		  && pt_common_type (arg1->type_enum, elem->type_enum) == PT_TYPE_NONE)))
	{
	  return NULL;
	}
    }

  return elems;
}

/*
 * pt_string_constant_read_number () - read a string constant as the NUMERIC parser (numeric_coerce_string_to_num ())
 *  return	: false when the parser cannot read the string ('abc', '1e1', '')
 *  parser(in)	: the parser context
 *  value(in)	: the string constant
 *  number(out)	: the NUMERIC value (the parser rounds a string of more than DB_MAX_NUMERIC_PRECISION digits)
 */
static bool
pt_string_constant_read_number (PARSER_CONTEXT * parser, PT_NODE * value, DB_VALUE * number)
{
  DB_VALUE *str_value = pt_value_to_db (parser, value);
  const char *str;

  if (str_value == NULL || DB_IS_NULL (str_value) || (str = db_get_string (str_value)) == NULL)
    {
      return false;
    }

  return numeric_coerce_string_to_num_status (str, db_get_string_size (str_value),
					      (INTL_CODESET) db_get_string_codeset (str_value), number) == NO_ERROR
    && !DB_IS_NULL (number);
}

/*
 * pt_string_constant_to_number () - read a string constant as the NUMERIC parser does
 *  return	: false when the parser cannot read the string
 *  parser(in)	: the parser context
 *  value(in)	: the string constant
 *  column_type(in): SMALLINT, INTEGER or BIGINT
 *  number(out)	: the NUMERIC value (pt_string_constant_read_number ())
 *  is_exact(out): whether the string has no fractional part and the integer fits column_type
 */
static bool
pt_string_constant_to_number (PARSER_CONTEXT * parser, PT_NODE * value, PT_TYPE_ENUM column_type, DB_VALUE * number,
			      bool * is_exact)
{
  DB_VALUE *str_value;
  DB_VALUE column_value;
  const char *str;
  int str_len;
  bool after_point = false, has_fraction = false;

  if (!pt_string_constant_read_number (parser, value, number))
    {
      return false;
    }
  str_value = pt_value_to_db (parser, value);
  str = db_get_string (str_value);
  str_len = db_get_string_size (str_value);

  for (int i = 0; i < str_len; i++)
    {
      if (str[i] == '.')
	{
	  after_point = true;
	}
      else if (after_point && str[i] >= '1' && str[i] <= '9')
	{
	  has_fraction = true;
	}
    }

  db_make_null (&column_value);
  *is_exact = !has_fraction
    && tp_value_cast (number, &column_value, tp_domain_resolve_default (pt_type_enum_to_db (column_type)), false)
    == DOMAIN_COMPATIBLE;
  pr_clear_value (&column_value);

  return true;
}

/*
 * pt_string_constant_to_numeric_value () - make a string constant a NUMERIC value that has the digits the parser keeps
 *  return	: NO_ERROR, or an error
 *  parser(in)	: the parser context
 *  value(in/out): the string constant, which pt_string_constant_to_number () reads
 *  column_type(in): the type of the column that the value is compared with
 */
static int
pt_string_constant_to_numeric_value (PARSER_CONTEXT * parser, PT_NODE * value, PT_TYPE_ENUM column_type)
{
  DB_VALUE number;
  bool is_exact = false;
  PT_NODE *data_type;
  int error;

  if (!pt_string_constant_to_number (parser, value, column_type, &number, &is_exact))
    {
      return ER_FAILED;
    }
  data_type = parser_new_node (parser, PT_DATA_TYPE);
  if (data_type == NULL)
    {
      return ER_FAILED;
    }
  data_type->type_enum = PT_TYPE_NUMERIC;
  data_type->info.data_type.dec_precision = db_value_scale (&number);
  data_type->info.data_type.precision = MAX (db_value_precision (&number), db_value_scale (&number));
  error = pt_coerce_value_explicit (parser, value, value, PT_TYPE_NUMERIC, data_type);
  parser_free_tree (parser, data_type);

  return error;
}

/*
 * pt_string_constants_fit () - whether every string constant can be coerced to a type
 *  return	: false when one overflows the type or cannot be read as it
 *  parser(in)	: the parser context
 *  strings(in)	: the string constants
 *  type(in)	: the type
 */
static bool
pt_string_constants_fit (PARSER_CONTEXT * parser, const std::vector < PT_NODE * >&strings, PT_TYPE_ENUM type)
{
  TP_DOMAIN *domain = tp_domain_resolve_default (pt_type_enum_to_db (type));

  for (size_t i = 0; i < strings.size (); i++)
    {
      DB_VALUE *str_value = pt_value_to_db (parser, strings[i]);
      DB_VALUE cast_value;
      bool fits;

      if (str_value == NULL)
	{
	  return false;
	}
      db_make_null (&cast_value);
      fits = tp_value_cast (str_value, &cast_value, domain, false) == DOMAIN_COMPATIBLE;
      pr_clear_value (&cast_value);
      if (!fits)
	{
	  return false;
	}
    }

  return true;
}

/*
 * pt_number_column_constants_type () - the type that the constants take when they are compared with a number column
 *  return	: NO_ERROR, or an error when a constant could not be made a NUMERIC value
 *  parser(in)	: the parser context
 *  op(in)	: the comparison operator
 *  column_type(in): the type of the column, a number type except NUMERIC
 *  value1(in/out): a constant, or the first element of a list
 *  value2(in/out): another constant (the upper bound of BETWEEN), or NULL
 *  is_list(in)	: whether value1 starts a list that its next links hold
 *  eq_type(out): the type the constants are coerced to
 *
 * A string constant compared with SMALLINT, INTEGER or BIGINT: when every string constant has no fractional part and
 *   fits the column, the constants take the column type, and the index is used. When one does not, every string
 *   constant becomes a NUMERIC value, and the column is compared with it as it is, so the column value is not
 *   rounded. The NUMERIC parser rounds a string of more than DB_MAX_NUMERIC_PRECISION digits. A string the parser
 *   cannot read ('abc', '1e1', '') keeps the rule before: DOUBLE, but the column type for =. A list compared by =
 *   (IN, = SOME, = ALL) that has such a string is typed as before the rule: eq_type is PT_TYPE_NONE.
 * A string constant compared with FLOAT or DOUBLE takes the column type when every string constant fits it.
 * A list whose string constants do not fit FLOAT or DOUBLE ('1e40' with FLOAT) is typed as before the rule. A single
 *   constant that does not fit keeps the rule before.
 */
static int
pt_number_column_constants_type (PARSER_CONTEXT * parser, PT_OP_TYPE op, PT_TYPE_ENUM column_type, PT_NODE * value1,
				 PT_NODE * value2, bool is_list, PT_TYPE_ENUM * eq_type)
{
  PT_NODE *heads[2] = { value1, value2 };
  std::vector < PT_NODE * >strings;
  bool all_exact = true;

  *eq_type = (op != PT_EQ && op != PT_EQ_SOME && op != PT_EQ_ALL && op != PT_IS_IN) ? PT_TYPE_DOUBLE : column_type;

  for (int i = 0; i < 2; i++)
    {
      for (PT_NODE * value = heads[i]; value != NULL; value = is_list ? value->next : NULL)
	{
	  if (value->node_type == PT_VALUE && PT_IS_CHAR_STRING_TYPE (value->type_enum))
	    {
	      strings.push_back (value);
	    }
	}
    }
  if (strings.empty ())
    {
      return NO_ERROR;
    }

  if (column_type == PT_TYPE_FLOAT || column_type == PT_TYPE_DOUBLE)
    {
      if (pt_string_constants_fit (parser, strings, column_type))
	{
	  *eq_type = column_type;
	}
      else if (is_list)
	{
	  *eq_type = PT_TYPE_NONE;
	}
      return NO_ERROR;
    }
  if (column_type != PT_TYPE_SMALLINT && column_type != PT_TYPE_INTEGER && column_type != PT_TYPE_BIGINT)
    {
      return NO_ERROR;
    }

  for (size_t i = 0; i < strings.size (); i++)
    {
      DB_VALUE number;
      bool is_exact = false;

      if (!pt_string_constant_to_number (parser, strings[i], column_type, &number, &is_exact))
	{
	  /* the whole group keeps the rule before; a list compared by = keeps the typing before the rule */
	  if (is_list && *eq_type == column_type)
	    {
	      *eq_type = PT_TYPE_NONE;
	    }
	  return NO_ERROR;
	}
      all_exact &= is_exact;
    }
  if (all_exact)
    {
      *eq_type = column_type;
      return NO_ERROR;
    }

  for (size_t i = 0; i < strings.size (); i++)
    {
      if (pt_string_constant_to_numeric_value (parser, strings[i], column_type) != NO_ERROR)
	{
	  return ER_FAILED;
	}
    }
  *eq_type = PT_TYPE_NUMERIC;

  return NO_ERROR;
}

/*
 * pt_coerce_range_expr_arguments - apply signature sig to the arguments of the
 *				 logical expression expr
 *  return	: the (possibly modified) expr or NULL on error
 *  parser(in)	: the parser context
 *  expr(in)	: the SQL expression
 *  arg1(in)	: first argument of the expression
 *  arg2(in)	: second argument of the expression
 *  arg3(in)	: third argument of the expression
 *  sig(in)	: the expression signature
 *
 */
static PT_NODE *
pt_coerce_range_expr_arguments (PARSER_CONTEXT * parser, PT_NODE * expr, PT_NODE * arg1, PT_NODE * arg2, PT_NODE * arg3,
				EXPRESSION_SIGNATURE sig)
{
  PT_TYPE_ENUM arg1_type = PT_TYPE_NONE, arg2_type = PT_TYPE_NONE;
  PT_TYPE_ENUM arg3_type = PT_TYPE_NONE;
  PT_TYPE_ENUM arg1_eq_type = PT_TYPE_NONE, arg2_eq_type = PT_TYPE_NONE;
  PT_TYPE_ENUM arg3_eq_type = PT_TYPE_NONE;
  PT_TYPE_ENUM common_type = PT_TYPE_NONE;
  PT_OP_TYPE op;
  int error = NO_ERROR;

  op = expr->info.expr.op;

  arg1 = expr->info.expr.arg1;
  if (arg1)
    {
      arg1_type = arg1->type_enum;
    }

  arg2 = expr->info.expr.arg2;
  if (arg2)
    {
      arg2_type = arg2->type_enum;
    }

  arg3 = expr->info.expr.arg3;
  if (arg3)
    {
      arg3_type = arg3->type_enum;
    }

  arg1_eq_type = pt_get_equivalent_type (sig.arg1_type, arg1_type);
  arg2_eq_type = pt_get_equivalent_type (sig.arg2_type, arg2_type);
  arg3_eq_type = pt_get_equivalent_type (sig.arg3_type, arg3_type);

  /* for range expressions the second argument may be a collection or a query. */
  if (PT_IS_QUERY_NODE_TYPE (arg2->node_type))
    {
      /* the select list must have only one element and the first argument has to be of the same type as the argument
       * from the select list */
      PT_NODE *arg2_list = NULL;

      /* only the set of values matters to a range predicate.
       * DISTINCT is set only where it keeps that set, see pt_try_set_subquery_distinct (); a set operation folded
       * with DISTINCT gives back its operand (pt_fold_union_unwrap ()). */
      expr->info.expr.arg2 = arg2 = pt_fold_union_unwrap (parser, arg2);
      (void) pt_try_set_subquery_distinct (parser, arg2);

      arg2_list = pt_get_select_list (parser, arg2);
      if (arg2_list == NULL)
	{
	  return NULL;
	}

      if (PT_IS_COLLECTION_TYPE (arg2_list->type_enum) && arg2_list->node_type == PT_FUNCTION)
	{
	  expr->type_enum = PT_TYPE_LOGICAL;
	  return expr;
	}
      if (pt_length_of_select_list (arg2_list, EXCLUDE_HIDDEN_COLUMNS) != 1)
	{
	  PT_ERRORm (parser, arg2, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_NOT_SINGLE_COL);
	  return NULL;
	}
      arg2_type = arg2_list->type_enum;
      if (pt_is_enumeration_special_comparison (arg1, op, arg2))
	{
	  /* In case of 'ENUM IN [query]' we need to convert all elements of right argument to the ENUM type in order
	   * to preserve an eventual index scan on left argument */
	  common_type = PT_TYPE_ENUMERATION;
	}
      else
	{
	  common_type = pt_common_type_op (arg1_eq_type, op, arg2_type);
	}
      if (PT_IS_COLLECTION_TYPE (common_type))
	{
	  /* we cannot make a decision during type checking in this case */
	  return expr;
	}
      if ((PT_IS_NUMERIC_TYPE (arg1_type) && PT_IS_NUMERIC_TYPE (common_type)) || common_type == PT_TYPE_MAYBE)
	{
	  /* do not cast between numeric types */
	  arg1_eq_type = arg1_type;
	}
      else
	{
	  arg1_eq_type = common_type;
	}
      if ((PT_IS_NUMERIC_TYPE (arg2_type) && PT_IS_NUMERIC_TYPE (common_type)) || common_type == PT_TYPE_MAYBE)
	{
	  arg2_eq_type = arg2_type;
	}
      else
	{
	  arg2_eq_type = common_type;
	}

      error = pt_coerce_expression_argument (parser, expr, &arg1, arg1_eq_type, NULL);
      if (error != NO_ERROR)
	{
	  return NULL;
	}
      else
	{
	  expr->info.expr.arg1 = arg1;
	}

      if (pt_wrap_select_list_with_cast_op (parser, arg2, arg2_eq_type, 0, 0, NULL, false) != NO_ERROR)
	{
	  return NULL;
	}
    }
  else if (PT_IS_COLLECTION_TYPE (arg2_type))
    {
      /* Because we're using collections, semantically, all three cases below are valid: 1. SELECT * FROM tbl WHERE
       * int_col in {integer, set, object, date} 2. SELECT * FROM tbl WHERE int_col in {str, str, str} 3. SELECT * FROM
       * tbl WHERE int_col in {integer, integer, integer} We will only coerce arg2 if there is a common type between
       * arg1 and all elements from the collection arg2. We do not consider the case in which we cannot discern a
       * common type to be a semantic error and we rely on the functionality of the comparison operators to be applied
       * correctly on the expression during expression evaluation. This means that we consider that the user knew what
       * he was doing in the first case but wanted to write something else in the second case. */
      PT_TYPE_ENUM collection_type = PT_TYPE_NONE;
      PT_TYPE_ENUM arg1_type = arg1->type_enum;
      bool should_cast = false;
      PT_NODE *data_type = NULL;

      for (PT_NODE * elem = arg2->node_type == PT_VALUE ? arg2->info.value.data_value.set : NULL; elem != NULL;
	   elem = elem->next)
	{
	  pt_type_bind_by_comparison (parser, elem, arg2, expr);
	}

      PT_NODE *eq_rule_elems = pt_in_list_eq_rule_elements (expr, arg1, arg2);
      PT_TYPE_ENUM elem_type = arg1_type;

      /* an element compares with the left side as left = element does (pt_coerce_expr_arguments ()): it takes the
       * left side's type unless the two compare as they are, and the left side keeps its type (below). A string
       * element meets a number column (except NUMERIC) as pt_number_column_constants_type () decides */
      if (eq_rule_elems != NULL && PT_IS_NUMERIC_TYPE (arg1_type) && arg1_type != PT_TYPE_NUMERIC)
	{
	  if (pt_number_column_constants_type (parser, op, arg1_type, eq_rule_elems, NULL, true, &elem_type)
	      != NO_ERROR)
	    {
	      return NULL;
	    }
	  if (elem_type == PT_TYPE_NONE)
	    {
	      eq_rule_elems = NULL;
	    }
	}
      else if (eq_rule_elems != NULL && arg1_type == PT_TYPE_NUMERIC)
	{
	  /* a string the NUMERIC parser cannot read ('1e1'): the list is typed as before the rule */
	  for (PT_NODE * elem = eq_rule_elems; elem != NULL; elem = elem->next)
	    {
	      DB_VALUE number;

	      if (elem->node_type == PT_VALUE && PT_IS_CHAR_STRING_TYPE (elem->type_enum)
		  && !pt_string_constant_read_number (parser, elem, &number))
		{
		  eq_rule_elems = NULL;
		  break;
		}
	    }
	}

      if (eq_rule_elems != NULL)
	{
	  for (PT_NODE * elem = eq_rule_elems; elem != NULL; elem = elem->next)
	    {
	      if (elem->node_type == PT_HOST_VAR)
		{
		  PT_NODE *hv = elem;

		  /* as = does, a host variable compared with a number is left to its value */
		  if (hv->type_enum == PT_TYPE_MAYBE && hv->expected_domain == NULL && !PT_IS_NUMERIC_TYPE (arg1_type)
		      && pt_coerce_expression_argument (parser, expr, &hv, arg1_type, NULL) != NO_ERROR)
		    {
		      return NULL;
		    }
		  assert (hv == elem);
		}
	      else if (elem->type_enum != PT_TYPE_NULL && !PT_ARE_COMPARABLE (elem->type_enum, arg1_type)
		       && pt_coerce_value_explicit (parser, elem, elem, elem_type, NULL) != NO_ERROR)
		{
		  return NULL;
		}
	    }

	  /* the set's types are its constants' types; a host variable is left out, as when the list was typed */
	  parser_free_tree (parser, arg2->data_type);
	  arg2->data_type = NULL;
	  if (arg2->node_type == PT_VALUE && arg2->info.value.db_value_is_initialized)
	    {
	      /* the set value made from the elements before is made again from them; it owns its set */
	      pr_clear_value (&arg2->info.value.db_value);
	      arg2->info.value.db_value_is_initialized = false;
	    }
	  for (PT_NODE * elem = eq_rule_elems; elem != NULL; elem = elem->next)
	    {
	      if (elem->node_type != PT_HOST_VAR)
		{
		  PT_NODE *next = elem->next;

		  elem->next = NULL;
		  pt_add_type_to_set (parser, elem, &arg2->data_type);
		  elem->next = next;
		}
	    }
	}

      if (pt_is_enumeration_special_comparison (arg1, op, arg2))
	{
	  /* In case of 'ENUM IN (...)' we need to convert all elements of right argument to the ENUM type in order to
	   * preserve an eventual index scan on left argument */
	  common_type = arg1_eq_type = collection_type = PT_TYPE_ENUMERATION;
	}
      else
	{
	  common_type = collection_type = pt_get_common_collection_type (arg2, &should_cast);
	  if (common_type != PT_TYPE_NONE)
	    {
	      common_type = pt_common_type_op (arg1_eq_type, op, common_type);
	      if (common_type != PT_TYPE_NONE)
		{
		  /* collection's common type is STRING type, casting may not be needed */
		  if (!PT_IS_CHAR_STRING_TYPE (common_type) || !PT_IS_CHAR_STRING_TYPE (arg1_eq_type))
		    {
		      arg1_eq_type = common_type;
		    }
		}
	    }
	}
      if (eq_rule_elems != NULL)
	{
	  arg1_eq_type = arg1_type;
	}
      if (common_type == PT_TYPE_OBJECT || PT_IS_COLLECTION_TYPE (common_type))
	{
	  /* we cannot make a cast decision here. to keep backwards compatibility we will call pt_coerce_value which
	   * will only work on constants */
	  PT_NODE *temp = NULL, *msg_temp = NULL, *temp2 = NULL, *elem = NULL;
	  int idx;

	  if (pt_coerce_value (parser, arg1, arg1, common_type, NULL) != NO_ERROR)
	    {
	      expr->type_enum = PT_TYPE_NONE;
	    }

	  /* case of "(col1,col2) in (('a','a'),('a ','a '))" */
	  /* In this case, Reset ('a','a') type from CHAR to VARCHAR based on (col1,col2) type. */
	  /* TO_DO: A set of set type evaluation routine should be added. */
	  if (pt_is_set_type (arg1) && PT_IS_FUNCTION (arg1) && pt_is_set_type (arg2) && PT_IS_VALUE_NODE (arg2))
	    {
	      for (temp = arg1->info.function.arg_list, idx = 0; temp; temp = temp->next, idx++)
		{
		  if (temp->type_enum == PT_TYPE_VARCHAR)
		    {
		      for (temp2 = arg2->info.value.data_value.set; temp2; temp2 = temp2->next)
			{
			  if (pt_is_set_type (temp2) && PT_IS_VALUE_NODE (temp2))
			    {
			      elem = temp2->info.value.data_value.set;
			      for (int i = 0; i < idx && elem; i++)
				{
				  elem = elem->next;
				}
			      if (elem && (elem->type_enum == PT_TYPE_CHAR))
				{
				  (void) pt_coerce_value (parser, elem, elem, temp->type_enum, elem->data_type);
				}
			    }
			}
		    }
		}
	      /*
	         (void) pt_coerce_value (parser, arg2, arg2, PT_TYPE_SET, arg2->data_type);
	         This routine is disabled.
	         Because arg2->data_type(set of set) might not be evaluated correctly, the corresponding routine is disabled.
	         Enable it after the data type of set of set is evaluated correctly.
	         The same routine is performed in eliminate_duplicated_keys().
	         Here, the type is kept to MULTISET"
	       */
	    }
	  else
	    {
	      msg_temp = parser->error_msgs;
	      (void) pt_coerce_value (parser, arg2, arg2, PT_TYPE_SET, arg2->data_type);
	      if (arg2->node_type == PT_VALUE)
		{
		  for (temp = arg2->info.value.data_value.set; temp; temp = temp->next)
		    {
		      if (common_type != temp->type_enum)
			{
			  msg_temp = parser->error_msgs;
			  parser->error_msgs = NULL;
			  (void) pt_coerce_value (parser, temp, temp, common_type, NULL);
			  if (pt_has_error (parser))
			    {
			      parser_free_tree (parser, parser->error_msgs);
			    }
			  parser->error_msgs = msg_temp;
			}
		    }
		}
	    }

	  return expr;
	}

      if (PT_IS_NUMERIC_TYPE (arg1_type) && PT_IS_NUMERIC_TYPE (arg1_eq_type))
	{
	  /* do not cast between numeric types */
	  arg1_eq_type = arg1_type;
	}
      else
	{
	  error = pt_coerce_expression_argument (parser, expr, &arg1, arg1_eq_type, NULL);
	  if (arg1 == NULL)
	    {
	      return NULL;
	    }
	  expr->info.expr.arg1 = arg1;
	}

      /* verify if we should cast arg2 to appropriate type */
      if (common_type == PT_TYPE_NONE	/* check if there is a valid common type between members of arg2 and arg1. */
	  || (!should_cast	/* check if there are at least two different types in arg2 */
	      && (collection_type == common_type
		  || (PT_IS_NUMERIC_TYPE (collection_type) && PT_IS_NUMERIC_TYPE (common_type)))))
	{
	  return expr;
	}

      /* we can perform an implicit cast here */
      data_type = parser_new_node (parser, PT_DATA_TYPE);
      if (data_type == NULL)
	{
	  return NULL;
	}
      data_type->info.data_type.dec_precision = 0;
      data_type->info.data_type.precision = 0;
      data_type->type_enum = common_type;
      if (PT_IS_PARAMETERIZED_TYPE (common_type))
	{
	  PT_NODE *temp = NULL;
	  int precision = 0, scale = 0;
	  int units = LANG_SYS_CODESET;	/* code set */
	  int collation_id = LANG_SYS_COLLATION;	/* collation_id */
	  bool keep_searching = true;
	  for (temp = arg2->data_type; temp != NULL && keep_searching; temp = temp->next)
	    {
	      if (temp->type_enum == PT_TYPE_NULL)
		{
		  continue;
		}

	      switch (common_type)
		{
		case PT_TYPE_CHAR:
		case PT_TYPE_BIT:
		  /* CHAR type can be common type for one of all arguments is string type */
		  if (precision < temp->info.data_type.precision)
		    {
		      precision = temp->info.data_type.precision;
		    }
		  break;
		case PT_TYPE_VARCHAR:
		  /* either all elements are already of string types or we set maximum precision */
		  if (!PT_IS_CHAR_STRING_TYPE (temp->type_enum))
		    {
		      precision = TP_FLOATING_PRECISION_VALUE;
		      /* no need to look any further, we've already found a type for which we have to set maximum
		       * precision */
		      keep_searching = false;
		      break;
		    }
		  /* an element of no fixed length (a string literal) is the longest: cast to the length of a shorter one,
		   * a longer literal would fail to coerce */
		  if (precision != TP_FLOATING_PRECISION_VALUE
		      && (temp->info.data_type.precision == TP_FLOATING_PRECISION_VALUE
			  || precision < temp->info.data_type.precision))
		    {
		      precision = temp->info.data_type.precision;
		    }
		  break;
		case PT_TYPE_VARBIT:
		  /* either all elements are already of bit types or we set maximum precision */
		  if (!PT_IS_BIT_STRING_TYPE (temp->type_enum))
		    {
		      precision = TP_FLOATING_PRECISION_VALUE;
		      /* no need to look any further, we've already found a type for which we have to set maximum
		       * precision */
		      keep_searching = false;
		      break;
		    }
		  /* as for VARCHAR, an element of no fixed length is the longest */
		  if (precision != TP_FLOATING_PRECISION_VALUE
		      && (temp->info.data_type.precision == TP_FLOATING_PRECISION_VALUE
			  || precision < temp->info.data_type.precision))
		    {
		      precision = temp->info.data_type.precision;
		    }
		  break;
		case PT_TYPE_NUMERIC:
		  /* each element is numeric, a discrete number or an ENUM */
		  if (temp->type_enum == PT_TYPE_NUMERIC)
		    {
		      if (precision < temp->info.data_type.precision)
			{
			  precision = temp->info.data_type.precision;
			}
		      if (scale < temp->info.data_type.dec_precision)
			{
			  scale = temp->info.data_type.dec_precision;
			}
		    }
		  else if (PT_IS_DISCRETE_NUMBER_TYPE (temp->type_enum) || temp->type_enum == PT_TYPE_ENUMERATION)
		    {
		      if (precision < TP_BIGINT_PRECISION)
			{
			  precision = TP_BIGINT_PRECISION;
			}
		    }
		  else
		    {
		      assert (false);
		    }
		  break;

		default:
		  assert (false);
		  break;
		}

	      if (PT_IS_STRING_TYPE (common_type) && PT_IS_STRING_TYPE (temp->type_enum))
		{
		  /* A bigger codesets's number can represent more characters. */
		  /* to_do : check to use functions pt_common_collation() or pt_make_cast_with_compatble_info(). */
		  if (units < temp->info.data_type.units)
		    {
		      units = temp->info.data_type.units;
		      collation_id = temp->info.data_type.collation_id;
		    }
		}
	    }
	  data_type->info.data_type.precision = precision;
	  data_type->info.data_type.dec_precision = scale;
	  data_type->info.data_type.units = units;
	  data_type->info.data_type.collation_id = collation_id;
	}

      arg2 = pt_wrap_collection_with_cast_op (parser, arg2, sig.arg2_type.val.type, data_type, false, true);
      if (!arg2)
	{
	  return NULL;
	}

      expr->info.expr.arg2 = arg2;
    }
  else if (PT_IS_HOSTVAR (arg2))
    {
      TP_DOMAIN *d = tp_domain_resolve_default (pt_type_enum_to_db (PT_TYPE_SET));
      SET_EXPECTED_DOMAIN (arg2, d);
      pt_preset_hostvar (parser, arg2);

      error = pt_coerce_expression_argument (parser, expr, &arg1, arg1_eq_type, NULL);
      if (error != NO_ERROR)
	{
	  return NULL;
	}
      expr->info.expr.arg1 = arg1;
    }
  else
    {
      /* This is a semantic error */
      return NULL;
    }
  return expr;
}

/*
 * pt_coerce_expr_arguments - apply signature sig to the arguments of the
 *			      expression expr
 *  return	: the (possibly modified) expr or NULL on error
 *  parser(in)	: the parser context
 *  expr(in)	: the SQL expression
 *  arg1(in)	: first argument of the expression
 *  arg2(in)	: second argument of the expression
 *  arg3(in)	: third argument of the expression
 *  sig(in)	: the expression signature
 */
static PT_NODE *
pt_coerce_expr_arguments (PARSER_CONTEXT * parser, PT_NODE * expr, PT_NODE * arg1, PT_NODE * arg2, PT_NODE * arg3,
			  EXPRESSION_SIGNATURE sig)
{
  PT_TYPE_ENUM arg1_type = PT_TYPE_NONE, arg2_type = PT_TYPE_NONE;
  PT_TYPE_ENUM arg3_type = PT_TYPE_NONE;
  PT_TYPE_ENUM arg1_eq_type = PT_TYPE_NONE, arg2_eq_type = PT_TYPE_NONE;
  PT_TYPE_ENUM arg3_eq_type = PT_TYPE_NONE;
  PT_TYPE_ENUM common_type = PT_TYPE_NONE;
  PT_NODE *arg1_dt = NULL;
  PT_NODE *arg2_dt = NULL;
  PT_NODE *arg3_dt = NULL;
  PT_OP_TYPE op;
  int error = NO_ERROR;
  PT_NODE *between = NULL;
  PT_NODE *between_ge_lt = NULL;
  PT_NODE *b1 = NULL;
  PT_NODE *b2 = NULL;

  op = expr->info.expr.op;
  if (op == PT_NOT_BETWEEN)
    {
      /* x NOT BETWEEN a AND b is evaluated as NOT (x >= a AND x <= b) (pt_to_pred_expr_local_with_arg ()), and the
       * NOT (x BETWEEN a AND b) of a search condition becomes one (pt_cnf ()). Decide its operand types as for
       * BETWEEN, or a row can satisfy both x BETWEEN a AND b and its negation, or neither. */
      op = PT_BETWEEN;
    }

  arg1 = expr->info.expr.arg1;
  if (arg1)
    {
      arg1_type = arg1->type_enum;
    }

  arg2 = expr->info.expr.arg2;
  if (arg2)
    {
      arg2_type = arg2->type_enum;

      if (op == PT_WIDTH_BUCKET)
	{
	  arg2_type = pt_get_common_arg_type_of_width_bucket (parser, expr);
	}
    }

  arg3 = expr->info.expr.arg3;
  if (arg3)
    {
      arg3_type = arg3->type_enum;
    }

  arg1_eq_type = pt_get_equivalent_type_with_op (sig.arg1_type, arg1_type, op);
  arg2_eq_type = pt_get_equivalent_type_with_op (sig.arg2_type, arg2_type, op);
  arg3_eq_type = pt_get_equivalent_type_with_op (sig.arg3_type, arg3_type, op);

  if (pt_is_symmetric_op (op))
    {
      if (pt_is_enumeration_special_comparison (arg1, op, arg2))
	{
	  /* In case of 'ENUM = const' we need to convert the right argument to the ENUM type in order to preserve an
	   * eventual index scan on left argument */
	  common_type = PT_TYPE_ENUMERATION;
	}
      else
	{
	  /* We should make sure that, for symmetric operators, all arguments are of the same type. */
	  common_type = pt_infer_common_type (op, &arg1_eq_type, &arg2_eq_type, &arg3_eq_type, expr->expected_domain);
	}

      if (common_type == PT_TYPE_NONE)
	{
	  /* this is an error */
	  return NULL;
	}

      if (pt_is_range_or_comp (op)
	  && (!PT_IS_NUMERIC_TYPE (arg1_type) || !PT_IS_NUMERIC_TYPE (arg2_type)
	      || (arg3_type != PT_TYPE_NONE && !PT_IS_NUMERIC_TYPE (arg3_type))))
	{
	  /* cast value when comparing column with value */
	  if (PT_IS_NAME_NODE (arg1) && PT_IS_VALUE_NODE (arg2)
	      && (arg3_type == PT_TYPE_NONE || PT_IS_VALUE_NODE (arg3)) && arg1_type != PT_TYPE_ENUMERATION)
	    {
	      if ((arg1_type == PT_TYPE_NA || arg1_type == PT_TYPE_NULL) && common_type != PT_TYPE_NULL)
		{
		  /* NA or all-NULL column vs constant: use inferred type (e.g. string literal) */
		  arg1_eq_type = arg2_eq_type = common_type;
		}
	      else
		{
		  arg1_eq_type = arg2_eq_type = arg1_type;
		}
	      if (arg3_type != PT_TYPE_NONE)
		{
		  arg3_eq_type = (arg1_type == PT_TYPE_NULL) ? arg1_eq_type : arg1_type;
		}

	      /* if column type is number (except NUMERIC), the rule decides the type of the constants */
	      if (PT_IS_NUMERIC_TYPE (arg1_type) && arg1_type != PT_TYPE_NUMERIC)
		{
		  PT_TYPE_ENUM constant_eq_type = PT_TYPE_NONE;

		  if (pt_number_column_constants_type (parser, op, arg1_type, arg2, arg3, false, &constant_eq_type)
		      != NO_ERROR)
		    {
		      return NULL;
		    }
		  /* a string constant that the rule made a NUMERIC value has its new type */
		  arg2_type = arg2->type_enum;
		  if (arg3 != NULL)
		    {
		      arg3_type = arg3->type_enum;
		    }
		  if (arg2_type != arg1_type)
		    {
		      arg2_eq_type = constant_eq_type;
		    }
		  if (arg3_type != PT_TYPE_NONE && arg3_type != arg1_type)
		    {
		      arg3_eq_type = constant_eq_type;
		    }
		}
	    }
	  else if (PT_IS_NAME_NODE (arg2) && PT_IS_VALUE_NODE (arg1) && arg3_type == PT_TYPE_NONE
		   && arg2_type != PT_TYPE_ENUMERATION)
	    {
	      if ((arg2_type == PT_TYPE_NA || arg2_type == PT_TYPE_NULL) && common_type != PT_TYPE_NULL)
		{
		  arg1_eq_type = arg2_eq_type = common_type;
		}
	      else
		{
		  arg1_eq_type = arg2_eq_type = arg2_type;
		}
	      if (PT_IS_NUMERIC_TYPE (arg2_type) && arg2_type != PT_TYPE_NUMERIC)
		{
		  PT_TYPE_ENUM constant_eq_type = PT_TYPE_NONE;

		  if (pt_number_column_constants_type (parser, op, arg2_type, arg1, NULL, false, &constant_eq_type)
		      != NO_ERROR)
		    {
		      return NULL;
		    }
		  arg1_type = arg1->type_enum;
		  if (arg1_type != arg2_type)
		    {
		      arg1_eq_type = constant_eq_type;
		    }
		}
	    }
	  else if (PT_ARE_COMPARABLE_CHAR_TYPE (arg1_type, arg2_type))
	    {
	      if (PT_IS_NAME_NODE (arg1) && !PT_IS_NAME_NODE (arg2))
		{
		  arg1_eq_type = arg2_eq_type = arg1_type;
		  if (arg3_type != PT_TYPE_NONE)
		    {
		      arg3_eq_type = arg1_type;
		    }
		}
	      if (PT_IS_NAME_NODE (arg2) && !PT_IS_NAME_NODE (arg1))
		{
		  arg1_eq_type = arg2_eq_type = arg2_type;
		  if (arg3_type != PT_TYPE_NONE)
		    {
		      arg3_eq_type = arg2_type;
		    }
		}
	    }
	  else if (arg1_type == PT_TYPE_NA && PT_IS_CHAR_STRING_TYPE (arg2_type)
		   && PT_IS_NAME_NODE (arg1) && !PT_IS_NAME_NODE (arg2))
	    {
	      arg1_eq_type = arg2_eq_type = arg2_type;
	    }
	  else if (arg2_type == PT_TYPE_NA && PT_IS_CHAR_STRING_TYPE (arg1_type)
		   && PT_IS_NAME_NODE (arg2) && !PT_IS_NAME_NODE (arg1))
	    {
	      arg1_eq_type = arg2_eq_type = arg1_type;
	    }
	}

      if (pt_is_range_comp_op (op))
	{
	  if (PT_ARE_COMPARABLE_NO_CHAR (arg1_eq_type, arg1_type))
	    {
	      arg1_eq_type = arg1_type;
	    }
	  if (PT_ARE_COMPARABLE_NO_CHAR (arg2_eq_type, arg2_type))
	    {
	      arg2_eq_type = arg2_type;
	    }
	  if (PT_ARE_COMPARABLE_NO_CHAR (arg3_eq_type, arg3_type))
	    {
	      arg3_eq_type = arg3_type;
	    }
	}
      else if (pt_is_comp_op (op))
	{
	  /* do not cast between numeric types or char types for comparison operators */
	  if (PT_ARE_COMPARABLE (arg1_eq_type, arg1_type))
	    {
	      arg1_eq_type = arg1_type;
	    }
	  if (PT_ARE_COMPARABLE (arg2_eq_type, arg2_type))
	    {
	      arg2_eq_type = arg2_type;
	    }
	  if (PT_ARE_COMPARABLE (arg3_eq_type, arg3_type))
	    {
	      arg3_eq_type = arg3_type;
	    }
	}

      if (PT_IS_COLLECTION_TYPE (common_type))
	{
	  /* We do not perform implicit casts on collection types. The following code will only handle constant
	   * arguments. */
	  if ((arg1_eq_type != PT_TYPE_NONE && !PT_IS_COLLECTION_TYPE (arg1_eq_type))
	      || (arg2_eq_type != PT_TYPE_NONE && !PT_IS_COLLECTION_TYPE (arg2_eq_type))
	      || (arg3_eq_type != PT_TYPE_NONE && !PT_IS_COLLECTION_TYPE (arg3_eq_type)))
	    {
	      return NULL;
	    }
	  else
	    {
	      if (pt_is_symmetric_type (common_type))
		{
		  if (arg1_eq_type != common_type && arg1_eq_type != PT_TYPE_NONE)
		    {
		      pt_coerce_value (parser, arg1, arg1, common_type, PT_NODE_DATA_TYPE (arg1));
		      arg1_type = common_type;
		    }
		  if (arg2_type != common_type && arg2_eq_type != PT_TYPE_NONE)
		    {
		      pt_coerce_value (parser, arg2, arg2, common_type, PT_NODE_DATA_TYPE (arg2));
		      arg2_type = common_type;
		    }
		}
	      /* we're not casting collection types in this context but we should "propagate" types -- to an operation
	       * whose result is a collection.  CBRD-28066: a comparison's result is a logical value; the element types
	       * of its operands are not its data type (the result column's domain is built from it, and an element
	       * domain whose collation a bound value decides failed the query type copy) */
	      const bool logical_result = (sig.return_type.type == pt_arg_type::NORMAL
					   && sig.return_type.val.type == PT_TYPE_LOGICAL);
	      if (arg2_type != PT_TYPE_NONE && !logical_result)
		{
		  pt_propagate_types (parser, expr, PT_NODE_DATA_TYPE (arg1), PT_NODE_DATA_TYPE (arg2));
		}
	      if (arg3_type != PT_TYPE_NONE && !logical_result)
		{
		  pt_propagate_types (parser, expr, PT_NODE_DATA_TYPE (arg2), PT_NODE_DATA_TYPE (arg3));
		}
	      expr->info.expr.arg1 = arg1;
	      expr->info.expr.arg2 = arg2;
	      expr->info.expr.arg3 = arg3;
	      return expr;
	    }
	}
    }

  /* We might have decided a new type for arg1 based on the common_type but, if the signature defines an exact type, we
   * should keep it. For example, + is a symmetric operator but also defines date + bigint which is not symmetric and
   * we have to keep the bigint type even if the common type is date. This is why, before coercing expression
   * arguments, we check the signature that we decided to apply */
  if (sig.arg1_type.type == pt_arg_type::NORMAL)
    {
      arg1_eq_type = sig.arg1_type.val.type;
    }
  if (PT_IS_RECURSIVE_EXPRESSION (expr) && expr->info.expr.recursive_type != PT_TYPE_NONE)
    {
      /* In case of recursive expression (PT_GREATEST, PT_LEAST, ...) the common type is stored in recursive_type */
      arg1_eq_type = expr->info.expr.recursive_type;
    }
  error = pt_coerce_expression_argument (parser, expr, &arg1, arg1_eq_type, arg1_dt);
  if (error != NO_ERROR)
    {
      return NULL;
    }
  else
    {
      expr->info.expr.arg1 = arg1;
    }

  if (sig.arg2_type.type == pt_arg_type::NORMAL)
    {
      arg2_eq_type = sig.arg2_type.val.type;
    }
  if (PT_IS_RECURSIVE_EXPRESSION (expr) && expr->info.expr.recursive_type != PT_TYPE_NONE)
    {
      /* In case of recursive expression (PT_GREATEST, PT_LEAST, ...) the common type is stored in recursive_type */
      arg2_eq_type = expr->info.expr.recursive_type;
    }

  if (op != PT_WIDTH_BUCKET)
    {
      error = pt_coerce_expression_argument (parser, expr, &arg2, arg2_eq_type, arg2_dt);
      if (error != NO_ERROR)
	{
	  return NULL;
	}
      else
	{
	  expr->info.expr.arg2 = arg2;
	}
    }
  else
    {
      /* width_bucket is a special case. It has 4 params the 2nd and 3rd args are coerced here */
      between = expr->info.expr.arg2;
      if (between == NULL || between->node_type != PT_EXPR || between->info.expr.op != PT_BETWEEN)
	{
	  return NULL;
	}

      between_ge_lt = between->info.expr.arg2;
      if (between_ge_lt == NULL || between_ge_lt->node_type != PT_EXPR
	  || between_ge_lt->info.expr.op != PT_BETWEEN_GE_LT)
	{
	  return NULL;
	}

      /* 2nd, 3rd param of width_bucket */
      b1 = between_ge_lt->info.expr.arg1;
      b2 = between_ge_lt->info.expr.arg2;
      assert (b1 != NULL && b2 != NULL);

      error = pt_coerce_expression_argument (parser, between_ge_lt, &b1, arg2_eq_type, arg1_dt);
      if (error != NO_ERROR)
	{
	  return NULL;
	}
      else
	{
	  between_ge_lt->info.expr.arg1 = b1;
	}

      error = pt_coerce_expression_argument (parser, between_ge_lt, &b2, arg2_eq_type, arg2_dt);
      if (error != NO_ERROR)
	{
	  return NULL;
	}
      else
	{
	  between_ge_lt->info.expr.arg2 = b2;
	}
    }

  if (sig.arg3_type.type == pt_arg_type::NORMAL)
    {
      arg3_eq_type = sig.arg3_type.val.type;
    }
  error = pt_coerce_expression_argument (parser, expr, &arg3, arg3_eq_type, arg3_dt);
  if (error != NO_ERROR)
    {
      return NULL;
    }
  else
    {
      expr->info.expr.arg3 = arg3;
    }

  return expr;
}

/*
 * pt_is_range_comp_op () - return true if the op is related to range
 *  return  : true if the operatior is of range
 *  op (in) : operator
 */
static bool
pt_is_range_comp_op (PT_OP_TYPE op)
{
  switch (op)
    {
    case PT_GE:
    case PT_GT:
    case PT_LT:
    case PT_LE:
    case PT_GT_INF:
    case PT_LT_INF:
    case PT_BETWEEN_GE_LE:
    case PT_BETWEEN_GE_LT:
    case PT_BETWEEN_GT_LE:
    case PT_BETWEEN_GT_LT:
    case PT_BETWEEN_EQ_NA:
    case PT_BETWEEN_INF_LE:
    case PT_BETWEEN_INF_LT:
    case PT_BETWEEN_GE_INF:
    case PT_BETWEEN_GT_INF:
    case PT_RANGE:
      return 1;
    default:
      return 0;
    }
}

/*
 * pt_is_range_expression () - return true if the expression is evaluated
 *				 as a logical expression
 *  return  : true if the expression is of type logical
 *  op (in) : the expression
 */
static bool
pt_is_range_expression (const PT_OP_TYPE op)
{
  switch (op)
    {
    case PT_GE_SOME:
    case PT_GT_SOME:
    case PT_LT_SOME:
    case PT_LE_SOME:
    case PT_GE_ALL:
    case PT_GT_ALL:
    case PT_LT_ALL:
    case PT_LE_ALL:
    case PT_EQ_SOME:
    case PT_NE_SOME:
    case PT_EQ_ALL:
    case PT_NE_ALL:
    case PT_IS_IN:
    case PT_IS_NOT_IN:
      return true;
    default:
      return false;
    }
  return false;
}

/*
 * pt_is_range_or_comp () - return true if the operator is range or comparison
 *  return:
 *  op(in):
 */
static bool
pt_is_range_or_comp (PT_OP_TYPE op)
{
  switch (op)
    {
    case PT_EQ:
    case PT_NE:
    case PT_GE:
    case PT_GT:
    case PT_LT:
    case PT_LE:
    case PT_NULLSAFE_EQ:
    case PT_GT_INF:
    case PT_LT_INF:
    case PT_BETWEEN:
    case PT_BETWEEN_GE_LE:
    case PT_BETWEEN_GE_LT:
    case PT_BETWEEN_GT_LE:
    case PT_BETWEEN_GT_LT:
    case PT_BETWEEN_INF_LE:
    case PT_BETWEEN_INF_LT:
    case PT_BETWEEN_GE_INF:
    case PT_BETWEEN_GT_INF:
      return true;
    default:
      return false;
    }
}

/*
 * pt_is_null_or_cast_of_null () - is the node NULL, or a CAST (NULL AS type) that is kept unfolded as a typed NULL
 *   return: true if so
 *   node(in): expression argument
 *
 *   Note: arithmetic on a typed NULL (CAST (NULL AS INT) + 1) is NULL too. It stays unfolded for its type, as the
 *	   arithmetic on an untyped NULL used to fold into NULL. A string '+' is left out, as it concatenates and
 *	   oracle_style_empty_string takes NULL for an empty string there.
 */
static bool
pt_is_null_or_cast_of_null (const PT_NODE * node)
{
  if (node == NULL)
    {
      return false;
    }

  if (node->type_enum == PT_TYPE_NULL)
    {
      return true;
    }

  if (node->node_type != PT_EXPR)
    {
      return false;
    }

  switch (node->info.expr.op)
    {
    case PT_CAST:
      return pt_is_null_or_cast_of_null (node->info.expr.arg1);

    case PT_UNARY_MINUS:
    case PT_PLUS:
    case PT_MINUS:
    case PT_TIMES:
    case PT_DIVIDE:
    case PT_MOD:
      if (!PT_IS_NUMERIC_TYPE (node->type_enum) && !PT_IS_DATE_TIME_TYPE (node->type_enum))
	{
	  return false;
	}
      return (pt_is_null_or_cast_of_null (node->info.expr.arg1) || pt_is_null_or_cast_of_null (node->info.expr.arg2));

    default:
      return false;
    }
}

/*
 * pt_is_null_fold_operand () - is the operand NULL for constant folding
 *   return: true if so
 *   expr(in): expression being folded
 *   opd(in): operand of expr
 *
 *   Note: a CAST (NULL AS type) operand is kept unfolded only to keep its type. A predicate has no use for the type, so
 *	   there it is NULL like any other, and the predicate still folds.
 */
static bool
pt_is_null_fold_operand (const PT_NODE * expr, const PT_NODE * opd)
{
  if (opd->type_enum == PT_TYPE_NA || opd->type_enum == PT_TYPE_NULL)
    {
      return true;
    }

  return expr->type_enum == PT_TYPE_LOGICAL && pt_is_null_or_cast_of_null (opd);
}

static bool
does_op_specially_treat_null_arg (PT_OP_TYPE op)
{
  if (pt_is_operator_logical (op))
    {
      return true;
    }

  switch (op)
    {
    case PT_NVL:
    case PT_IFNULL:
    case PT_ISNULL:
    case PT_NVL2:
    case PT_COALESCE:
    case PT_NULLIF:
    case PT_TRANSLATE:
    case PT_RAND:
    case PT_DRAND:
    case PT_RANDOM:
    case PT_DRANDOM:
    case PT_CONCAT:
    case PT_CONCAT_WS:
    case PT_TO_CHAR:
    case PT_UUID:
      return true;
    case PT_REPLACE:
    case PT_STRCAT:
      return prm_get_bool_value (PRM_ID_ORACLE_STYLE_EMPTY_STRING);
    default:
      return false;
    }
}

/*
 * pt_eval_prop_op_allow_default () - the allow_default of an operator, for the completeness gate
 *   return: PT_ALLOW_DEFAULT, or -1 for the two operators a DEFAULT expression is transparent through
 *   op(in): a PT_OP_TYPE
 */
int
pt_eval_prop_op_allow_default (int op)
{
  if (PT_IS_DEFAULT_TRANSPARENT_OP (op))
    {
      return -1;
    }
  return (int) pt_get_op_allow_default ((PT_OP_TYPE) op);
}

/*
 * pt_eval_prop_check_overload () - the rules of the completeness gates for one overload of an operator or function
 *   return: number of violations
 *   prop(in): the evaluation properties of the overload
 *   allow(in): the allow_default of the code (its first overload)
 *   kind(in), code(in), unit(in), i(in): what to name in a report: "op" or "function", its code, "overload" or
 *	"signature", its index
 */
int
pt_eval_prop_check_overload (const PT_EVAL_PROP * prop, PT_ALLOW_DEFAULT allow, const char *kind, int code,
			     const char *unit, int i)
{
  int violations = 0;

  if (prop->allow_default != allow)
    {
      violations++;
      fprintf (stderr, "eval-prop gate: %s %d allow_default differs across %ss\n", kind, code, unit);
    }
  if (prop->allow_default == PT_DEFAULT_ALLOWED && prop->volatility == PT_VOLATILITY_UNSET)
    {
      violations++;
      fprintf (stderr, "eval-prop gate: %s %d %s %d is allowed in a DEFAULT without a volatility\n", kind, code, unit,
	       i);
    }
  if (prop->allow_default != PT_DEFAULT_ALLOWED
      && (prop->volatility != PT_VOLATILITY_UNSET || prop->si_requirement != PT_SI_NONE))
    {
      violations++;
      fprintf (stderr, "eval-prop gate: %s %d %s %d has properties nothing reads\n", kind, code, unit, i);
    }
  return violations;
}

/*
 * pt_eval_prop_self_check_ops () - completeness gate over the operators
 *   return: number of violations (0: the classification is consistent)
 *
 * Checks every operator with signatures:
 *   - its overloads agree on allow_default (it is read per code);
 *   - allowed in a DEFAULT: every overload has a volatility, or a DEFAULT using it could not be stored;
 *   - not allowed (forbidden or held back): no overload has one, since nothing reads it and so nothing verifies it;
 *   - allowed in a DEFAULT: an overload declares the statement clock exactly when the operator reads it without an
 *     argument (pt_op_reads_statement_clock), or a stamped node would be evaluated on the client without the clock.
 * Whether a held-back operator is held back on purpose is checked by the unit test, which lists them.
 */
int
pt_eval_prop_self_check_ops (void)
{
  int violations = 0;
  int opcode, i;

  for (opcode = PT_AND; opcode < PT_LAST_OPCODE; opcode++)
    {
      EXPRESSION_DEFINITION def;
      PT_ALLOW_DEFAULT allow;
      bool declares_clock = false;

      if (!pt_get_expression_definition ((PT_OP_TYPE) opcode, &def) || def.overloads_count <= 0)
	{
	  continue;
	}

      allow = def.overloads[0].prop.allow_default;
      for (i = 0; i < def.overloads_count; i++)
	{
	  const PT_EVAL_PROP *prop = &def.overloads[i].prop;

	  violations += pt_eval_prop_check_overload (prop, allow, "op", opcode, "overload", i);
	  if ((prop->si_requirement & PT_SI_SYS_DATETIME) != 0)
	    {
	      declares_clock = true;
	    }
	}
      if (allow == PT_DEFAULT_ALLOWED && declares_clock != pt_op_reads_statement_clock ((PT_OP_TYPE) opcode, NULL))
	{
	  violations++;
	  fprintf (stderr, "eval-prop gate: op %d declares the statement clock differently from its code\n", opcode);
	}
    }

  return violations;
}

/*
 *  pt_apply_expressions_definition () - evaluate which expression signature
 *					 best matches the received arguments
 *					 and cast arguments to the types
 *					 described in the signature
 *  return	: NO_ERROR or error code
 *  parser(in)	: the parser context
 *  node(in/out): an SQL expression
 */
static int
pt_apply_expressions_definition (PARSER_CONTEXT * parser, PT_NODE ** node)
{
  PT_OP_TYPE op;
  PT_NODE *arg1 = NULL, *arg2 = NULL, *arg3 = NULL;
  PT_TYPE_ENUM arg1_type = PT_TYPE_NONE, arg2_type = PT_TYPE_NONE;
  PT_TYPE_ENUM arg3_type = PT_TYPE_NONE;
  EXPRESSION_DEFINITION def;
  PT_NODE *expr = *node;
  int matches = 0, best_match = -1, i = 0;
  EXPRESSION_SIGNATURE sig;

  if (expr->node_type != PT_EXPR)
    {
      return NO_ERROR;
    }
  op = expr->info.expr.op;
  if (!pt_get_expression_definition (op, &def))
    {
      *node = NULL;
      return NO_ERROR;
    }

  if (PT_IS_RECURSIVE_EXPRESSION (expr) && expr->info.expr.recursive_type != PT_TYPE_NONE)
    {
      arg1_type = arg2_type = expr->info.expr.recursive_type;
    }
  else
    {
      arg1 = expr->info.expr.arg1;
      if (arg1)
	{
	  arg1_type = arg1->type_enum;
	}

      arg2 = expr->info.expr.arg2;
      if (arg2)
	{
	  arg2_type = arg2->type_enum;

	  if (op == PT_WIDTH_BUCKET)
	    {
	      arg2_type = pt_get_common_arg_type_of_width_bucket (parser, expr);
	    }
	}
    }

  arg3 = expr->info.expr.arg3;
  if (arg3)
    {
      arg3_type = arg3->type_enum;
    }

  /* check the expression contains NULL argument. If the op does not specially treat NULL args, for instance, NVL,
   * NVL2, IS [NOT] NULL and so on, just decide the retun type as NULL. */
  if (!does_op_specially_treat_null_arg (op)
      && ((arg1 && !arg1->flag.is_added_by_parser && arg1_type == PT_TYPE_NULL)
	  || (arg2 && !arg2->flag.is_added_by_parser && arg2_type == PT_TYPE_NULL)
	  || (arg3 && !arg3->flag.is_added_by_parser && arg3_type == PT_TYPE_NULL)))
    {
      expr->type_enum = PT_TYPE_NULL;
      return NO_ERROR;
    }

  /* UUID does not accept a NULL version argument, typed (CAST (NULL AS type)) or not */
  if (op == PT_UUID && pt_is_null_or_cast_of_null (arg1))
    {
      PT_ERRORm (parser, expr, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_UUID_INVALID_ARG);
      return ER_FAILED;
    }

  best_match = 0;
  matches = -1;
  for (i = 0; i < def.overloads_count; i++)
    {
      int match_cnt = 0;
      if (pt_are_unmatchable_types (def.overloads[i].arg1_type, arg1_type))
	{
	  match_cnt = -1;
	  continue;
	}
      if (pt_are_equivalent_types (def.overloads[i].arg1_type, arg1_type))
	{
	  match_cnt++;
	}
      if (pt_are_unmatchable_types (def.overloads[i].arg2_type, arg2_type))
	{
	  match_cnt = -1;
	  continue;
	}
      if (pt_are_equivalent_types (def.overloads[i].arg2_type, arg2_type))
	{
	  match_cnt++;
	}
      if (pt_are_unmatchable_types (def.overloads[i].arg3_type, arg3_type))
	{
	  match_cnt = -1;
	  continue;
	}
      if (pt_are_equivalent_types (def.overloads[i].arg3_type, arg3_type))
	{
	  match_cnt++;
	}
      if (match_cnt == 3)
	{
	  best_match = i;
	  break;
	}
      else if (match_cnt > matches)
	{
	  matches = match_cnt;
	  best_match = i;
	}
    }

  if (best_match == -1)
    {
      /* if best_match is -1 then we have an expression definition but it cannot be applied on this arguments. */
      expr->node_type = PT_NODE_NONE;
      return ER_FAILED;
    }

  sig = def.overloads[best_match];

  /* the node behaves as the overload matched for its argument types: RAND () and RAND (seed) differ */
  expr->info.expr.expr_volatility = sig.prop.volatility;
  expr->info.expr.expr_si_requirement = sig.prop.si_requirement;
  if (op == PT_UUID && pt_op_reads_statement_clock (op, arg1))
    {
      /* the version decides: only UUID (7), or a version known at evaluation, reads the statement clock */
      expr->info.expr.expr_si_requirement |= PT_SI_SYS_DATETIME;
    }

  if (pt_is_range_expression (op))
    {
      /* Range expressions are expressions that compare an argument with a subquery or a collection. We handle these
       * expressions separately */
      expr = pt_coerce_range_expr_arguments (parser, expr, arg1, arg2, arg3, sig);
    }
  else
    {
      expr = pt_coerce_expr_arguments (parser, expr, arg1, arg2, arg3, sig);
    }
  if (expr == NULL)
    {
      return ER_FAILED;
    }

  if (pt_is_op_hv_late_bind (op)
      && (arg1_type == PT_TYPE_MAYBE || arg2_type == PT_TYPE_MAYBE || arg3_type == PT_TYPE_MAYBE)
      && !(op == PT_ADDTIME && PT_IS_STRING_TYPE (arg1_type)))
    {
      /* an operator whose result type an undetermined argument can still change; ADDTIME's result is resolved by its
       * first argument alone, and a string first argument is VARCHAR (the manual's "date/time string" row) */
      expr->type_enum = PT_TYPE_MAYBE;
    }
  else
    {
      expr->type_enum = pt_expr_get_return_type (expr, sig);
    }

  /* re-read arguments to include the wrapped-cast */
  arg1 = expr->info.expr.arg1;
  arg2 = expr->info.expr.arg2;

  if (PT_IS_PARAMETERIZED_TYPE (expr->type_enum)
      && pt_upd_domain_info (parser, arg1, arg2, op, expr->type_enum, expr) != NO_ERROR)
    {
      expr = NULL;
      return ER_FAILED;
    }
  *node = expr;
  return NO_ERROR;
}

/*
 * pt_expr_get_return_type () - get the return type of an expression based on
 *				the expression signature and the types of its
 *				arguments
 *  return  : the expression return type
 *  expr(in): an SQL expression
 *  sig(in) : the expression signature
 *
 *  Remarks: This function is called after the expression signature has been
 *	     decided and the expression arguments have been wrapped with CASTs
 *	     to the type described in the signature. At this point we can
 *	     decide the return type based on the argument types which are
 *	     proper CUBRID types (i.e.: not generic types)
 */
static PT_TYPE_ENUM
pt_expr_get_return_type (PT_NODE * expr, const EXPRESSION_SIGNATURE sig)
{
  PT_TYPE_ENUM arg1_type = PT_TYPE_NONE, arg2_type = PT_TYPE_NONE;
  PT_TYPE_ENUM arg3_type = PT_TYPE_NONE;

  if (sig.return_type.type == pt_arg_type::NORMAL)
    {
      /* if the signature does not define a generic type, return the defined type */
      return sig.return_type.val.type;
    }

  if (expr->info.expr.arg1)
    {
      arg1_type = expr->info.expr.arg1->type_enum;
      if (arg1_type == PT_TYPE_MAYBE)
	{
	  if (expr->info.expr.arg1->expected_domain)
	    {
	      /* we were able to decide an expected domain for this argument and we can use it in deciding the return
	       * type */
	      arg1_type = pt_db_to_type_enum (expr->info.expr.arg1->expected_domain->type->id);
	    }
	}
    }

  if (expr->info.expr.arg2)
    {
      arg2_type = expr->info.expr.arg2->type_enum;
      if (arg2_type == PT_TYPE_MAYBE)
	{
	  if (expr->info.expr.arg2->expected_domain)
	    {
	      /* we were able to decide an expected domain for this argument and we can use it in deciding the return
	       * type */
	      arg2_type = pt_db_to_type_enum (expr->info.expr.arg2->expected_domain->type->id);
	    }
	}
    }

  if (expr->info.expr.arg3)
    {
      arg3_type = expr->info.expr.arg3->type_enum;
      if (arg3_type == PT_TYPE_MAYBE)
	{
	  if (expr->info.expr.arg3->expected_domain)
	    {
	      /* we were able to decide an expected domain for this argument and we can use it in deciding the return
	       * type */
	      arg3_type = pt_db_to_type_enum (expr->info.expr.arg3->expected_domain->type->id);
	    }
	}
    }

  /* the return type of the signature is a generic type */
  switch (sig.return_type.val.generic_type)
    {
    case PT_GENERIC_TYPE_STRING:
      {
	/* The return type might be CHAR, VARCHAR. Since not all arguments are required to be of
	 * string type, we have to infer the return type based only on the string type arguments */
	PT_TYPE_ENUM common_type = PT_TYPE_NONE;
	if (PT_IS_STRING_TYPE (arg1_type))
	  {
	    common_type = arg1_type;
	    if (PT_IS_STRING_TYPE (arg2_type))
	      {
		common_type = pt_common_type (arg1_type, arg2_type);
		if (PT_IS_STRING_TYPE (arg3_type))
		  {
		    common_type = pt_common_type (common_type, arg3_type);
		  }
		return common_type;
	      }

	    if (PT_IS_STRING_TYPE (arg3_type))
	      {
		common_type = pt_common_type (common_type, arg3_type);
	      }
	    return common_type;
	  }
	/* arg1 is not string type */
	if (PT_IS_STRING_TYPE (arg2_type))
	  {
	    common_type = arg2_type;
	    if (PT_IS_STRING_TYPE (arg3_type))
	      {
		common_type = pt_common_type (common_type, arg3_type);
	      }
	    return common_type;
	  }

	/* arg1 and arg2 are not of string type */
	if (PT_IS_STRING_TYPE (arg3_type))
	  {
	    return arg3_type;
	  }

	if (common_type != PT_TYPE_NONE)
	  {
	    return common_type;
	  }
	break;
      }

    case PT_GENERIC_TYPE_STRING_VARYING:
      {
	return PT_TYPE_VARCHAR;
      }

    case PT_GENERIC_TYPE_CHAR:
      if (arg1_type == PT_TYPE_VARCHAR || arg2_type == PT_TYPE_VARCHAR || arg3_type == PT_TYPE_VARCHAR)
	{
	  return PT_TYPE_VARCHAR;
	}
      return PT_TYPE_CHAR;

    case PT_GENERIC_TYPE_NUMBER:
    case PT_GENERIC_TYPE_DISCRETE_NUMBER:
    case PT_GENERIC_TYPE_ANY:
    case PT_GENERIC_TYPE_DATE:
    case PT_GENERIC_TYPE_DATETIME:
    case PT_GENERIC_TYPE_SEQUENCE:
    case PT_GENERIC_TYPE_BIT:
      {
	PT_TYPE_ENUM common_type = PT_TYPE_NONE;
	if (arg2_type == PT_TYPE_NONE
	    || (!pt_is_symmetric_op (expr->info.expr.op) && !pt_is_op_with_forced_common_type (expr->info.expr.op)))
	  {
	    return arg1_type;
	  }
	common_type = pt_common_type (arg1_type, arg2_type);
	if (arg3_type != PT_TYPE_NONE)
	  {
	    common_type = pt_common_type (common_type, arg3_type);
	  }

	if (common_type != PT_TYPE_NONE)
	  {
	    return common_type;
	  }
	break;
      }
    default:
      break;
    }

  /* we might reach this point on expressions with a single argument of value null */
  if (arg1_type == PT_TYPE_NULL)
    {
      return PT_TYPE_NULL;
    }
  return PT_TYPE_NONE;
}

/*
 * pt_is_symmetric_type () -
 *   return:
 *   type_enum(in):
 */
static bool
pt_is_symmetric_type (const PT_TYPE_ENUM type_enum)
{
  switch (type_enum)
    {
    case PT_TYPE_INTEGER:
    case PT_TYPE_BIGINT:
    case PT_TYPE_FLOAT:
    case PT_TYPE_DOUBLE:
    case PT_TYPE_NUMERIC:
    case PT_TYPE_SMALLINT:
    case PT_TYPE_MONETARY:

    case PT_TYPE_LOGICAL:

    case PT_TYPE_SET:
    case PT_TYPE_MULTISET:
    case PT_TYPE_SEQUENCE:
    case PT_TYPE_OBJECT:

    case PT_TYPE_VARCHAR:
    case PT_TYPE_CHAR:
    case PT_TYPE_VARBIT:
    case PT_TYPE_BIT:
      return true;

    default:
      return false;
    }
}

/*
 * pt_is_string_argument () - CBRD-28629: whether every signature of the operator that has the argument (0 for the
 *   first) takes a string there: type checking casts there an operand it could not type into a string
 */
bool
pt_is_string_argument (const PT_OP_TYPE op, const int arg_index)
{
  EXPRESSION_DEFINITION def;
  if (arg_index < 0 || arg_index > 2 || !pt_get_expression_definition (op, &def))
    {
      return false;
    }
  bool has_argument = false;
  for (int i = 0; i < def.overloads_count; i++)
    {
      const EXPRESSION_SIGNATURE *sig = &def.overloads[i];
      const PT_ARG_TYPE *arg = arg_index == 0 ? &sig->arg1_type : arg_index == 1 ? &sig->arg2_type : &sig->arg3_type;
      if (arg->type == pt_arg_type::NORMAL && arg->val.type == PT_TYPE_NONE)
	{
	  /* a signature without the argument (the one-argument LTRIM, FROM_UNIXTIME without a format) */
	  continue;
	}
      const bool takes_string = arg->type == pt_arg_type::NORMAL ? PT_IS_CHAR_STRING_TYPE (arg->val.type)
	: arg->type == pt_arg_type::GENERIC && (arg->val.generic_type == PT_GENERIC_TYPE_STRING
						|| arg->val.generic_type == PT_GENERIC_TYPE_STRING_VARYING
						|| arg->val.generic_type == PT_GENERIC_TYPE_CHAR);
      if (!takes_string)
	{
	  return false;
	}
      has_argument = true;
    }
  return has_argument;
}

/*
 * pt_is_symmetric_op () -
 *   return:
 *   op(in):
 */
bool
pt_is_symmetric_op (const PT_OP_TYPE op)
{
  switch (op)
    {
    case PT_FUNCTION_HOLDER:
    case PT_ASSIGN:
    case PT_GE_SOME:
    case PT_GT_SOME:
    case PT_LT_SOME:
    case PT_LE_SOME:
    case PT_GE_ALL:
    case PT_GT_ALL:
    case PT_LT_ALL:
    case PT_LE_ALL:
    case PT_EQ_SOME:
    case PT_NE_SOME:
    case PT_EQ_ALL:
    case PT_NE_ALL:
    case PT_IS_IN:
    case PT_IS_NOT_IN:
    case PT_IS_NULL:
    case PT_IS_NOT_NULL:
    case PT_POSITION:
    case PT_FINDINSET:
    case PT_SUBSTRING:
    case PT_SUBSTRING_INDEX:
    case PT_OCTET_LENGTH:
    case PT_BIT_LENGTH:
    case PT_CHAR_LENGTH:
    case PT_BIN:
    case PT_TRIM:
    case PT_LTRIM:
    case PT_RTRIM:
    case PT_LIKE_LOWER_BOUND:
    case PT_LIKE_UPPER_BOUND:
    case PT_LPAD:
    case PT_RPAD:
    case PT_REPEAT:
    case PT_REPLACE:
    case PT_TRANSLATE:
    case PT_ADD_MONTHS:
    case PT_LAST_DAY:
    case PT_MONTHS_BETWEEN:
    case PT_SYS_DATE:
    case PT_CURRENT_DATE:
    case PT_SYS_TIME:
    case PT_CURRENT_TIME:
    case PT_SYS_TIMESTAMP:
    case PT_CURRENT_TIMESTAMP:
    case PT_SYS_DATETIME:
    case PT_CURRENT_DATETIME:
    case PT_UTC_TIME:
    case PT_UTC_DATE:
    case PT_TO_CHAR:
    case PT_TO_DATE:
    case PT_TO_TIME:
    case PT_TO_TIMESTAMP:
    case PT_TO_DATETIME:
    case PT_TO_NUMBER:
    case PT_CURRENT_VALUE:
    case PT_CURRENT_VALUE_BY_OID:
    case PT_NEXT_VALUE:
    case PT_CAST:
    case PT_EXTRACT:
    case PT_INST_NUM:
    case PT_ROWNUM:
    case PT_ORDERBY_NUM:
    case PT_CONNECT_BY_ISCYCLE:
    case PT_CONNECT_BY_ISLEAF:
    case PT_LEVEL:
    case PT_CONNECT_BY_ROOT:
    case PT_SYS_CONNECT_BY_PATH:
    case PT_QPRIOR:
    case PT_CURRENT_USER:
    case PT_LOCAL_TRANSACTION_ID:
    case PT_CHR:
    case PT_ROUND:
    case PT_TRUNC:
    case PT_INSTR:
    case PT_TIME_FORMAT:
    case PT_TIMESTAMP:
    case PT_TIMEF:
    case PT_YEARF:
    case PT_MONTHF:
    case PT_DAYF:
    case PT_DAYOFMONTH:
    case PT_HOURF:
    case PT_MINUTEF:
    case PT_SECONDF:
    case PT_QUARTERF:
    case PT_WEEKDAY:
    case PT_DAYOFWEEK:
    case PT_DAYOFYEAR:
    case PT_TODAYS:
    case PT_FROMDAYS:
    case PT_TIMETOSEC:
    case PT_SECTOTIME:
    case PT_WEEKF:
    case PT_MAKETIME:
    case PT_MAKEDATE:
    case PT_ADDTIME:
    case PT_SCHEMA:
    case PT_DATABASE:
    case PT_VERSION:
    case PT_UNIX_TIMESTAMP:
    case PT_FROM_UNIXTIME:
    case PT_IS:
    case PT_IS_NOT:
    case PT_CONCAT:
    case PT_CONCAT_WS:
    case PT_FIELD:
    case PT_LEFT:
    case PT_RIGHT:
    case PT_LOCATE:
    case PT_MID:
    case PT_REVERSE:
    case PT_DISK_SIZE:
    case PT_ADDDATE:
    case PT_DATE_ADD:
    case PT_SUBDATE:
    case PT_DATE_SUB:
    case PT_FORMAT:
    case PT_ATAN2:
    case PT_DATE_FORMAT:
    case PT_USER:
    case PT_STR_TO_DATE:
    case PT_LIST_DBS:
    case PT_SYS_GUID:
    case PT_UUID:
    case PT_IF:
    case PT_POWER:
    case PT_BIT_TO_BFILE:
    case PT_BFILE_FROM_FILE:
    case PT_BFILE_LENGTH:
    case PT_BFILE_TO_BIT:
    case PT_CHAR_TO_BFILE:
    case PT_CHAR_TO_CFILE:
    case PT_CFILE_FROM_FILE:
    case PT_CFILE_LENGTH:
    case PT_CFILE_TO_CHAR:
    case PT_BIT_TO_BLOB:
    case PT_BLOB_FROM_FILE:
    case PT_BLOB_LENGTH:
    case PT_BLOB_TO_BIT:
    case PT_CHAR_TO_BLOB:
    case PT_CHAR_TO_CLOB:
    case PT_CLOB_FROM_FILE:
    case PT_CLOB_LENGTH:
    case PT_CLOB_TO_CHAR:
    case PT_BFILE_TO_BLOB:
    case PT_BLOB_TO_BFILE:
    case PT_CFILE_TO_CLOB:
    case PT_CLOB_TO_CFILE:
    case PT_TYPEOF:
    case PT_INDEX_CARDINALITY:
    case PT_ESTIMATED_TABLE_ROWS:
    case PT_ESTIMATED_AVG_ROW_LENGTH:
    case PT_ESTIMATED_DATA_LENGTH:
    case PT_ESTIMATED_DATA_FREE:
    case PT_CLASS_LAST_ANALYZED_BY_OID:
    case PT_CLASS_STATS_STRATEGY_BY_OID:
    case PT_INCR:
    case PT_DECR:
    case PT_RAND:
    case PT_RANDOM:
    case PT_DRAND:
    case PT_DRANDOM:
    case PT_PI:
    case PT_ROW_COUNT:
    case PT_LAST_INSERT_ID:
    case PT_ABS:
    case PT_BETWEEN_EQ_NA:
    case PT_BETWEEN_GE_INF:
    case PT_BETWEEN_GT_INF:
    case PT_BETWEEN_INF_LE:
    case PT_BETWEEN_INF_LT:
    case PT_LT_INF:
    case PT_GT_INF:
    case PT_CASE:
    case PT_DECODE:
    case PT_LIKE_ESCAPE:
    case PT_RLIKE:
    case PT_NOT_RLIKE:
    case PT_RLIKE_BINARY:
    case PT_NOT_RLIKE_BINARY:
    case PT_EVALUATE_VARIABLE:
    case PT_DEFINE_VARIABLE:
    case PT_EXEC_STATS:
    case PT_CONV:
    case PT_IFNULL:
    case PT_NVL:
    case PT_NVL2:
    case PT_COALESCE:
    case PT_TO_ENUMERATION_VALUE:
    case PT_CHARSET:
    case PT_COERCIBILITY:
    case PT_COLLATION:
    case PT_WIDTH_BUCKET:
    case PT_TRACE_STATS:
    case PT_SHA_ONE:
    case PT_SHA_TWO:
    case PT_AES_ENCRYPT:
    case PT_AES_DECRYPT:
    case PT_INDEX_PREFIX:
    case PT_SLEEP:
    case PT_DBTIMEZONE:
    case PT_SESSIONTIMEZONE:
    case PT_TZ_OFFSET:
    case PT_NEW_TIME:
    case PT_FROM_TZ:
    case PT_TO_DATETIME_TZ:
    case PT_TO_TIMESTAMP_TZ:
    case PT_UTC_TIMESTAMP:
    case PT_CRC32:
    case PT_SCHEMA_DEF:
    case PT_CONV_TZ:
    case PT_COLLECTION_TO_STRING:
      return false;

    default:
      return true;
    }
}

/*
 * pt_propagate_types () - propagate datatypes upward to this expr node
 *   return: expr's new data_type if all OK, NULL otherwise
 *   parser(in): the parser context
 *   expr(in/out): expr node needing the data_type decoration
 *   otype1(in): data_type of expr's 1st operand
 *   otype2(in): data_type of expr's 2nd operand
 */

static PT_NODE *
pt_propagate_types (PARSER_CONTEXT * parser, PT_NODE * expr, PT_NODE * otype1, PT_NODE * otype2)
{
  PT_NODE *o1, *o2;

  assert (parser != NULL);

  if (!expr || !otype1 || !otype2)
    {
      return NULL;
    }

  o1 = parser_copy_tree_list (parser, otype1);
  o2 = parser_copy_tree_list (parser, otype2);

  /* append one to the other */
  if (expr->data_type)
    {
      parser_free_tree (parser, expr->data_type);
    }

  expr->data_type = parser_append_node (o2, o1);

  return expr->data_type;
}

/*
 * pt_union_sets () - compute result = set1 + set2
 *   return: 1 if all OK, 0 otherwise
 *   parser(in): the parser context
 *   domain(in): tp_domain of result
 *   set1(in): a set/multiset db_value
 *   set2(in): a set/multiset db_value
 *   result(out): an empty db_value container
 *   o2(in): a PT_NODE containing the source line & column number of set2
 *           (used purely for generating error messages)
 */

static int
pt_union_sets (PARSER_CONTEXT * parser, TP_DOMAIN * domain, DB_VALUE * set1, DB_VALUE * set2, DB_VALUE * result,
	       PT_NODE * o2)
{
  DB_SET *set, *s1, *s2;
  int error;

  assert (parser != NULL && set1 != NULL && set2 != NULL && result != NULL);

  s1 = db_get_set (set1);
  s2 = db_get_set (set2);
  error = set_union (s1, s2, &set, domain);
  if (error < 0)
    {
      PT_ERRORc (parser, o2, db_error_string (3));
    }

  set_make_collection (result, set);

  return (!pt_has_error (parser));
}

/*
 * pt_difference_sets () - compute result = set1 - set2
 *   return: 1 if all OK, 0 otherwise
 *   parser(in): the parser context
 *   domain(in): tp_domain of result
 *   set1(in): a set/multiset db_value
 *   set2(in): a set/multiset db_value
 *   result(out): an empty db_value container
 *   o2(in): a PT_NODE containing the source line & column number of set1
 *           (used purely for generating error messages)
 */

static int
pt_difference_sets (PARSER_CONTEXT * parser, TP_DOMAIN * domain, DB_VALUE * set1, DB_VALUE * set2, DB_VALUE * result,
		    PT_NODE * o2)
{
  DB_SET *set, *s1, *s2;
  int error;

  assert (parser != NULL && set1 != NULL && set2 != NULL && result != NULL);

  s1 = db_get_set (set1);
  s2 = db_get_set (set2);
  error = set_difference (s1, s2, &set, domain);
  if (error < 0)
    {
      PT_ERRORc (parser, o2, db_error_string (3));
    }

  set_make_collection (result, set);

  return (!pt_has_error (parser));
}

/*
 * pt_product_sets () - compute result = set1 * set2
 *   return: 1 if all OK, 0 otherwise
 *   parser(in): the parser context
 *   domain(in): tp_domain of result
 *   set1(in): a set/multiset db_value
 *   set2(in): a set/multiset db_value
 *   result(out): an empty db_value container
 *   o2(in): a PT_NODE containing the source line & column number of set1
 *           (used purely for generating error messages)
 */
static int
pt_product_sets (PARSER_CONTEXT * parser, TP_DOMAIN * domain, DB_VALUE * set1, DB_VALUE * set2, DB_VALUE * result,
		 PT_NODE * o2)
{
  DB_SET *set, *s1, *s2;
  int error;

  assert (parser != NULL && set1 != NULL && set2 != NULL && result != NULL);

  s1 = db_get_set (set1);
  s2 = db_get_set (set2);
  error = set_intersection (s1, s2, &set, domain);
  if (error < 0)
    {
      PT_ERRORc (parser, o2, db_error_string (3));
    }

  set_make_collection (result, set);

  return (!pt_has_error (parser));
}

/*
 * pt_where_type () - Test for constant folded where clause,
 * 		      and fold as necessary
 *   return:
 *   parser(in):
 *   where(in/out):
 *
 * Note :
 * Unfortunately, NULL is allowed in this test to provide
 * for constant folded clauses.
 *
 */

PT_NODE *
pt_where_type (PARSER_CONTEXT * parser, PT_NODE * where)
{
  PT_NODE *cnf_node, *dnf_node, *cnf_prev, *dnf_prev;
  bool cut_off;
  int line = 0, column = 0;
  short location;

  if (where)
    {
      line = where->line_number;
      column = where->column_number;
    }

  /* traverse CNF list and keep track the pointer to previous node */
  cnf_prev = NULL;
  while ((cnf_node = ((cnf_prev) ? cnf_prev->next : where)))
    {
      /* save location */
      location = 0;
      switch (cnf_node->node_type)
	{
	case PT_EXPR:
	  location = cnf_node->info.expr.location;
	  break;

	case PT_VALUE:
	  location = cnf_node->info.value.location;
	  break;

	case PT_HOST_VAR:
	  /* TRUE/FALSE can be bound */
	  break;

	default:
	  /* stupid where cond. treat it as false condition example: SELECT * FROM foo WHERE id; */
	  goto always_false;
	}

      if ((cnf_node->type_enum == PT_TYPE_NA || cnf_node->type_enum == PT_TYPE_NULL) && cnf_node->or_next == NULL)
	{
	  /* on_cond does not confused with where conjunct is a NULL, treat it as false condition; the head of an
	   * or_next chain is one disjunct only, see the DNF loop below */
	  goto always_false;
	}

      if (cnf_node->type_enum != PT_TYPE_MAYBE && cnf_node->type_enum != PT_TYPE_LOGICAL
	  && !(cnf_node->type_enum == PT_TYPE_NA || cnf_node->type_enum == PT_TYPE_NULL))
	{
	  /* If the conjunct is not a NULL or a logical type, then there's a problem. But don't say anything if
	   * somebody else has already complained */
	  if (!pt_has_error (parser))
	    {
	      PT_ERRORm (parser, where, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_WANT_LOGICAL_WHERE);
	    }
	  break;
	}

      cut_off = false;

      if (cnf_node->or_next == NULL)
	{
	  if (cnf_node->node_type == PT_VALUE && cnf_node->type_enum == PT_TYPE_LOGICAL
	      && cnf_node->info.value.data_value.i == 1)
	    {
	      cut_off = true;
	    }
	  else
	    {
	      /* do not fold node which already have been folded */
	      if (cnf_node->node_type == PT_VALUE && cnf_node->type_enum == PT_TYPE_LOGICAL
		  && cnf_node->info.value.data_value.i == 0)
		{
		  if (cnf_node == where && cnf_node->next == NULL)
		    {
		      return where;
		    }
		  goto always_false;
		}
	    }
	}
      else
	{
	  /* traverse DNF list and keep track of the pointer to previous node */
	  dnf_prev = NULL;
	  while ((dnf_node = ((dnf_prev) ? dnf_prev->or_next : cnf_node)))
	    {
	      if (dnf_node->node_type == PT_VALUE && dnf_node->type_enum == PT_TYPE_LOGICAL
		  && dnf_node->info.value.data_value.i == 1)
		{
		  cut_off = true;
		  break;
		}

	      if ((dnf_node->node_type == PT_VALUE && dnf_node->type_enum == PT_TYPE_LOGICAL
		   && dnf_node->info.value.data_value.i == 0)
		  || dnf_node->type_enum == PT_TYPE_NA || dnf_node->type_enum == PT_TYPE_NULL)
		{
		  /* cut it off from DNF list: a FALSE or NULL disjunct, as a NULL (UNKNOWN) rejects the row as FALSE does
		   * in a condition (since CBRD-28029 a NULL OR x is folded only in a term pt_cnf () made, and CNF can leave
		   * the NULL as the head of the chain) */
		  if (dnf_prev)
		    {
		      dnf_prev->or_next = dnf_node->or_next;
		    }
		  else
		    {
		      if (cnf_prev)
			{
			  if (dnf_node->or_next)
			    {
			      cnf_prev->next = dnf_node->or_next;
			      dnf_node->or_next->next = dnf_node->next;
			    }
			  else
			    {
			      goto always_false;
			    }

			  cnf_node = cnf_prev->next;
			}
		      else
			{
			  if (dnf_node->or_next)
			    {
			      where = dnf_node->or_next;
			      dnf_node->or_next->next = dnf_node->next;
			    }
			  else
			    {
			      goto always_false;
			    }

			  cnf_node = where;
			}	/* else (cnf_prev) */
		    }		/* else (dnf_prev) */
		  dnf_node->next = NULL;
		  dnf_node->or_next = NULL;
		  parser_free_tree (parser, dnf_node);
		  if (where == NULL)
		    {
		      goto always_false;
		    }
		  continue;
		}

	      dnf_prev = (dnf_prev) ? dnf_prev->or_next : dnf_node;
	    }			/* while (dnf_node) */
	}			/* else (cnf_node->or_next == NULL) */

      if (cut_off)
	{
	  /* cut if off from CNF list */
	  if (cnf_prev)
	    {
	      cnf_prev->next = cnf_node->next;
	    }
	  else
	    {
	      where = cnf_node->next;
	    }
	  cnf_node->next = NULL;
	  parser_free_tree (parser, cnf_node);
	}
      else
	{
	  cnf_prev = (cnf_prev) ? cnf_prev->next : cnf_node;
	}
    }				/* while (cnf_node) */

  return where;

always_false:

  /* If any conjunct is false, the entire WHERE clause is false. Jack the return value to be a single false node (being
   * sure to unlink the node from the "next" chain if we reuse the incoming node). */
  parser_free_tree (parser, where);
  where = parser_new_node (parser, PT_VALUE);
  if (where == NULL)
    {
      PT_INTERNAL_ERROR (parser, "allocate new node");
      return NULL;
    }

  where->line_number = line;
  where->column_number = column;
  where->type_enum = PT_TYPE_LOGICAL;
  where->info.value.data_value.i = 0;
  where->info.value.location = location;
  (void) pt_value_to_db (parser, where);

  return where;
}

/*
 * pt_where_type_keep_true () - The same as pt_where_type but if the expression
 *   is true it is folded to a true value rather than a NULL.
 */
PT_NODE *
pt_where_type_keep_true (PARSER_CONTEXT * parser, PT_NODE * where)
{
  PT_NODE *save_where = where;

  where = pt_where_type (parser, where);
  if (where == NULL && save_where != NULL)
    {
      /* TODO: The line/column number is lost. */
      where = parser_new_node (parser, PT_VALUE);
      if (where == NULL)
	{
	  PT_INTERNAL_ERROR (parser, "allocate new node");
	  return NULL;
	}
      where->type_enum = PT_TYPE_LOGICAL;
      where->info.value.data_value.i = 1;
      (void) pt_value_to_db (parser, where);
    }
  return where;
}

/*
 * pt_false_where () - Test for constant folded where in select
 * 	that evaluated false. also check that it is not an aggregate select
 *   return:
 *   parser(in):
 *   node(in):
 */

bool
pt_false_where (PARSER_CONTEXT * parser, PT_NODE * node)
{
  PT_NODE *from, *where;

  where = NULL;

  switch (node->node_type)
    {
    case PT_VALUE:
      where = node;
      break;

    case PT_SELECT:

      /* the ORDER BY ... FOR filter takes the rows out after the aggregation */
      if (node->info.query.orderby_for)
	{
	  where = node->info.query.orderby_for;
	  if (pt_false_search_condition (parser, where) == true)
	    {
	      return true;
	    }
	}

      /* an aggregate with no GROUP BY gives one row even over no row: a false START WITH or hierarchical WHERE,
       * which take the rows out before the aggregation, does not empty it (CBRD-28029) */
      if (pt_is_single_tuple (parser, node))
	{
	  return false;
	}

      /* If the "connect by" condition is false the query still has to return all the "start with" tuples. Therefore we
       * do not check that "connect by" is false. */
      if (node->info.query.q.select.start_with)
	{
	  where = node->info.query.q.select.start_with;
	  if (pt_false_search_condition (parser, where) == true)
	    {
	      return true;
	    }
	}
      if (node->info.query.q.select.after_cb_filter)
	{
	  where = node->info.query.q.select.after_cb_filter;
	  if (pt_false_search_condition (parser, where) == true)
	    {
	      return true;
	    }
	}

      if (node->info.query.q.select.group_by)
	{
	  where = node->info.query.q.select.having;
	  if (pt_false_search_condition (parser, where) == true)
	    {
	      return true;
	    }
	}

      for (from = node->info.query.q.select.from; from; from = from->next)
	{
	  /* exclude outer join spec from folding, and the inner of an ANTI JOIN: no inner row keeps every outer row */
	  if (from->info.spec.join_type == PT_JOIN_LEFT_OUTER || from->info.spec.join_type == PT_JOIN_RIGHT_OUTER
	      || from->info.spec.join_type == PT_JOIN_ANTI
	      || (from->next
		  && ((from->next->info.spec.join_type == PT_JOIN_LEFT_OUTER)
		      || (from->next->info.spec.join_type == PT_JOIN_RIGHT_OUTER))))
	    {
	      continue;
	    }
	  else if (from->info.spec.derived_table_type == PT_IS_SUBQUERY
		   || from->info.spec.derived_table_type == PT_IS_SET_EXPR)
	    {
	      PT_NODE *derived_table;

	      derived_table = from->info.spec.derived_table;
	      if (PT_IS_FALSE_WHERE_VALUE (derived_table))
		{
		  return true;
		}
	    }
	  else if (PT_SPEC_IS_CTE (from))
	    {
	      PT_NODE *cte = from->info.spec.cte_pointer;
	      PT_NODE *cte_non_recursive;

	      CAST_POINTER_TO_NODE (cte);

	      if (cte)
		{
		  cte_non_recursive = cte->info.cte.non_recursive_part;

		  if (PT_IS_FALSE_WHERE_VALUE (cte_non_recursive))
		    {
		      return true;
		    }
		}
	    }
	}

      where = node->info.query.q.select.where;
      break;

    case PT_UPDATE:
      where = node->info.update.search_cond;
      break;

    case PT_DELETE:
      where = node->info.delete_.search_cond;
      break;

    case PT_MERGE:
      where = node->info.merge.search_cond;
      break;

    default:
      break;
    }

  return pt_false_search_condition (parser, where);
}


/*
 * pt_false_search_condition () - Test for constant-folded search condition
 * 				  that evaluated false
 *   return: 1 if any of the conjuncts are effectively false, 0 otherwise
 *   parser(in):
 *   node(in):
 */

bool
pt_false_search_condition (PARSER_CONTEXT * parser, const PT_NODE * node)
{
  while (node)
    {
      if (node->or_next == NULL
	  && (node->type_enum == PT_TYPE_NA || node->type_enum == PT_TYPE_NULL
	      || (node->node_type == PT_VALUE && node->type_enum == PT_TYPE_LOGICAL
		  && node->info.value.data_value.i == 0)))
	{
	  return true;
	}

      node = node->next;
    }

  return false;
}

/*
 * pt_true_search_condition () - Test for constant-folded search condition
 * 				  that evaluated true
 *   return: true if there is no search condition or all of the conjuncts are
 *           effectively true, false otherwise
 *   parser(in):
 *   node(in):
 *
 * Note: A search condition folded to TRUE is a no-op, but it is not removed
 *       from the CNF list. pt_where_type () removes such a conjunct while it
 *       runs in the type checking walk of pt_semantic_type (), which is done
 *       before the constant folding walk. So an expression of constants like
 *       '1=1' is still an expression when it is checked and it becomes a
 *       folded TRUE value only afterwards.
 *       Use this function instead of a plain 'where == NULL' test to keep a
 *       no-op predicate from being treated as a real one.
 */
bool
pt_true_search_condition (PARSER_CONTEXT * parser, const PT_NODE * node)
{
  while (node)
    {
      if (node->or_next != NULL || node->node_type != PT_VALUE || node->type_enum != PT_TYPE_LOGICAL
	  || node->info.value.data_value.i != 1)
	{
	  return false;
	}

      node = node->next;
    }

  return true;
}

/*
 * pt_to_false_subquery () -
 *   return:
 *   parser(in):
 *   node(in/out):
 */
static PT_NODE *
pt_to_false_subquery (PARSER_CONTEXT * parser, PT_NODE * node)
{
  PT_NODE *next;
  int line, column;
  const char *alias_print;
  PT_SELECT_INFO *subq;
  PT_NODE *col, *set, *spec, *old_list, *old_col;
  PT_NODE *false_query;

  if (node->info.query.flag.has_outer_spec == 1 || node->info.query.flag.is_sort_spec
      || node->info.query.flag.is_insert_select)
    {
      /* rewrite as empty subquery for example, SELECT a, b FROM x LEFT OUTER JOIN y WHERE 0 <> 0 => SELECT null, null
       * FROM table({}) as av6749(av_1) WHERE 0 <> 0 */

      if (node->node_type != PT_SELECT)
	{
	  return NULL;
	}

      subq = &(node->info.query.q.select);

      /* rewrite SELECT list, hidden columns too: a derived table takes them into its columns
       * (pt_get_attr_list_of_derived_table ()), and an ORDER BY kept below refers to them by position */
      old_list = subq->list;
      subq->list = NULL;

      for (old_col = old_list; old_col != NULL; old_col = old_col->next)
	{
	  col = parser_new_node (parser, PT_VALUE);
	  if (col)
	    {
	      col->type_enum = PT_TYPE_NULL;
	      col->flag.is_hidden_column = old_col->flag.is_hidden_column;
	      subq->list = parser_append_node (subq->list, col);
	    }
	  else
	    {
	      parser_free_tree (parser, old_list);
	      PT_ERRORm (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_OUT_OF_MEMORY);
	      return NULL;
	    }
	}

      parser_free_tree (parser, old_list);

      /* rewrite FROM list */
      set = parser_new_node (parser, PT_VALUE);
      spec = parser_new_node (parser, PT_SPEC);
      if (set && spec)
	{
	  parser_free_tree (parser, subq->from);
	  subq->from = NULL;

	  set->type_enum = PT_TYPE_SEQUENCE;

	  spec->info.spec.id = (UINTPTR) spec;
	  spec->info.spec.derived_table = set;
	  spec->info.spec.derived_table_type = PT_IS_SET_EXPR;

	  /* set line number to dummy class, dummy attr */
	  spec->info.spec.range_var = pt_name (parser, "av6749");
	  spec->info.spec.as_attr_list = pt_name (parser, "av_1");

	  if (spec->info.spec.as_attr_list)
	    {
	      PT_NAME_INFO_SET_FLAG (spec->info.spec.as_attr_list, PT_NAME_GENERATED_DERIVED_SPEC);
	    }
	  subq->from = spec;
	}
      else
	{
	  PT_ERRORm (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_OUT_OF_MEMORY);
	  return NULL;
	}

      /* rewrite WHERE as false unless it is: the query may be false by another clause (HAVING, a folded derived
       * table or CTE in its FROM), and the WHERE it had then refers to the FROM list removed above */
      if (!pt_false_search_condition (parser, subq->where))
	{
	  parser_free_tree (parser, subq->where);
	  subq->where = parser_new_node (parser, PT_VALUE);
	  if (subq->where == NULL)
	    {
	      PT_ERRORm (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_OUT_OF_MEMORY);
	      return NULL;
	    }
	  subq->where->type_enum = PT_TYPE_LOGICAL;
	  subq->where->info.value.data_value.i = 0;
	  (void) pt_value_to_db (parser, subq->where);
	}

      /* clear unnecessary node info */
      if (node->info.query.order_by && !node->info.query.q.select.connect_by)
	{
	  parser_free_tree (parser, node->info.query.order_by);
	  node->info.query.order_by = NULL;
	}

      if (node->info.query.orderby_for)
	{
	  parser_free_tree (parser, node->info.query.orderby_for);
	  node->info.query.orderby_for = NULL;
	}

      node->info.query.correlation_level = 0;
      node->info.query.all_distinct = PT_ALL;

      /* clear unnecessary subq info */
      if (subq->group_by)
	{
	  parser_free_tree (parser, subq->group_by);
	  subq->group_by = NULL;
	}

      if (subq->connect_by)
	{
	  parser_free_tree (parser, subq->connect_by);
	  subq->connect_by = NULL;
	}

      if (subq->start_with)
	{
	  parser_free_tree (parser, subq->start_with);
	  subq->start_with = NULL;
	}

      if (subq->after_cb_filter)
	{
	  parser_free_tree (parser, subq->after_cb_filter);
	  subq->after_cb_filter = NULL;
	}

      if (subq->having)
	{
	  parser_free_tree (parser, subq->having);
	  subq->having = NULL;
	}

      if (subq->using_index)
	{
	  parser_free_tree (parser, subq->using_index);
	  subq->using_index = NULL;
	}

      subq->hint = PT_HINT_NONE;

      /* neither an aggregate or analytic function nor GROUP BY is left. A query still taken as an aggregate one
       * (pt_has_aggregate ()) would return a row for its empty input, and one taken as an analytic one
       * (pt_has_analytic ()) finds no function to evaluate and fails */
      PT_SELECT_INFO_CLEAR_FLAG (node, PT_SELECT_INFO_HAS_AGG);
      PT_SELECT_INFO_CLEAR_FLAG (node, PT_SELECT_INFO_HAS_ANALYTIC);
    }
  else
    {
      int hidden = node->flag.is_hidden_column;

      /* rewrite as null value */
      next = node->next;
      line = node->line_number;
      column = node->column_number;
      alias_print = node->alias_print;

      node->next = NULL;
      false_query = node;

      /* the folded query is out of the tree, where no walk frees it: the parser owns it, and frees it (the values of
       * its nodes included) only when it is freed (pt_register_false_query ()) */
      node = parser_new_node (parser, PT_VALUE);
      if (node == NULL || pt_register_false_query (parser, false_query) == NULL)
	{
	  PT_ERRORm (parser, false_query, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_OUT_OF_MEMORY);
	  return NULL;
	}

      node->line_number = line;
      node->column_number = column;
      node->alias_print = alias_print;
      node->type_enum = PT_TYPE_NULL;
      node->info.value.location = 0;
      node->info.value.is_false_where = true;
      /* kept for printing: a view stores its query printed after this folding, and the grammar does not take a value
       * for a derived table or a CTE definition. The query keeps the types of its columns, which a NULL lacks */
      node->info.value.false_query = false_query;
      node->flag.is_hidden_column = hidden;
      node->next = next;	/* restore link */

      /* the value prints as null even if the column of a view spec takes another type (pt_check_create_view ()) */
      (void) pt_value_to_db (parser, node);
    }

  return node;
}

/*
 * pt_has_false_subquery_operand () - whether an operand of the expression is a subquery folded to a NULL value since
 *				       it returns no row (pt_to_false_subquery (), pt_fold_union ())
 *   return: true if so
 *   expr(in): expression
 */
static bool
pt_has_false_subquery_operand (PT_NODE * expr)
{
  PT_NODE *args[3];
  int i;

  if (expr == NULL || expr->node_type != PT_EXPR)
    {
      return false;
    }

  args[0] = expr->info.expr.arg1;
  args[1] = expr->info.expr.arg2;
  args[2] = expr->info.expr.arg3;
  for (i = 0; i < 3; i++)
    {
      if (args[i] != NULL && args[i]->node_type == PT_VALUE && args[i]->info.value.is_false_where)
	{
	  return true;
	}
    }

  return false;
}

/*
 * pt_eval_recursive_expr_type () - evaluates type for recursive expression nodes.
 *   return: evaluated node
 *   parser(in):
 *   recursive_expr(in): recursive expression node to evaluate.
 */
static PT_NODE *
pt_eval_recursive_expr_type (PARSER_CONTEXT * parser, PT_NODE * recursive_expr)
{
  PT_OP_TYPE op;

  if (recursive_expr == NULL)
    {
      return NULL;
    }

  if (PT_IS_RECURSIVE_EXPRESSION (recursive_expr))
    {
      op = recursive_expr->info.expr.op;
      if (PT_IS_LEFT_RECURSIVE_EXPRESSION (recursive_expr))
	{
	  if (recursive_expr->info.expr.arg1 != NULL && PT_IS_RECURSIVE_EXPRESSION (recursive_expr->info.expr.arg1)
	      && op == recursive_expr->info.expr.arg1->info.expr.op)
	    {
	      recursive_expr->info.expr.arg1 = pt_eval_recursive_expr_type (parser, recursive_expr->info.expr.arg1);
	    }
	}
      else
	{
	  if (recursive_expr->info.expr.arg2 != NULL && PT_IS_RECURSIVE_EXPRESSION (recursive_expr->info.expr.arg2)
	      && op == recursive_expr->info.expr.arg2->info.expr.op)
	    {
	      recursive_expr->info.expr.arg2 = pt_eval_recursive_expr_type (parser, recursive_expr->info.expr.arg2);
	    }
	}
    }

  return pt_eval_expr_type (parser, recursive_expr);
}

/*
 * pt_mark_filter_spine () - mark the AND and OR nodes reached from a term of a search condition through AND and OR
 *   return:
 *   node(in/out): a term, or an operand of an AND or an OR of it
 *
 * Note: a search condition keeps a row only when it is TRUE, and AND and OR are monotone, so an operand on this spine
 *	 that is UNKNOWN can be taken as FALSE; pt_eval_type () folds a NULL operand of such an AND or OR.  The spine
 *	 stops at any other node: under IS, NOT, XOR, CAST, CASE or a function the truth value is a value again.
 */
static void
pt_mark_filter_spine (PT_NODE * node)
{
  while (node != NULL && node->node_type == PT_EXPR && (node->info.expr.op == PT_AND || node->info.expr.op == PT_OR))
    {
      PT_EXPR_INFO_SET_FLAG (node, PT_EXPR_INFO_FILTER_TERM);
      pt_mark_filter_spine (node->info.expr.arg1);
      node = node->info.expr.arg2;
    }
}

/*
 * pt_mark_filter_terms () - mark the AND/OR spine of each term of a search condition
 *   return:
 *   cond(in/out): a search condition, a tree or a CNF list with or_next chains
 */
static void
pt_mark_filter_terms (PT_NODE * cond)
{
  PT_NODE *term, *disj;

  for (term = cond; term != NULL; term = term->next)
    {
      for (disj = term; disj != NULL; disj = disj->or_next)
	{
	  pt_mark_filter_spine (disj);
	}
    }
}

/*
 * pt_rewrite_select_limit () - rewrite LIMIT of a SELECT as a numbering expression and add it to the corresponding
 *				predicate
 *   return: void
 *   parser(in):
 *   node(in/out): SELECT
 */
void
pt_rewrite_select_limit (PARSER_CONTEXT * parser, PT_NODE * node)
{
  PT_NODE *limit, *t_node;
  PT_NODE **expr_pred;

  if (node->info.query.limit == NULL || !node->info.query.flag.rewrite_limit)
    {
      return;
    }

  if (node->info.query.order_by && !node->info.query.flag.order_siblings)	/* when order siblings by */
    {
      expr_pred = &node->info.query.orderby_for;
      limit = pt_limit_to_numbering_expr (parser, node->info.query.limit, PT_ORDERBY_NUM, false);
    }
  else if (node->info.query.q.select.group_by)
    {
      if (pt_has_analytic (parser, node))
	{
	  /* HAVING is applied before the analytic functions, so leave LIMIT until mq_translate_select () moves GROUP BY
	   * into a derived table and calls this function again */
	  return;
	}

      expr_pred = &node->info.query.q.select.having;
      limit = pt_limit_to_numbering_expr (parser, node->info.query.limit, PT_LAST_OPCODE, true);
    }
  else if (node->info.query.all_distinct == PT_DISTINCT)
    {
      /* When a distinct query has neither orderby nor groupby clause, limit must be orderby_num predicate. */
      expr_pred = &node->info.query.orderby_for;
      limit = pt_limit_to_numbering_expr (parser, node->info.query.limit, PT_ORDERBY_NUM, false);
    }
  else
    {
      expr_pred = &node->info.query.q.select.where;
      limit = pt_limit_to_numbering_expr (parser, node->info.query.limit, PT_INST_NUM, false);
    }

  if (limit != NULL)
    {
      t_node = *expr_pred;
      while (t_node != NULL && t_node->next != NULL)
	{
	  t_node = t_node->next;
	}
      if (t_node == NULL)
	{
	  t_node = *expr_pred = limit;
	}
      else
	{
	  t_node->info.expr.paren_type = 1;
	  t_node->next = limit;
	}

      node->info.query.flag.rewrite_limit = 0;
    }
  else
    {
      PT_ERRORm (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_OUT_OF_MEMORY);
    }
}

/*
 * pt_eval_type_pre () -
 *   return:
 *   parser(in):
 *   node(in):
 *   arg(in):
 *   continue_walk(in):
 */
static PT_NODE *
pt_eval_type_pre (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  PT_NODE *arg1, *arg2;
  PT_NODE *derived_table;
  SEMANTIC_CHK_INFO *sc_info = (SEMANTIC_CHK_INFO *) arg;

  /* To ensure that after exit of recursive expression node the evaluation of type will continue in normal mode */
  *continue_walk = PT_CONTINUE_WALK;

  if (node->flag.is_restored_default)
    {
      /* a grafted DEFAULT keeps the types it was restored with, whatever the session of this statement */
      *continue_walk = PT_LIST_WALK;
      return node;
    }

  if (sc_info->donot_fold == true)
    {				/* skip folding */
      return node;
    }

  /* the search conditions, where pt_eval_type () folds a NULL operand of an AND or OR as a filter does */
  switch (node->node_type)
    {
    case PT_SELECT:
      pt_mark_filter_terms (node->info.query.q.select.where);
      pt_mark_filter_terms (node->info.query.q.select.having);
      pt_mark_filter_terms (node->info.query.q.select.start_with);
      pt_mark_filter_terms (node->info.query.q.select.connect_by);
      pt_mark_filter_terms (node->info.query.q.select.after_cb_filter);
      break;

    case PT_SPEC:
      pt_mark_filter_terms (node->info.spec.on_cond);
      break;

    case PT_UPDATE:
      pt_mark_filter_terms (node->info.update.search_cond);
      break;

    case PT_DELETE:
      pt_mark_filter_terms (node->info.delete_.search_cond);
      break;

    case PT_MERGE:
      pt_mark_filter_terms (node->info.merge.search_cond);
      pt_mark_filter_terms (node->info.merge.update.search_cond);
      pt_mark_filter_terms (node->info.merge.update.del_search_cond);
      pt_mark_filter_terms (node->info.merge.insert.search_cond);
      break;

    case PT_CREATE_INDEX:
      pt_mark_filter_terms (node->info.index.where);
      break;

    default:
      break;
    }

  /* cast before the switch below types the LIMIT values and copies them into the numbering predicates. A PL/CSQL
   * static SQL keeps the clause as written and casts the copies (pt_limit_to_numbering_expr) */
  if (!parser->flag.is_parsing_static_sql)
    {
      switch (node->node_type)
	{
	case PT_SELECT:
	case PT_UNION:
	case PT_DIFFERENCE:
	case PT_INTERSECTION:
	  pt_cast_limit_string_operands (parser, node->info.query.limit);
	  break;
	case PT_UPDATE:
	  pt_cast_limit_string_operands (parser, node->info.update.limit);
	  break;
	case PT_DELETE:
	  pt_cast_limit_string_operands (parser, node->info.delete_.limit);
	  break;
	default:
	  break;
	}
    }

  switch (node->node_type)
    {
    case PT_SPEC:
      derived_table = node->info.spec.derived_table;
      if (pt_is_query (derived_table))
	{
	  /* exclude outer join spec from folding */
	  if (node->info.spec.join_type == PT_JOIN_LEFT_OUTER || node->info.spec.join_type == PT_JOIN_RIGHT_OUTER
	      || (node->next && (node->next->info.spec.join_type == PT_JOIN_LEFT_OUTER
				 || (node->next->info.spec.join_type == PT_JOIN_RIGHT_OUTER))))
	    {
	      derived_table->info.query.flag.has_outer_spec = 1;
	    }
	  else
	    {
	      derived_table->info.query.flag.has_outer_spec = 0;
	    }
	}
      break;

    case PT_SORT_SPEC:
      /* if sort spec expression is query, mark it as such */
      if (node->info.sort_spec.expr && PT_IS_QUERY (node->info.sort_spec.expr))
	{
	  node->info.sort_spec.expr->info.query.flag.is_sort_spec = 1;
	}
      break;

    case PT_UNION:
    case PT_DIFFERENCE:
    case PT_INTERSECTION:
      /* propagate to children. An operand that returns no row is folded by the set operation, which still reads the
       * domains of its columns then (pt_fold_union ()), not into a value by itself (pt_eval_type ()) */
      arg1 = node->info.query.q.union_.arg1;
      arg2 = node->info.query.q.union_.arg2;
      if (arg1 != NULL)
	{
	  arg1->info.query.flag.has_outer_spec = node->info.query.flag.has_outer_spec;
	  if (PT_IS_QUERY_NODE_TYPE (arg1->node_type))
	    {
	      arg1->info.query.flag.stays_query = 1;
	    }
	}
      if (arg2 != NULL)
	{
	  arg2->info.query.flag.has_outer_spec = node->info.query.flag.has_outer_spec;
	  if (PT_IS_QUERY_NODE_TYPE (arg2->node_type))
	    {
	      arg2->info.query.flag.stays_query = 1;
	    }
	}

      /* rewrite limit clause as numbering expression and add it to the corresponding predicate */
      if (node->info.query.limit && node->info.query.flag.rewrite_limit)
	{
	  PT_NODE *limit, *t_node;
	  PT_NODE **expr_pred;

	  /* If both ORDER BY clause and LIMIT clause are specified, we will rewrite LIMIT to ORDERBY_NUM(). For
	   * example, (SELECT ...) UNION (SELECT ...) ORDER BY a LIMIT 10 will be rewritten to: (SELECT ...) UNION
	   * (SELECT ...) ORDER BY a FOR ORDERBY_NUM() <= 10 If LIMIT clause is only specified, we will rewrite the
	   * query at query optimization step. See qo_rewrite_queries() function for more information. */
	  if (node->info.query.order_by != NULL)
	    {
	      expr_pred = &node->info.query.orderby_for;
	      limit = pt_limit_to_numbering_expr (parser, node->info.query.limit, PT_ORDERBY_NUM, false);
	      if (limit != NULL)
		{
		  t_node = *expr_pred;
		  while (t_node != NULL && t_node->next != NULL)
		    {
		      t_node = t_node->next;
		    }
		  if (t_node == NULL)
		    {
		      t_node = *expr_pred = limit;
		    }
		  else
		    {
		      t_node->info.expr.paren_type = 1;
		      t_node->next = limit;
		    }

		  node->info.query.flag.rewrite_limit = 0;
		}
	      else
		{
		  PT_ERRORm (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_OUT_OF_MEMORY);
		}
	    }
	}
      break;

    case PT_SELECT:
      pt_rewrite_select_limit (parser, node);
      break;

    case PT_INSERT:
      /* mark inserted sub-query as belonging to insert statement */
      if (node->info.insert.value_clauses->info.node_list.list_type == PT_IS_SUBQUERY)
	{
	  node->info.insert.value_clauses->info.node_list.list->info.query.flag.is_insert_select = 1;
	}
      break;

    case PT_DELETE:
      /* rewrite limit clause as numbering expression and add it to search condition */
      if (node->info.delete_.limit && node->info.delete_.rewrite_limit)
	{
	  PT_NODE *t_node = node->info.delete_.search_cond;
	  PT_NODE *limit = pt_limit_to_numbering_expr (parser, node->info.delete_.limit, PT_INST_NUM, false);

	  if (limit != NULL)
	    {
	      while (t_node != NULL && t_node->next != NULL)
		{
		  t_node = t_node->next;
		}
	      if (t_node == NULL)
		{
		  node->info.delete_.search_cond = limit;
		}
	      else
		{
		  t_node->info.expr.paren_type = 1;
		  t_node->next = limit;
		}

	      node->info.delete_.rewrite_limit = 0;
	    }
	  else
	    {
	      PT_ERRORm (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_OUT_OF_MEMORY);
	    }
	}
      break;

    case PT_UPDATE:
      /* rewrite limit clause as numbering expression and add it to search condition */
      if (node->info.update.limit && node->info.update.rewrite_limit)
	{
	  PT_NODE **expr_pred = NULL;
	  PT_NODE *t_node = NULL, *limit = NULL;

	  if (node->info.update.order_by)
	    {
	      expr_pred = &node->info.update.orderby_for;
	      limit = pt_limit_to_numbering_expr (parser, node->info.update.limit, PT_ORDERBY_NUM, false);
	    }
	  else
	    {
	      expr_pred = &node->info.update.search_cond;
	      limit = pt_limit_to_numbering_expr (parser, node->info.update.limit, PT_INST_NUM, false);
	    }

	  if (limit != NULL)
	    {
	      t_node = *expr_pred;
	      while (t_node != NULL && t_node->next != NULL)
		{
		  t_node = t_node->next;
		}
	      if (t_node == NULL)
		{
		  t_node = *expr_pred = limit;
		}
	      else
		{
		  t_node->info.expr.paren_type = 1;
		  t_node->next = limit;
		}

	      node->info.update.rewrite_limit = 0;
	    }
	  else
	    {
	      PT_ERRORm (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_OUT_OF_MEMORY);
	    }
	}
      break;

    case PT_EXPR:
      {
	PT_NODE *recurs_expr = node;
	PT_TYPE_ENUM common_type = PT_TYPE_NONE;
	bool has_enum = false;
	PT_NODE **recurs_arg = NULL, **norm_arg = NULL;
	PT_OP_TYPE op = recurs_expr->info.expr.op;

	/* Because the recursive expressions with more than two arguments are build as PT_GREATEST(PT_GREATEST(...,
	 * argn-1), argn) we need to compute the common type between all arguments in order to give a correct return
	 * type. Let's say we have the following call to PT_GREATEST: greatest(e1, e2, e3, 2) where e1, e2, e3 are
	 * ENUMs. The internal form is rewrited to greatest(greatest(greatest(e1, e2), e3), 2). For the inner call the
	 * common type will be STRING. For middle call the common type will be STRING and for the outer call the common
	 * type will be DOUBLE and both arguments will be casted to DOUBLE including the returned STRING of the middle
	 * (or even inner) call. If the string does not have a numeric format, the call will fail. The natural
	 * behaviour is a conversion of all enum arguments to the type of '2' (integer). So we compute the common type
	 * of all arguments and store it in the recursive_type member of the PT_EXPR_INFO structure and use it in
	 * pt_eval_type function (and other places) as common type. */
	if (!PT_IS_RECURSIVE_EXPRESSION (node) || node->info.expr.recursive_type != PT_TYPE_NONE)
	  {
	    break;
	  }

	while (recurs_expr != NULL && PT_IS_RECURSIVE_EXPRESSION (recurs_expr) && op == recurs_expr->info.expr.op)
	  {
	    if (PT_IS_LEFT_RECURSIVE_EXPRESSION (recurs_expr))
	      {
		norm_arg = &recurs_expr->info.expr.arg2;
		recurs_arg = &recurs_expr->info.expr.arg1;
	      }
	    else
	      {
		norm_arg = &recurs_expr->info.expr.arg1;
		recurs_arg = &recurs_expr->info.expr.arg2;
	      }
	    /* In order to correctly compute the common type we need to know the type of each argument and therefore we
	     * compute it. */
	    if (pt_semantic_type_in_place (parser, norm_arg, (SEMANTIC_CHK_INFO *) arg) != NO_ERROR)
	      {
		return node;
	      }
	    if ((*norm_arg)->type_enum != PT_TYPE_ENUMERATION)
	      {
		if (common_type == PT_TYPE_NONE)
		  {
		    common_type = (*norm_arg)->type_enum;
		  }
		else
		  {
		    common_type = pt_common_type (common_type, (*norm_arg)->type_enum);
		  }
	      }
	    else
	      {
		has_enum = true;
	      }
	    if (*recurs_arg == NULL || !PT_IS_RECURSIVE_EXPRESSION (*recurs_arg) || op != (*recurs_arg)->info.expr.op)
	      {
		if (pt_semantic_type_in_place (parser, recurs_arg, (SEMANTIC_CHK_INFO *) arg) != NO_ERROR)
		  {
		    return node;
		  }
		if ((*recurs_arg)->type_enum != PT_TYPE_ENUMERATION)
		  {
		    if (common_type == PT_TYPE_NONE)
		      {
			common_type = (*recurs_arg)->type_enum;
		      }
		    else
		      {
			common_type = pt_common_type (common_type, (*recurs_arg)->type_enum);
		      }
		  }
		else
		  {
		    has_enum = true;
		  }
	      }
	    if (recurs_expr->info.expr.arg3 != NULL)
	      {
		if (pt_semantic_type_in_place (parser, &recurs_expr->info.expr.arg3, (SEMANTIC_CHK_INFO *) arg) !=
		    NO_ERROR)
		  {
		    return node;
		  }
	      }
	    recurs_expr = *recurs_arg;
	  }

	if (has_enum)
	  {
	    if (common_type == PT_TYPE_NONE)
	      {
		/* Proceed to normal type evaluation: each function node evaluates only its own arguments */
		break;
	      }
	    common_type = pt_common_type (common_type, PT_TYPE_ENUMERATION);
	    if (common_type == PT_TYPE_MAYBE)
	      {
		/* an ENUM with an undetermined argument is resolved as a string, as with a string literal */
		common_type = PT_TYPE_VARCHAR;
	      }
	    recurs_expr = node;
	    while (PT_IS_RECURSIVE_EXPRESSION (recurs_expr) && op == recurs_expr->info.expr.op)
	      {
		recurs_expr->info.expr.recursive_type = common_type;

		if (PT_IS_LEFT_RECURSIVE_EXPRESSION (recurs_expr))
		  {
		    recurs_expr = recurs_expr->info.expr.arg1;
		  }
		else
		  {
		    recurs_expr = recurs_expr->info.expr.arg2;
		  }
	      }
	  }

	node = pt_eval_recursive_expr_type (parser, node);

	if (op == PT_DECODE || op == PT_CASE)
	  {
	    /* the rest of recursive expressions are checked by normal collation inference */
	    if (pt_check_recursive_expr_collation (parser, &node) != NO_ERROR)
	      {
		node = NULL;
	      }
	  }
	/* Because for recursive functions we evaluate type here, we don't need to evaluate it twice so we skip the
	 * normal path of type evaluation */
	*continue_walk = PT_LIST_WALK;
	return node;
      }
      break;

    default:
      break;
    }

  return node;
}

/*
 * pt_set_flag_do_not_fold_for_dblink - setting "do_not_fold" flag recursively
 *   return	: the expr node after setting the flag
 *
 *   parser(in)	: the parser context
 *   node(in)	: the node not to be folded
 *   arg(in)	:
 *   continue_walk(in):
 */
static PT_NODE *
pt_set_flag_do_not_fold_for_dblink (PARSER_CONTEXT * parser, PT_NODE * expr, void *arg, int *continue_walk)
{
  expr->flag.do_not_fold = 1;
  return expr;
}

static PT_NODE *
pt_set_expr_removable_flag (PARSER_CONTEXT * parser, PT_NODE * expr, void *arg, int *continue_walk)
{
  if (expr->node_type == PT_EXPR)
    {
      PT_EXPR_INFO_SET_FLAG (expr, PT_EXPR_INFO_REMOVABLE);
    }
  return expr;
}

static PT_NODE *
pt_fold_constants_pre (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  PT_NODE **spec_list = (PT_NODE **) arg;
  PT_NODE *arg1, *arg2;
  DB_VALUE where_val, compressed_pattern;
  int num_logical_chars = 0;
  int last_safe_logical_pos = 0;
  int num_match_many = 0;
  int num_match_one = 0;
  bool has_escape_char = false;
  const char *escape_str = NULL;

  if (node == NULL)
    {
      return node;
    }

  // check if constant folding for sub-tree should be suppressed
  switch (node->node_type)
    {
    case PT_SPEC:
      if (PT_SPEC_IS_ENTITY (node) && !pt_find_entity (parser, *spec_list, node->info.spec.id))
	{
	  *spec_list = parser_append_node (parser_copy_tree (parser, node), *spec_list);
	}
      break;
    case PT_FUNCTION:
      if (node->info.function.function_type == F_BENCHMARK)
	{
	  // we want to test full execution of sub-tree; don't fold it!
	  *continue_walk = PT_LIST_WALK;
	}
      break;
    case PT_EXPR:
      if (pt_is_dblink_related (node))
	{
	  parser_walk_tree (parser, node, pt_set_flag_do_not_fold_for_dblink, NULL, NULL, NULL);
	}

      if (node->info.expr.op == PT_LIKE && prm_get_bool_value (PRM_ID_HOSTVAR_PEEKING))
	{
	  arg1 = PT_EXPR_ARG1 (node);
	  if (!pt_check_not_null_constraint (parser, *spec_list, arg1))
	    {
	      return node;
	    }

	  arg2 = PT_EXPR_ARG2 (node);
	  if (PT_IS_EXPR_NODE_WITH_OPERATOR (node->info.expr.arg2, PT_LIKE_ESCAPE))
	    {
	      arg2 = PT_EXPR_ARG1 (node->info.expr.arg2);
	    }

	  int type_arg[2];
	  type_arg[0] = PT_HOST_VAR;
	  type_arg[1] = 0;

	  (void) parser_walk_tree (parser, arg2, pt_find_node_type_pre, type_arg, NULL, NULL);
	  if (type_arg[1] != 0 && pt_get_query_expr_value (parser, arg2, &where_val) == NO_ERROR)
	    {
	      if (!DB_IS_NULL (&where_val))
		{
		  db_make_null (&compressed_pattern);

		  db_compress_like_pattern (&where_val, &compressed_pattern, has_escape_char, escape_str);

		  db_get_info_for_like_optimization (&compressed_pattern, has_escape_char, escape_str,
						     &num_logical_chars, &last_safe_logical_pos,
						     &num_match_many, &num_match_one);

		  if (num_logical_chars == 1 && num_match_many == 1)
		    {
		      parser_walk_tree (parser, node, pt_set_expr_removable_flag, NULL, NULL, NULL);
		    }
		}
	    }
	}
      break;
    default:
      // nope
      break;
    }

  return node;
}

bool
pt_check_not_null_constraint (PARSER_CONTEXT * parser, PT_NODE * from, PT_NODE * node)
{
  MOP cls;
  SM_CLASS *class_;
  SM_CLASS_CONSTRAINT *consp;
  SM_ATTRIBUTE *attr, **consp_attrs;
  PT_NODE *entity = NULL;
  const char *entity_name = NULL;

  if (node == NULL || from == NULL)
    {
      return false;
    }

  switch (node->node_type)
    {
    case PT_DOT_:
      node = pt_get_end_path_node (node);
      [[fallthrough]];

    case PT_NAME:
      entity = pt_find_entity (parser, from, node->info.name.spec_id);
      if (entity == NULL)
	{
	  return false;
	}

      entity_name = pt_get_name (entity->info.spec.entity_name);
      cls = sm_find_class (entity_name);
      if (er_errid () == ER_LC_UNKNOWN_CLASSNAME || er_errid () == ER_SM_INVALID_ARGUMENTS)
	{
	  er_clear ();
	  return false;
	}
      else
	{
	  consp = sm_class_constraints (cls);

	  if (au_fetch_class (cls, &class_, AU_FETCH_READ, AU_SELECT) != NO_ERROR)
	    {
	      er_clear ();
	      return false;
	    }

	  attr = classobj_find_attribute (class_, node->info.name.original, 0);
	  if (attr == NULL)
	    {
	      return false;
	    }

	  for (; consp != NULL; consp = consp->next)
	    {
	      consp_attrs = consp->attributes;

	      for (int i = 0; consp_attrs != NULL && consp_attrs[i] != NULL; i++)
		{
		  if (consp_attrs[i]->id == attr->id)
		    {
		      if (SM_IS_CONSTRAINT_NOT_NULL_FAMILY (consp->type))
			{
			  return true;
			}
		    }
		}
	    }
	}
      break;

    case PT_EXPR:
      if (node->info.expr.op == PT_CAST)
	{
	  return pt_check_not_null_constraint (parser, from, node->info.expr.arg1);
	}
      break;

    default:
      break;
    }

  return false;
}

/*
 * pt_fold_constants_post () - perform constant folding on the specified node
 *   return	: the node after constant folding
 *
 *   parser(in)	: the parser context
 *   node(in)	: the node to be folded
 *   arg(in)	:
 *   continue_walk(in):
 */
static PT_NODE *
pt_fold_constants_post (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  SEMANTIC_CHK_INFO *sc_info = (SEMANTIC_CHK_INFO *) arg;

  if (node == NULL)
    {
      return node;
    }

  if (sc_info->donot_fold == true)
    {
      /* skip folding */
      return node;
    }

  if (node->node_type == PT_FUNCTION && node->info.function.function_type == F_BENCHMARK)
    {
      // restore walking; I hope this was continue_walk!
      *continue_walk = PT_CONTINUE_WALK;
      return node;
    }

  if (node->node_type != PT_EXPR && node->node_type != PT_FUNCTION)
    {
      return node;
    }

  /* a function may succeed and leave an error, and ROUND () returns an error that was left before it */
  er_stack_push ();

  node = pt_fold_const_node (parser, node, sc_info);

  if (pt_has_error (parser))
    {
      er_stack_pop_and_keep_error ();
    }
  else
    {
      er_stack_pop ();
    }

  if (node == NULL)
    {
      PT_INTERNAL_ERROR (parser, "pt_fold_constants_post");
      return NULL;
    }

  return node;
}

/*
 * pt_fold_const_node () - fold one expression or function node whose operands are already folded: the step
 *	of the folding pass for one node, also for a root held back from that pass with do_not_fold
 *   return: the folded node, or the node itself where it does not fold
 *   parser(in):
 *   node(in):
 *   sc_info(in): the SEMANTIC_CHK_INFO of the pass, or NULL
 */
PT_NODE *
pt_fold_const_node (PARSER_CONTEXT * parser, PT_NODE * node, SEMANTIC_CHK_INFO * sc_info)
{
  switch (node->node_type)
    {
    case PT_EXPR:
      return pt_fold_const_expr (parser, node, sc_info);
    case PT_FUNCTION:
      return pt_fold_const_function (parser, node);
    default:
      return node;
    }
}

/*
 * pt_eval_type () -
 *   return:
 *   parser(in):
 *   node(in):
 *   arg(in):
 *   continue_walk(in):
 */
static PT_NODE *
pt_eval_type (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  PT_NODE *dt = NULL, *arg1 = NULL, *arg2 = NULL;
  PT_NODE *spec = NULL;
  SEMANTIC_CHK_INFO *sc_info = (SEMANTIC_CHK_INFO *) arg;
  PT_NODE *list;
  STATEMENT_SET_FOLD do_fold;
  PT_MISC_TYPE is_subquery;

  if (node->flag.is_restored_default)
    {
      /* see pt_eval_type_pre */
      return node;
    }

  switch (node->node_type)
    {
    case PT_EXPR:
      if (sc_info->has_dblink == false)
	{
	  node = pt_eval_expr_type (parser, node);
	}
#if 1				//original code but it doesn't check for errors
      if (node == NULL)
	{
	  assert (false);
	  PT_INTERNAL_ERROR (parser, "pt_eval_type");
	  return NULL;
	}
#else //ToDo: checks for errors but generates regressions that should be analyzed
      if (pt_has_error (parser))
	{
	  if (node == NULL)
	    {
	      PT_INTERNAL_ERROR (parser, "pt_eval_type");
	    }
	  return NULL;
	}
#endif
      break;

    case PT_FUNCTION:
      node = pt_eval_function_type (parser, node);
      if (node == NULL)
	{
	  assert (false);
	  PT_INTERNAL_ERROR (parser, "pt_eval_type");
	  return NULL;
	}
      break;

    case PT_METHOD_CALL:
      node = pt_eval_method_call_type (parser, node);

      /* set CAST as NUMERIC(any,any) for NUMERIC type SP function */
      if (node->info.method_call.method_type == PT_SP_FUNCTION
	  && !PT_EXPR_INFO_IS_FLAGED (node, PT_EXPR_INFO_SP_NUMERIC) && node->type_enum == PT_TYPE_NUMERIC)
	{
	  node =
	    pt_wrap_with_cast_op (parser, node, PT_TYPE_NUMERIC, DB_DEFAULT_NUMERIC_PRECISION, DB_DEFAULT_NUMERIC_SCALE,
				  NULL);
	  if (node == NULL)
	    {
	      assert (false);
	      PT_INTERNAL_ERROR (parser, "pt_eval_type");
	      return NULL;
	    }
	}
      break;

    case PT_CREATE_INDEX:
      node->info.index.where = pt_where_type (parser, node->info.index.where);
      break;

    case PT_DELETE:
      node->info.delete_.search_cond = pt_where_type (parser, node->info.delete_.search_cond);
      break;

    case PT_UPDATE:
      node->info.update.search_cond = pt_where_type (parser, node->info.update.search_cond);
      break;

    case PT_MERGE:
      node->info.merge.search_cond = pt_where_type (parser, node->info.merge.search_cond);
      node->info.merge.insert.search_cond = pt_where_type (parser, node->info.merge.insert.search_cond);
      node->info.merge.update.search_cond = pt_where_type (parser, node->info.merge.update.search_cond);
      node->info.merge.update.del_search_cond = pt_where_type (parser, node->info.merge.update.del_search_cond);

      if (parser->flag.set_host_var == 0)
	{
	  PT_NODE *v;
	  PT_NODE *list = NULL;
	  PT_NODE *attr = NULL;
	  DB_DOMAIN *d;

	  /* insert part */
	  for (list = node->info.merge.insert.value_clauses; list != NULL; list = list->next)
	    {
	      attr = node->info.merge.insert.attr_list;
	      for (v = list->info.node_list.list; v != NULL && attr != NULL; v = v->next, attr = attr->next)
		{
		  if (PT_IS_HOSTVAR (v) && v->expected_domain == NULL)
		    {
		      d = pt_node_to_db_domain (parser, attr, NULL);
		      d = tp_domain_cache (d);
		      SET_EXPECTED_DOMAIN (v, d);
		      pt_preset_hostvar (parser, v);
		      if (pt_coerce_auto_param_as_literal (parser, v, attr->type_enum, attr->data_type) != NO_ERROR)
			{
			  return node;
			}
		    }
		}
	    }
	}
      break;

    case PT_SELECT:
      if (node->info.query.q.select.list)
	{
	  /* for value query, compatibility check for rows */
	  if (PT_IS_VALUE_QUERY (node))
	    {
	      if (pt_check_type_compatibility_of_values_query (parser, node) == NULL)
		{
		  break;
		}
	      list = node->info.query.q.select.list->info.node_list.list;
	      assert (list != NULL);

	      node->type_enum = list->type_enum;
	      dt = list->data_type;
	    }
	  else
	    {
	      node->type_enum = node->info.query.q.select.list->type_enum;
	      dt = node->info.query.q.select.list->data_type;
	    }

	  if (dt)
	    {
	      if (node->data_type)
		{
		  parser_free_tree (parser, node->data_type);
		}

	      node->data_type = parser_copy_tree_list (parser, dt);
	    }
	}

      for (spec = node->info.query.q.select.from; spec; spec = spec->next)
	{
	  if (spec->node_type == PT_SPEC && spec->info.spec.on_cond)
	    {
	      spec->info.spec.on_cond = pt_where_type (parser, spec->info.spec.on_cond);
	    }
	}

      node->info.query.q.select.where = pt_where_type (parser, node->info.query.q.select.where);

      is_subquery = node->info.query.is_subquery;

      /* A query that stays a query (stays_query) is not folded into a value: an operand of a set operation, which
       * the set operation folds (pt_fold_union ()) and whose select list holds the collations in which the set
       * operation compares the columns of the operand it folds to (pt_fold_union_collation ()), and a SELECT of the
       * statement itself, even in parentheses, which would leave the statement nothing to execute
       * (pt_mark_set_operations_stay_queries (), CBRD-28385). */
      if (sc_info->donot_fold == false
	  && (is_subquery == PT_IS_SUBQUERY || is_subquery == PT_IS_UNION_SUBQUERY
	      || is_subquery == PT_IS_CTE_NON_REC_SUBQUERY || is_subquery == PT_IS_CTE_REC_SUBQUERY)
	  && !node->info.query.flag.stays_query && pt_false_where (parser, node))
	{
	  node = pt_to_false_subquery (parser, node);
	}
      else
	{
	  node->info.query.q.select.connect_by = pt_where_type_keep_true (parser, node->info.query.q.select.connect_by);
	  node->info.query.q.select.start_with = pt_where_type (parser, node->info.query.q.select.start_with);
	  node->info.query.q.select.after_cb_filter = pt_where_type (parser, node->info.query.q.select.after_cb_filter);
	  if (node->info.query.q.select.group_by == NULL)
	    {
	      /* HAVING without GROUP BY makes the query a single-group aggregate; if a constant-true
	       * HAVING were dropped here, the rewritten text (xasl cache key) would collide with the
	       * plain query's although their results differ. Keep a TRUE marker instead. */
	      node->info.query.q.select.having = pt_where_type_keep_true (parser, node->info.query.q.select.having);
	    }
	  else
	    {
	      node->info.query.q.select.having = pt_where_type (parser, node->info.query.q.select.having);
	    }
	  node->info.query.orderby_for = pt_where_type (parser, node->info.query.orderby_for);
	}
      break;

    case PT_DO:
      if (node->info.do_.expr)
	{
	  node->type_enum = node->info.do_.expr->type_enum;
	  dt = node->info.do_.expr->data_type;
	  if (dt)
	    {
	      if (node->data_type)
		{
		  parser_free_tree (parser, node->data_type);
		}

	      node->data_type = parser_copy_tree_list (parser, dt);
	    }
	}
      break;

    case PT_INSERT:
      if (node->info.insert.spec)
	{
	  node->type_enum = PT_TYPE_OBJECT;
	  dt = parser_new_node (parser, PT_DATA_TYPE);
	  if (dt)
	    {
	      if (node->data_type)
		{
		  parser_free_tree (parser, node->data_type);
		}

	      dt->type_enum = PT_TYPE_OBJECT;
	      node->data_type = dt;
	      dt->info.data_type.entity = parser_copy_tree (parser, node->info.insert.spec->info.spec.flat_entity_list);
	    }
	}

      if (parser->flag.set_host_var == 0)
	{
	  PT_NODE *v = NULL;
	  PT_NODE *list = NULL;
	  PT_NODE *attr = NULL;
	  DB_DOMAIN *d;

	  for (list = node->info.insert.value_clauses; list != NULL; list = list->next)
	    {
	      attr = node->info.insert.attr_list;
	      for (v = list->info.node_list.list; v != NULL && attr != NULL; v = v->next, attr = attr->next)
		{
		  if (PT_IS_HOSTVAR (v) && v->expected_domain == NULL)
		    {
		      d = pt_node_to_db_domain (parser, attr, NULL);
		      d = tp_domain_cache (d);
		      SET_EXPECTED_DOMAIN (v, d);
		      pt_preset_hostvar (parser, v);
		    }
		}
	    }
	}
      break;

    case PT_UNION:
    case PT_DIFFERENCE:
    case PT_INTERSECTION:
      /* a PT_CTE node is actually a union between two queries */
    case PT_CTE:

      /* check if union can be folded. A typing pass that must not fold (donot_fold) leaves it, as it leaves a SELECT
       * with a false WHERE above: the name binding of a derived table types its query that way to take the columns
       * of the derived table from its select list, which a set operation folded into a value no longer has, so a
       * column of a derived table whose operands are all empty was "not defined" (CBRD-28644) */
      do_fold = sc_info->donot_fold ? STATEMENT_SET_FOLD_NOTHING : pt_check_union_is_foldable (parser, node);
      if (do_fold != STATEMENT_SET_FOLD_NOTHING)
	{
	  node = pt_fold_union (parser, node, do_fold);
	}
      else
	{
	  /* check that signatures are compatible */
	  if (node->node_type == PT_CTE)
	    {
	      arg1 = node->info.cte.non_recursive_part;
	      arg2 = node->info.cte.recursive_part;
	      if (arg2 != NULL && (pt_false_where (parser, arg1) || pt_false_where (parser, arg2)))
		{
		  /* the recursive_part can be removed if one of the parts has false_where */
		  parser_free_tree (parser, node->info.cte.recursive_part);
		  arg2 = node->info.cte.recursive_part = NULL;
		}

	      if (arg2 == NULL)
		{
		  /* then the CTE is not recursive (just one part) */
		  break;
		}
	    }
	  else
	    {
	      arg1 = node->info.query.q.union_.arg1;
	      arg2 = node->info.query.q.union_.arg2;
	    }

	  if ((arg1 && PT_IS_VALUE_QUERY (arg1)) || (arg2 && PT_IS_VALUE_QUERY (arg2)))
	    {
	      if (pt_check_union_type_compatibility_of_values_query (parser, node) == NULL)
		{
		  break;
		}
	    }
	  else
	    {
	      if (!pt_check_union_compatibility (parser, node))
		{
		  break;
		}
	    }

	  node->type_enum = arg1->type_enum;
	  dt = arg1->data_type;
	  if (dt)
	    {
	      node->data_type = parser_copy_tree_list (parser, dt);
	    }
	}
      break;

    case PT_NAME:
    case PT_VALUE:
    case PT_DOT_:
      /* these cases have types already assigned to them by parser and semantic name resolution. */
      break;

    case PT_HOST_VAR:
      if (node->type_enum == PT_TYPE_NONE && node->info.host_var.var_type == PT_HOST_IN)
	{
	  /* type is not known yet (i.e, compile before bind a value) */
	  node->type_enum = PT_TYPE_MAYBE;
	}
      break;
    case PT_SET_OPT_LVL:
    case PT_GET_OPT_LVL:
      node = pt_eval_opt_type (parser, node);
      break;

    default:
      break;
    }

  return node;
}

/*
 * pt_is_int_value_at_least () - check if the node is an integer constant not less than min_value
 *   return: true if so
 *   node(in):
 *   min_value(in):
 */
static bool
pt_is_int_value_at_least (PT_NODE * node, DB_BIGINT min_value)
{
  if (node == NULL || node->node_type != PT_VALUE)
    {
      return false;
    }

  switch (node->type_enum)
    {
    case PT_TYPE_SMALLINT:
    case PT_TYPE_INTEGER:
      return node->info.value.data_value.i >= min_value;
    case PT_TYPE_BIGINT:
      return node->info.value.data_value.bigint >= min_value;
    default:
      return false;
    }
}

/*
 * pt_exists_limit_is_removable () - check if LIMIT and FOR ORDERBY_NUM() of an EXISTS subquery (and of its set
 *				      operands) can be removed together with ORDER BY
 *   return: true if removable
 *   node(in): query
 *
 * Note: a query with "LIMIT n" (n >= 1) returns a row if and only if the query without ORDER BY and LIMIT does,
 *	 so for EXISTS they can be removed. With an offset (or any other bound) they decide whether a row is
 *	 returned, so they must be kept, and so must the select list since ORDER BY may refer to it by position.
 */
static bool
pt_exists_limit_is_removable (PT_NODE * node)
{
  PT_NODE *orderby_for, *limit;

  if (!pt_is_query (node))
    {
      return true;
    }

  orderby_for = node->info.query.orderby_for;
  if (orderby_for != NULL)
    {
      /* only 'orderby_num() <= n' (n >= 1) or 'orderby_num() < n' (n >= 2) */
      if (!pt_is_orderby_for_upper_bound (orderby_for))
	{
	  return false;
	}
      if (!(orderby_for->info.expr.op == PT_LE && pt_is_int_value_at_least (orderby_for->info.expr.arg2, 1))
	  && !(orderby_for->info.expr.op == PT_LT && pt_is_int_value_at_least (orderby_for->info.expr.arg2, 2)))
	{
	  return false;
	}
    }

  if (node->node_type == PT_SELECT)
    {
      /* LIMIT of a SELECT without FOR ORDERBY_NUM() is rewritten to INST_NUM() or GROUPBY_NUM() predicates, which do
       * not depend on the select list */
      return true;
    }

  /* LIMIT of a set operation without ORDER BY is not rewritten yet */
  limit = node->info.query.limit;
  if (orderby_for == NULL && limit != NULL && node->info.query.flag.rewrite_limit
      && (limit->next != NULL || !pt_is_int_value_at_least (limit, 1)))
    {
      return false;
    }

  return (pt_exists_limit_is_removable (node->info.query.q.union_.arg1)
	  && pt_exists_limit_is_removable (node->info.query.q.union_.arg2));
}

/*
 * pt_query_has_intersect_or_difference () - check if the query is or has as a set operand INTERSECT or EXCEPT
 *   return: true if found
 *   node(in): query
 */
static bool
pt_query_has_intersect_or_difference (PT_NODE * node)
{
  if (!pt_is_query (node) || node->node_type == PT_SELECT)
    {
      return false;
    }

  if (node->node_type != PT_UNION)
    {
      return true;
    }

  return (pt_query_has_intersect_or_difference (node->info.query.q.union_.arg1)
	  || pt_query_has_intersect_or_difference (node->info.query.q.union_.arg2));
}

/*
 * pt_remove_exists_limit () - remove LIMIT and FOR ORDERBY_NUM() checked by pt_exists_limit_is_removable ()
 *   return: none
 *   parser(in):
 *   node(in/out): query
 */
static void
pt_remove_exists_limit (PARSER_CONTEXT * parser, PT_NODE * node)
{
  if (!pt_is_query (node))
    {
      return;
    }

  if (node->info.query.orderby_for != NULL)
    {
      parser_free_tree (parser, node->info.query.orderby_for);
      node->info.query.orderby_for = NULL;
      parser_free_tree (parser, node->info.query.limit);
      node->info.query.limit = NULL;
      node->info.query.flag.rewrite_limit = 0;
    }
  else if (node->node_type != PT_SELECT && node->info.query.limit != NULL && node->info.query.flag.rewrite_limit)
    {
      parser_free_tree (parser, node->info.query.limit);
      node->info.query.limit = NULL;
      node->info.query.flag.rewrite_limit = 0;
    }
}

/*
 * pt_chop_to_one_select_item () -
 *   return: none
 *   parser(in):
 *   node(in/out): an EXISTS subquery
 */
static void
pt_chop_to_one_select_item (PARSER_CONTEXT * parser, PT_NODE * node)
{
  if (pt_is_query (node))
    {
      if (pt_query_has_intersect_or_difference (node))
	{
	  /* INTERSECT and EXCEPT compare whole rows of their operands, so neither their select lists nor LIMIT can be
	   * changed. The select lists of the other set operands must be kept too, to match the number of columns. */
	  return;
	}

      if (pt_has_analytic (parser, node))
	{
	  /* the analytic functions are evaluated with the select list, and ORDER BY may refer to them by position, so
	   * the select list can not be chopped */
	  return;
	}

      if (!pt_exists_limit_is_removable (node))
	{
	  /* LIMIT (FOR ORDERBY_NUM()) decides whether a row is returned, so ORDER BY can not be removed. Also the
	   * select list must be kept since ORDER BY may refer to its items by position. */
	  return;
	}

      pt_remove_exists_limit (parser, node);

      if (node->node_type == PT_SELECT)
	{
	  /* chop to one select item */
	  if (node->info.query.q.select.list && node->info.query.q.select.list->next)
	    {
	      parser_free_tree (parser, node->info.query.q.select.list->next);
	      node->info.query.q.select.list->next = NULL;
	    }
	}
      else
	{
	  pt_chop_to_one_select_item (parser, node->info.query.q.union_.arg1);
	  pt_chop_to_one_select_item (parser, node->info.query.q.union_.arg2);
	}

      /* remove unneeded order by */
      if (node->info.query.order_by && !node->info.query.q.select.connect_by)
	{
	  parser_free_tree (parser, node->info.query.order_by);
	  node->info.query.order_by = NULL;
	}
    }
}

/*
 * pt_wrap_select_list_with_cast_op () - cast the nodes of a select list
 *				to the type new_type, using the specified
 *				precision and scale
 *   return	   : NO_ERROR on success, error code on failure
 *   parser(in)	   : parser context
 *   query(in)	   : the select query
 *   new_type(in)  : the new_type
 *   p(in)	   : precision
 *   s(in)	   : scale
 *   data_type(in) : the data type of new_type
 *   force_wrap(in): forces wrapping with cast for collatable nodes
 */
int
pt_wrap_select_list_with_cast_op (PARSER_CONTEXT * parser, PT_NODE * query, PT_TYPE_ENUM new_type, int p, int s,
				  PT_NODE * data_type, bool force_wrap)
{
  switch (query->node_type)
    {
    case PT_SELECT:
      {
	PT_NODE *item = NULL;
	PT_NODE *prev = NULL;
	PT_NODE *new_node = NULL;
	PT_NODE *select_list = NULL;
	PT_NODE *node_list = NULL;

	/* values query's select_list is pt_node_list-->pt_node_list-->... */
	if (PT_IS_VALUE_QUERY (query))
	  {
	    for (node_list = query->info.query.q.select.list; node_list != NULL; node_list = node_list->next)
	      {
		select_list = node_list->info.node_list.list;

		prev = NULL;
		for (item = select_list; item != NULL; prev = item, item = item->next)
		  {
		    new_node = NULL;
		    if (item->type_enum == new_type && !force_wrap)
		      {
			continue;
		      }

		    new_node = pt_wrap_with_cast_op (parser, item, new_type, p, s, data_type);
		    if (new_node == NULL)
		      {
			return ER_FAILED;
		      }

		    if (new_node != item)
		      {
			item = new_node;
			PT_SET_VALUE_QUERY (item);
			/* first node in the list */
			if (prev == NULL)
			  {
			    node_list->info.node_list.list = item;
			  }
			else
			  {
			    prev->next = item;
			  }
		      }
		  }
	      }
	  }
	else
	  {
	    select_list = pt_get_select_list (parser, query);

	    for (item = select_list; item != NULL; prev = item, item = item->next)
	      {
		if (item->flag.is_hidden_column)
		  {
		    continue;
		  }
		new_node = NULL;
		if (item->type_enum == new_type && !force_wrap)
		  {
		    continue;
		  }
		new_node = pt_wrap_with_cast_op (parser, item, new_type, p, s, data_type);
		if (new_node == NULL)
		  {
		    return ER_FAILED;
		  }

		if (new_node != item)
		  {
		    item = new_node;
		    /* first node in the list */
		    if (prev == NULL)
		      {
			query->info.query.q.select.list = item;
		      }
		    else
		      {
			prev->next = item;
		      }
		  }
	      }
	  }
	break;
      }
    case PT_DIFFERENCE:
    case PT_INTERSECTION:
    case PT_UNION:
      {
	int err = NO_ERROR;
	/* wrap with cast union select values for queries arg1 and arg2 */
	err =
	  pt_wrap_select_list_with_cast_op (parser, query->info.query.q.union_.arg1, new_type, p, s, data_type,
					    force_wrap);
	if (err != NO_ERROR)
	  {
	    return err;
	  }

	err =
	  pt_wrap_select_list_with_cast_op (parser, query->info.query.q.union_.arg2, new_type, p, s, data_type,
					    force_wrap);
	if (err != NO_ERROR)
	  {
	    return err;
	  }

	break;
      }
    default:
      return 0;
      break;
    }
  return NO_ERROR;
}

/*
 * pt_wrap_collection_with_cast_op  () - wrap a node with a cast to a
 *					 collection type
 *
 *   return: the wrapped node or null on error
 *   parser(in)	  : parser context
 *   arg(in/out)  : the node to be wrapped
 *   set_type(in) : the collection type
 *   data_type(in): the type of the elements of the collection
 *   p(in)	  : the precision of the collection elements
 *   s(in)	  : the scale of the collection elements
 *   from_members(in): set_data was made from the typed members of arg, as for the list of an IN, not given by a
 *		       declared type
 */

PT_NODE *
pt_wrap_collection_with_cast_op (PARSER_CONTEXT * parser, PT_NODE * arg, PT_TYPE_ENUM set_type, PT_NODE * set_data,
				 bool for_collation, bool from_members)
{
  PT_NODE *new_att, *set_dt, *next_att;

  if (arg->node_type == PT_FUNCTION && set_data->next == NULL)
    {
      /* if the argument is function and domain to cast has only one type */
      switch (arg->info.function.function_type)
	{
	case F_SET:
	case F_MULTISET:
	case F_SEQUENCE:
	  {
	    PT_NODE **first = &arg->info.function.arg_list, *arg_list = *first, *prev = NULL;
	    bool is_numeric = PT_IS_NUMERIC_TYPE (set_data->type_enum);

	    /* walk through set members and cast them to set_data->type_enum if needed */
	    while (arg_list)
	      {
		next_att = arg_list->next;

		/* the precision and scale of a numeric type made from the members come from the members typed at
		 * compile time only: a cast to them would cut the digits of a member typed at execution (a host
		 * variable or an expression over one), which compares as a number as it is, and a NULL needs no cast */
		if (from_members && is_numeric
		    && (arg_list->type_enum == PT_TYPE_MAYBE || arg_list->type_enum == PT_TYPE_NULL))
		  {
		    prev = arg_list;
		    arg_list = next_att;
		    continue;
		  }

		if ((set_data->type_enum != arg_list->type_enum
		     && (!is_numeric || !PT_IS_NUMERIC_TYPE (arg_list->type_enum)))
		    || (for_collation == true && PT_HAS_COLLATION (set_data->type_enum)
			&& PT_HAS_COLLATION (arg_list->type_enum) && arg_list->data_type != NULL
			&& set_data->info.data_type.collation_id != arg_list->data_type->info.data_type.collation_id))
		  {
		    /* Set the expected domain of host variable to type set_data so that at runtime the host variable
		     * should be casted to it if needed */
		    if (arg_list->type_enum == PT_TYPE_MAYBE && arg_list->node_type == PT_HOST_VAR)
		      {
			if (for_collation == false)
			  {
			    arg_list->expected_domain = pt_data_type_to_db_domain (parser, set_data, NULL);
			    pt_preset_hostvar (parser, arg_list);
			  }
		      }
		    else
		      {
			new_att = pt_wrap_with_cast_op (parser, arg_list, set_data->type_enum, 0, 0, set_data);
			if (!new_att)
			  {
			    PT_ERRORm (parser, arg, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_OUT_OF_MEMORY);
			    return NULL;
			  }

			if (prm_get_bool_value (PRM_ID_RETURN_NULL_ON_FUNCTION_ERRORS))
			  {
			    assert (new_att->node_type == PT_EXPR);
			    PT_EXPR_INFO_SET_FLAG (new_att, PT_EXPR_INFO_CAST_NOFAIL);
			  }

			if (prev)
			  {
			    prev->next = new_att;
			    new_att->next = next_att;
			  }
			else
			  {
			    *first = new_att;
			  }
			arg_list = new_att;
		      }
		  }
		prev = arg_list;
		arg_list = next_att;
	      }
	  }
	  return arg;
	default:
	  break;
	}

    }

  next_att = arg->next;
  arg->next = NULL;
  new_att = parser_new_node (parser, PT_EXPR);
  set_dt = parser_new_node (parser, PT_DATA_TYPE);

  if (!new_att || !set_dt)
    {
      PT_ERRORm (parser, arg, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_OUT_OF_MEMORY);
      return NULL;
    }

  /* move alias */
  new_att->line_number = arg->line_number;
  new_att->column_number = arg->column_number;
  new_att->alias_print = arg->alias_print;
  new_att->flag.is_hidden_column = arg->flag.is_hidden_column;
  arg->alias_print = NULL;


  /* set the data type of the collection */
  set_dt->type_enum = set_type;
  set_dt->data_type = parser_copy_tree_list (parser, set_data);

  new_att->type_enum = set_type;
  new_att->info.expr.op = PT_CAST;
  new_att->info.expr.cast_type = set_dt;
  new_att->info.expr.arg1 = arg;
  new_att->next = next_att;

  new_att->data_type = set_data;
  PT_EXPR_INFO_SET_FLAG (new_att, PT_EXPR_INFO_CAST_SHOULD_FOLD);
  return new_att;
}

/*
 * pt_wrap_with_cast_op () -
 *   return:
 *   parser(in):
 *   arg(in/out):
 *   new_type(in):
 *   p(in):
 *   s(in):
 *   desired_dt(in):
 */
PT_NODE *
pt_wrap_with_cast_op (PARSER_CONTEXT * parser, PT_NODE * arg, PT_TYPE_ENUM new_type, int p, int s, PT_NODE * desired_dt)
{
  PT_NODE *new_att, *new_dt, *next_att;

  assert (arg != NULL);
  if (arg == NULL)
    {
      return NULL;
    }

  next_att = arg->next;
  arg->next = NULL;
  new_att = parser_new_node (parser, PT_EXPR);
  if (new_att == NULL)
    {
      return NULL;
    }

  if (PT_IS_COLLECTION_TYPE (new_type))
    {
      new_dt = parser_new_node (parser, PT_DATA_TYPE);
      if (new_dt == NULL)
	{
	  return NULL;
	}
      new_dt->type_enum = new_type;
      new_dt->info.data_type.precision = p;
      new_dt->info.data_type.dec_precision = s;

      if (desired_dt != NULL && !PT_IS_COLLECTION_TYPE (desired_dt->type_enum))
	{
	  /* desired_dt contains a list of types of elements from the collection */
	  new_dt->data_type = parser_copy_tree_list (parser, desired_dt);
	}
      /* If desired_dt is not null but is a collection type, we can't actually make a decision here because we can't
       * make a distinction between collection of collections and simple collections. In the case of collection of
       * collections, the correct type of each element will be set when the collection is validated in the context in
       * which it is used */
    }
  else if (desired_dt == NULL)
    {
      new_dt = parser_new_node (parser, PT_DATA_TYPE);
      if (new_dt == NULL)
	{
	  return NULL;
	}
      new_dt->type_enum = new_type;
      new_dt->info.data_type.precision = p;
      new_dt->info.data_type.dec_precision = s;
      if (arg->data_type != NULL && PT_HAS_COLLATION (arg->data_type->type_enum))
	{
	  new_dt->info.data_type.units = arg->data_type->info.data_type.units;
	  new_dt->info.data_type.collation_id = arg->data_type->info.data_type.collation_id;
	}

      if (PT_HAS_COLLATION (new_type) && arg->type_enum == PT_TYPE_MAYBE)
	{
	  /* when wrapping a TYPE MAYBE, we don't change the collation */
	  new_dt->info.data_type.collation_flag = TP_DOMAIN_COLL_LEAVE;
	  new_dt->info.data_type.collation_id = LANG_SYS_COLLATION;
	  new_dt->info.data_type.units = LANG_SYS_CODESET;
	}
    }
  else
    {
      new_dt = parser_copy_tree_list (parser, desired_dt);
    }

  /* move alias */
  new_att->line_number = arg->line_number;
  new_att->column_number = arg->column_number;
  new_att->alias_print = arg->alias_print;
  new_att->flag.is_hidden_column = arg->flag.is_hidden_column;
  arg->alias_print = NULL;

  new_att->type_enum = new_type;
  new_att->info.expr.op = PT_CAST;
  PT_EXPR_INFO_SET_FLAG (new_att, PT_EXPR_INFO_CAST_WRAP);
  new_att->info.expr.cast_type = new_dt;
  new_att->info.expr.arg1 = arg;
  new_att->next = next_att;

  new_att->data_type = parser_copy_tree_list (parser, new_dt);
  PT_EXPR_INFO_SET_FLAG (new_att, PT_EXPR_INFO_CAST_SHOULD_FOLD);

  return new_att;
}

/*
 * pt_record_host_var_bind_domain () - CBRD-27583: the expected domain type checking gives a user host
 *   variable node is its position's bind domain (host_var_bind_domains), the last one of the first translation; not a
 *   rule cast's target. The second compilation of a signature keeps the one the first converted the value into.
 */
static void
pt_record_host_var_bind_domain (PARSER_CONTEXT * parser, const PT_NODE * hv_node)
{
  const int index = hv_node->info.host_var.index;
  if (index < parser->host_var_count && parser->host_var_derived_from == NULL && parser->host_var_bind_domains != NULL
      && !hv_node->info.host_var.rule_cast && hv_node->info.host_var.pads_to == NULL
      && !hv_node->info.host_var.bind_copy && !(parser->host_var_format_classes[index] & PT_HOST_VAR_BIND_DOMAIN))
    {
      parser->host_var_bind_domains[index] = hv_node->expected_domain;
    }
}

/*
 * pt_preset_hostvar_domain () - the expected domain of a host variable node is its position's
 *   record_bind_domain(in): CBRD-27583: the domain is also the position's bind domain
 *			     (pt_record_host_var_bind_domain); false for an AGNOSTIC position's INTEGER or a key
 *			     limit's BIGINT
 */
static void
pt_preset_hostvar_domain (PARSER_CONTEXT * parser, PT_NODE * hv_node, bool record_bind_domain)
{
  pt_hv_consistent_data_type_with_domain (parser, hv_node);
  if (parser->host_var_count <= hv_node->info.host_var.index || hv_node->info.host_var.pads_to != NULL
      || hv_node->info.host_var.bind_copy)
    {
      /* automated parameters are not needed an expected domain; a bind copy does not type its user position:
       * the type checking that runs again after the rewrites types it in its new comparison, and a copy of
       * another type than CHAR in its new context (CBRD-28563), whose domain the copy reads from a derived position */
      return;
    }

  /* CBRD-27583: a position's domain is what the client sends, set once when the first translation assigns the
   * positions (pt_assign_host_var_positions); a later translation's node keeps its expected domain to itself */
  if (parser->host_var_derived_from == NULL)
    {
      parser->host_var_expected_domains[hv_node->info.host_var.index] = hv_node->expected_domain;
    }
  if (record_bind_domain)
    {
      pt_record_host_var_bind_domain (parser, hv_node);
    }
}

/*
 * pt_coerce_auto_param_as_literal () - coerce the value of an auto-parameter as its literal would be coerced
 *   return: NO_ERROR or error code
 *   parser(in):
 *   hv_node(in): host variable whose data type was just set to the desired type
 *   desired_type(in):
 *   data_type(in):
 *
 *   An auto-parameter already holds its value, so its data type and its value must change together.
 *   The type check runs again for each statement, also on an XASL cache hit, so every value of the plan is cast here.
 */
static int
pt_coerce_auto_param_as_literal (PARSER_CONTEXT * parser, PT_NODE * hv_node, PT_TYPE_ENUM desired_type,
				 PT_NODE * data_type)
{
  const int index = hv_node->info.host_var.index;
  DB_VALUE *hv_value;
  DB_VALUE *coerced;
  PT_NODE *literal;
  int error;

  if (index < parser->host_var_count || index >= parser->host_var_count + parser->auto_param_count
      || pt_is_derived_host_var (parser, index) || hv_node->info.host_var.pads_to != NULL)
    {
      return NO_ERROR;
    }

  if (hv_node->data_type == NULL)
    {
      /* no data type was set, so the plan takes the domain of the value as it is */
      return NO_ERROR;
    }

  hv_value = &parser->host_variables[index];
  if (DB_IS_NULL (hv_value))
    {
      return NO_ERROR;
    }

  literal = pt_dbval_to_value (parser, hv_value);
  if (literal == NULL)
    {
      if (!pt_has_error (parser))
	{
	  PT_INTERNAL_ERROR (parser, "coerce auto parameter");
	}
      return ER_FAILED;
    }
  literal->line_number = hv_node->line_number;
  literal->column_number = hv_node->column_number;

  error = pt_coerce_value_explicit (parser, literal, literal, desired_type, data_type);
  if (error == NO_ERROR)
    {
      coerced = pt_value_to_db (parser, literal);
      if (coerced == NULL)
	{
	  error = ER_FAILED;
	}
      else
	{
	  DB_VALUE tmp;

	  error = pr_clone_value (coerced, &tmp);
	  if (error == NO_ERROR)
	    {
	      pr_clear_value (hv_value);
	      *hv_value = tmp;
	    }
	}
    }

  parser_free_tree (parser, literal);
  if (error != NO_ERROR && !pt_has_error (parser))
    {
      PT_INTERNAL_ERROR (parser, "coerce auto parameter");
    }
  return error;
}

/*
 * pt_preset_hostvar () -
 *   return: none
 *   parser(in):
 *   hv_node(in):
 */
void
pt_preset_hostvar (PARSER_CONTEXT * parser, PT_NODE * hv_node)
{
  pt_preset_hostvar_domain (parser, hv_node, true);
}

/* pt_set_expected_domain - set the expected tomain of a PT_NODE
 *  return: void
 *  node (in/out) : the node to wich to set the expected domain
 *  domain (in)	  : the expected domain
 */
void
pt_set_expected_domain (PT_NODE * node, TP_DOMAIN * domain)
{
  PT_NODE *_or_next = NULL;
  node->expected_domain = domain;
  _or_next = node->or_next;
  while (_or_next)
    {
      if (_or_next->type_enum == PT_TYPE_MAYBE && _or_next->expected_domain == NULL)
	{
	  _or_next->expected_domain = domain;
	}
      _or_next = _or_next->or_next;
    }
}

/*
 * pt_is_able_to_determine_return_type () -
 *   return: true if the type of the return value can be determined
 *             regardless of its arguments, otherwise false.
 *   op(in):
 */
static bool
pt_is_able_to_determine_return_type (const PT_OP_TYPE op)
{
  switch (op)
    {
    case PT_CAST:
    case PT_TO_NUMBER:
    case PT_TO_CHAR:
    case PT_TO_DATE:
    case PT_TO_TIME:
    case PT_TO_TIMESTAMP:
    case PT_TO_DATETIME:
    case PT_POSITION:
    case PT_FINDINSET:
    case PT_OCTET_LENGTH:
    case PT_BIT_LENGTH:
    case PT_CHAR_LENGTH:
    case PT_TIME_FORMAT:
    case PT_TIMESTAMP:
    case PT_UNIX_TIMESTAMP:
    case PT_SIGN:
    case PT_CHR:
    case PT_ADD_MONTHS:
    case PT_LAST_DAY:
    case PT_MONTHS_BETWEEN:
    case PT_DATE_ADD:
    case PT_ADDDATE:
    case PT_FORMAT:
    case PT_DATE_SUB:
    case PT_SUBDATE:
    case PT_DATE_FORMAT:
    case PT_STR_TO_DATE:
    case PT_SIN:
    case PT_COS:
    case PT_TAN:
    case PT_ASIN:
    case PT_ACOS:
    case PT_ATAN:
    case PT_ATAN2:
    case PT_COT:
    case PT_LOG:
    case PT_EXP:
    case PT_SQRT:
    case PT_DEGREES:
    case PT_LN:
    case PT_LOG2:
    case PT_LOG10:
    case PT_POWER:
    case PT_FIELD:
    case PT_LOCATE:
    case PT_STRCMP:
    case PT_RADIANS:
    case PT_BIT_AND:
    case PT_BIT_OR:
    case PT_BIT_XOR:
    case PT_BIT_NOT:
    case PT_BITSHIFT_LEFT:
    case PT_BITSHIFT_RIGHT:
    case PT_BIT_COUNT:
    case PT_DATEDIFF:
    case PT_TIMEDIFF:
    case PT_DATEF:
    case PT_TIMEF:
    case PT_ISNULL:
    case PT_RAND:
    case PT_DRAND:
    case PT_RANDOM:
    case PT_DRANDOM:
    case PT_BIT_TO_BFILE:
    case PT_BFILE_FROM_FILE:
    case PT_BFILE_LENGTH:
    case PT_BFILE_TO_BIT:
    case PT_CHAR_TO_BFILE:
    case PT_CHAR_TO_CFILE:
    case PT_CFILE_FROM_FILE:
    case PT_CFILE_LENGTH:
    case PT_CFILE_TO_CHAR:
    case PT_BIT_TO_BLOB:
    case PT_BLOB_FROM_FILE:
    case PT_BLOB_LENGTH:
    case PT_BLOB_TO_BIT:
    case PT_CHAR_TO_BLOB:
    case PT_CHAR_TO_CLOB:
    case PT_CLOB_FROM_FILE:
    case PT_CLOB_LENGTH:
    case PT_CLOB_TO_CHAR:
    case PT_BFILE_TO_BLOB:
    case PT_BLOB_TO_BFILE:
    case PT_CFILE_TO_CLOB:
    case PT_CLOB_TO_CFILE:
    case PT_TYPEOF:
    case PT_YEARF:
    case PT_MONTHF:
    case PT_DAYF:
    case PT_DAYOFMONTH:
    case PT_HOURF:
    case PT_MINUTEF:
    case PT_SECONDF:
    case PT_QUARTERF:
    case PT_WEEKDAY:
    case PT_DAYOFWEEK:
    case PT_DAYOFYEAR:
    case PT_TODAYS:
    case PT_FROMDAYS:
    case PT_TIMETOSEC:
    case PT_SECTOTIME:
    case PT_WEEKF:
    case PT_MAKEDATE:
    case PT_MAKETIME:
    case PT_BIN:
    case PT_CASE:
    case PT_DECODE:
    case PT_LIKE:
    case PT_NOT_LIKE:
    case PT_RLIKE:
    case PT_NOT_RLIKE:
    case PT_RLIKE_BINARY:
    case PT_NOT_RLIKE_BINARY:
    case PT_EVALUATE_VARIABLE:
    case PT_DEFINE_VARIABLE:
    case PT_HEX:
    case PT_ASCII:
    case PT_CONV:
    case PT_TO_ENUMERATION_VALUE:
    case PT_INET_ATON:
    case PT_INET_NTOA:
    case PT_CHARSET:
    case PT_COERCIBILITY:
    case PT_COLLATION:
    case PT_WIDTH_BUCKET:
    case PT_AES_ENCRYPT:
    case PT_AES_DECRYPT:
    case PT_SHA_ONE:
    case PT_SHA_TWO:
    case PT_SLEEP:
    case PT_TO_DATETIME_TZ:
    case PT_TO_TIMESTAMP_TZ:
    case PT_CRC32:
    case PT_DISK_SIZE:
    case PT_SCHEMA_DEF:
    case PT_COLLECTION_TO_STRING:
      /* EXISTS is LOGICAL whatever its subquery selects, even a host variable that has no type yet */
    case PT_EXISTS:
      return true;

    default:
      return false;
    }
}

/*
 * pt_get_common_datetime_type () -
 *   return:
 *   common_type(in):
 *   arg1_type(in):
 *   arg2_type(in):
 *   arg1(in):
 *   arg1(in):
 */
static PT_TYPE_ENUM
pt_get_common_datetime_type (PARSER_CONTEXT * parser, PT_TYPE_ENUM common_type, PT_TYPE_ENUM arg1_type,
			     PT_TYPE_ENUM arg2_type, PT_NODE * arg1, PT_NODE * arg2)
{
  PT_TYPE_ENUM arg_type, arg_base_type;
  PT_NODE *arg_ptr = NULL;
  PT_NODE *arg_base = NULL;

  assert (arg1_type != arg2_type);

  if (arg1_type == common_type)
    {
      arg_base_type = arg1_type;
      arg_base = arg1;
      arg_type = arg2_type;
      arg_ptr = arg2;
    }
  else
    {
      arg_base_type = arg2_type;
      arg_base = arg2;
      arg_type = arg1_type;
      arg_ptr = arg1;
    }

  if (PT_IS_CHAR_STRING_TYPE (arg_type))
    {
      if (pt_coerce_str_to_time_date_utime_datetime (parser, arg_ptr, &arg_type) == NO_ERROR)
	{
	  PT_TYPE_ENUM result_type = pt_common_type (arg_base_type, arg_type);

	  if (arg_type != arg_base_type)
	    {
	      return pt_get_common_datetime_type (parser, result_type, arg_base_type, arg_type, arg_base, arg_ptr);
	    }

	  return result_type;
	}
    }
  else if (PT_IS_DATE_TIME_TYPE (arg_type))
    {
      if (pt_coerce_value (parser, arg_ptr, arg_ptr, common_type, NULL) == NO_ERROR)
	{
	  return common_type;
	}
    }
  else if (PT_IS_NUMERIC_TYPE (arg_type))
    {
      return common_type;
    }

  return PT_TYPE_NONE;
}

/*
 * pt_coerce_continued_case () - cast the THEN of each continued case and the ELSE of a CASE or DECODE chain to the
 *				 common type
 *   return: NO_ERROR on success, ER_FAILED on error
 *   parser(in):
 *   prev(in/out): the case whose arg2 is cast, the whole case first
 *   common_type(in): the type of the whole case
 *
 * Note: a continued case takes the common type and the domain of its cast THEN on the way down. One whose THEN is
 *	 NULL takes, on the way back, the domain of its other side cast below, as pt_to_compatible_cast () gives a set
 *	 operation the domain of its operand.
 */
static int
pt_coerce_continued_case (PARSER_CONTEXT * parser, PT_NODE * prev, PT_TYPE_ENUM common_type)
{
  PT_NODE *nextcase = prev->info.expr.arg2;
  PT_NODE *next_arg1;
  PT_TYPE_ENUM next_arg1_type;

  if (nextcase == NULL || nextcase->type_enum == common_type || nextcase->type_enum == PT_TYPE_NULL)
    {
      return NO_ERROR;
    }

  if (nextcase->node_type != PT_EXPR || (nextcase->info.expr.op != PT_CASE && nextcase->info.expr.op != PT_DECODE))
    {
      /* cast nextcase to common type */
      if (pt_coerce_expression_argument (parser, prev, &nextcase, common_type, NULL) != NO_ERROR)
	{
	  return ER_FAILED;
	}
      prev->info.expr.arg2 = nextcase;
      return NO_ERROR;
    }

  /* cast nextcase->arg1 to common type; a NULL THEN is left as it is */
  next_arg1 = nextcase->info.expr.arg1;
  next_arg1_type = next_arg1->type_enum;
  if (next_arg1_type != common_type)
    {
      if (pt_coerce_expression_argument (parser, nextcase, &next_arg1, common_type, NULL) != NO_ERROR)
	{
	  return ER_FAILED;
	}
      nextcase->info.expr.arg1 = next_arg1;
      /* nextcase was already evaluated and may have a data_type set. We need to replace it with the
       * cast data_type */
      nextcase->type_enum = common_type;
      if (nextcase->data_type)
	{
	  parser_free_tree (parser, nextcase->data_type);
	}
      /* set it even if nextcase had none; constant folding casts nextcase to it */
      nextcase->data_type = parser_copy_tree_list (parser, next_arg1->data_type);
    }

  if (pt_coerce_continued_case (parser, nextcase, common_type) != NO_ERROR)
    {
      return ER_FAILED;
    }

  if (next_arg1_type == PT_TYPE_NULL && nextcase->info.expr.arg2 != NULL)
    {
      /* a NULL THEN does not type nextcase: it takes the domain of its other side, cast by now */
      nextcase->data_type = parser_copy_tree_list (parser, nextcase->info.expr.arg2->data_type);
    }

  return NO_ERROR;
}

/*
 * pt_eval_expr_type () -
 *   return:
 *   parser(in):
 *   node(in):
 */
static PT_NODE *
pt_eval_expr_type (PARSER_CONTEXT * parser, PT_NODE * node)
{
  PT_OP_TYPE op;
  PT_NODE *arg1 = NULL, *arg2 = NULL, *arg3 = NULL;
  PT_NODE *arg1_hv = NULL, *arg2_hv = NULL, *arg3_hv = NULL;
  PT_TYPE_ENUM arg1_type = PT_TYPE_NONE, arg2_type = PT_TYPE_NONE;
  PT_TYPE_ENUM arg3_type = PT_TYPE_NONE, common_type = PT_TYPE_NONE;
  TP_DOMAIN *d;
  PT_NODE *cast_type;
  PT_NODE *new_att;
  PT_TYPE_ENUM new_type;
  int first_node;
  PT_NODE *expr = NULL;
  bool check_expr_coll = true;
  DB_TYPE dbtype2 = DB_TYPE_UNKNOWN, dbtype3 = DB_TYPE_UNKNOWN;

  /* by the time we get here, the leaves have already been typed. this is because this function is called from a post
   * function of a parser_walk_tree, after all leaves have been visited. */

  op = node->info.expr.op;
  if (pt_is_enumeration_special_comparison (node->info.expr.arg1, op, node->info.expr.arg2))
    {
      /* handle special cases for the enumeration type */
      node = pt_fix_enumeration_comparison (parser, node);
      if (node == NULL)
	{
	  return NULL;
	}
      op = node->info.expr.op;
      if (pt_has_error (parser))
	{
	  goto error;
	}
    }
  /* shortcut for FUNCTION HOLDER */
  if (op == PT_FUNCTION_HOLDER)
    {
      if (pt_has_error (parser))
	{
	  goto error;
	}
      PT_NODE *func = NULL;
      /* this may be a 2nd pass, tree may be already const folded */
      if (node->info.expr.arg1->node_type == PT_FUNCTION)
	{
	  func = pt_eval_function_type (parser, node->info.expr.arg1);
	  node->type_enum = func->type_enum;
	  if (node->data_type == NULL && func->data_type != NULL)
	    {
	      node->data_type = parser_copy_tree (parser, func->data_type);
	    }
	}
      else
	{
	  assert (node->info.expr.arg1->node_type == PT_VALUE);
	}
      return node;
    }

  if (pt_is_range_expression (op) && node->info.expr.arg2 != NULL && PT_IS_VALUE_NODE (node->info.expr.arg2)
      && node->info.expr.arg2->info.value.is_false_where)
    {
      /* the right operand is a subquery that returns no row, folded to a NULL value (pt_to_false_subquery ()): the
       * comparison is TRUE or FALSE whatever the left operand is, and pt_fold_const_expr () folds it */
      node->type_enum = PT_TYPE_LOGICAL;
      return node;
    }

  pt_type_null_signature_binds (parser, node);

  if (op == PT_FIELD || op == PT_FORMAT)
    {
      pt_type_signature_binds_by_value (parser, node);
    }

  arg1 = node->info.expr.arg1;
  if (arg1)
    {
      arg1_type = arg1->type_enum;

      if (arg1->node_type == PT_HOST_VAR && arg1->type_enum == PT_TYPE_MAYBE)
	{
	  arg1_hv = arg1;
	}

      /* Special case handling for unary operators on host variables (-?) or (prior ?) or (connect_by_root ?) */
      if (arg1->node_type == PT_EXPR
	  && (arg1->info.expr.op == PT_UNARY_MINUS || arg1->info.expr.op == PT_PRIOR
	      || arg1->info.expr.op == PT_CONNECT_BY_ROOT || arg1->info.expr.op == PT_QPRIOR
	      || arg1->info.expr.op == PT_BIT_NOT || arg1->info.expr.op == PT_BIT_COUNT)
	  && arg1->type_enum == PT_TYPE_MAYBE && arg1->info.expr.arg1->node_type == PT_HOST_VAR
	  && arg1->info.expr.arg1->type_enum == PT_TYPE_MAYBE)
	{
	  arg1_hv = arg1->info.expr.arg1;
	}
    }

  arg2 = node->info.expr.arg2;
  if (arg2)
    {
      if (arg2->or_next == NULL)
	{
	  arg2_type = arg2->type_enum;
	}
      else
	{
	  PT_NODE *temp;
	  PT_TYPE_ENUM temp_type;

	  common_type = PT_TYPE_NONE;
	  /* do traverse multi-args in RANGE operator */
	  for (temp = arg2; temp; temp = temp->or_next)
	    {
	      temp_type = pt_common_type (arg1_type, temp->type_enum);
	      if (temp_type != PT_TYPE_NONE)
		{
		  common_type = (common_type == PT_TYPE_NONE) ? temp_type : pt_common_type (common_type, temp_type);
		}
	    }
	  arg2_type = common_type;
	}

      if (arg2->node_type == PT_HOST_VAR && arg2->type_enum == PT_TYPE_MAYBE)
	{
	  arg2_hv = arg2;
	}

      /* Special case handling for unary operators on host variables (-?) or (prior ?) or (connect_by_root ?) */
      if (arg2->node_type == PT_EXPR
	  && (arg2->info.expr.op == PT_UNARY_MINUS || arg2->info.expr.op == PT_PRIOR
	      || arg2->info.expr.op == PT_CONNECT_BY_ROOT || arg2->info.expr.op == PT_QPRIOR
	      || arg2->info.expr.op == PT_BIT_NOT || arg2->info.expr.op == PT_BIT_COUNT)
	  && arg2->type_enum == PT_TYPE_MAYBE && arg2->info.expr.arg1->node_type == PT_HOST_VAR
	  && arg2->info.expr.arg1->type_enum == PT_TYPE_MAYBE)
	{
	  arg2_hv = arg2->info.expr.arg1;
	}
    }

  arg3 = node->info.expr.arg3;
  if (arg3)
    {
      arg3_type = arg3->type_enum;
      if (arg3->node_type == PT_HOST_VAR && arg3->type_enum == PT_TYPE_MAYBE)
	{
	  arg3_hv = arg3;
	}
    }

  /* CBRD-26782: comparison / relational / range / set-compare / RLIKE operators
   * are not defined on LOB family (BFILE / CFILE / BLOB / CLOB).
   * IS NULL / IS NOT NULL are different ops (PT_IS_NULL / PT_IS_NOT_NULL) and
   * bypass this gate, which matches the spec's "IS NULL is allowed" exception.
   * LIKE and RLIKE read a CLOB/BLOB through a CAST, as on the external LOB (see pt_coerce_expression_argument). */
  if (pt_is_range_or_comp (op) || pt_is_range_expression (op)
      || op == PT_RLIKE || op == PT_NOT_RLIKE
      || op == PT_RLIKE_BINARY || op == PT_NOT_RLIKE_BINARY
      || op == PT_NOT_BETWEEN
      || op == PT_SETEQ || op == PT_SETNEQ
      || op == PT_SUPERSET || op == PT_SUPERSETEQ || op == PT_SUBSET || op == PT_SUBSETEQ)
    {
      bool is_rlike = (op == PT_RLIKE || op == PT_NOT_RLIKE || op == PT_RLIKE_BINARY || op == PT_NOT_RLIKE_BINARY);

      if (PT_IS_LOBFILE_TYPE (arg1_type) || PT_IS_LOBFILE_TYPE (arg2_type) || PT_IS_LOBFILE_TYPE (arg3_type)
	  || (!is_rlike && (PT_IS_LOB_TYPE (arg1_type) || PT_IS_LOB_TYPE (arg2_type) || PT_IS_LOB_TYPE (arg3_type))))
	{
	  if (arg2 && arg3)
	    {
	      PT_ERRORmf4 (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_OP_NOT_DEFINED_ON_3,
			   pt_show_binopcode (op), pt_show_type_enum (arg1_type),
			   pt_show_type_enum (arg2_type), pt_show_type_enum (arg3_type));
	    }
	  else if (arg2)
	    {
	      PT_ERRORmf3 (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_OP_NOT_DEFINED_ON,
			   pt_show_binopcode (op), pt_show_type_enum (arg1_type), pt_show_type_enum (arg2_type));
	    }
	  else
	    {
	      PT_ERRORmf2 (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_OP_NOT_DEFINED_ON_1,
			   pt_show_binopcode (op), pt_show_type_enum (arg1_type));
	    }
	  node->type_enum = PT_TYPE_NONE;
	  return node;
	}
    }

  /*
   * At this point, arg1_hv is non-NULL (and equal to arg1) if it represents
   * a dynamic host variable, i.e., a host var parameter that hasn't had
   * a value supplied at compile time.  Same for arg2_hv and arg3_hv...
   */
  common_type = arg1_type;
  expr = node;

  /* adjust expression definition to fit the signature implementation */
  switch (op)
    {
    case PT_PLUS:
      if (arg1_type == PT_TYPE_NULL || arg2_type == PT_TYPE_NULL)
	{
	  if (prm_get_bool_value (PRM_ID_ORACLE_STYLE_EMPTY_STRING) == false
	      || (!PT_IS_STRING_TYPE (arg1_type) && !PT_IS_STRING_TYPE (arg2_type)))
	    {
	      node->type_enum = PT_TYPE_NULL;
	      goto error;
	    }
	}
      if (arg1_type == PT_TYPE_MAYBE || arg2_type == PT_TYPE_MAYBE)
	{
	  node->type_enum = PT_TYPE_MAYBE;
	  goto cannot_use_signature;
	}
      if (prm_get_bool_value (PRM_ID_PLUS_AS_CONCAT) && !prm_get_bool_value (PRM_ID_ORACLE_STYLE_EMPTY_STRING)
	  && ((pt_is_collation_cast_of_maybe (arg1) && PT_IS_CHAR_STRING_TYPE (arg2_type))
	      || (pt_is_collation_cast_of_maybe (arg2) && PT_IS_CHAR_STRING_TYPE (arg1_type))))
	{
	  /* CBRD-28928: the collation cast pt_check_expr_collation () wrapped around an operand it could not type
	   * declares a string, but passes a value of another type as it is; with a string on the other side the
	   * signature would fix the node to a concatenation when type checking runs again (mq_translate), and a
	   * number bound to the operand would then be added and fail to convert into that string. The node stays
	   * late bound as it was on the first pass, as for a bare host variable.  Not with
	   * oracle_style_empty_string: there a NULL bound to the operand concatenates as an empty string, which only the
	   * concatenation the signature fixes does (fetch_op_add (), qdata_strcat_dbval ()) -- a late bound plus has no
	   * string domain and a NULL makes it NULL. */
	  node->type_enum = PT_TYPE_MAYBE;
	  goto cannot_use_signature;
	}
      if (prm_get_integer_value (PRM_ID_COMPAT_MODE) == COMPAT_MYSQL)
	{
	  /* in mysql mode, PT_PLUS is not defined on date and number */
	  break;
	}
      /* PT_PLUS has four overloads for which we cannot apply symmetric rule 1. DATE/TIME type + NUMBER 2. NUMBER +
       * DATE/TIME type 3. DATE/TIME type + STRING 4. STRING + DATE/TIME type STRING/NUMBER operand involved is
       * coerced to BIGINT. For these overloads, PT_PLUS is a syntactic sugar for the ADD_DATE expression. Even
       * though both PLUS and MINUS have this behavior, we cannot treat them in the same place because, for this
       * case, PT_PLUS is commutative and PT_MINUS isn't */
      if (PT_IS_DATE_TIME_TYPE (arg1_type)
	  && (PT_IS_NUMERIC_TYPE (arg2_type) || PT_IS_CHAR_STRING_TYPE (arg2_type) || arg2_type == PT_TYPE_ENUMERATION
	      || arg2_type == PT_TYPE_MAYBE))
	{
	  if (!PT_IS_DISCRETE_NUMBER_TYPE (arg2_type))
	    {
	      /* coerce first argument to BIGINT */
	      int err = pt_coerce_expression_argument (parser, node, &arg2, PT_TYPE_BIGINT, NULL);
	      if (err != NO_ERROR)
		{
		  node->type_enum = PT_TYPE_NONE;
		  goto error;
		}
	    }
	  node->info.expr.arg2 = arg2;
	  node->type_enum = arg1_type;
	  /* typed outside signature matching (a date or time plus or minus a number): pure date arithmetic */
	  node->info.expr.expr_volatility = PT_VOLATILITY_IMMUTABLE;
	  goto error;
	}
      if (PT_IS_DATE_TIME_TYPE (arg2_type)
	  && (PT_IS_NUMERIC_TYPE (arg1_type) || PT_IS_CHAR_STRING_TYPE (arg1_type) || arg1_type == PT_TYPE_ENUMERATION
	      || arg1_type == PT_TYPE_MAYBE))
	{
	  if (!PT_IS_DISCRETE_NUMBER_TYPE (arg1_type))
	    {
	      int err = pt_coerce_expression_argument (parser, node, &arg1, PT_TYPE_BIGINT, NULL);
	      if (err != NO_ERROR)
		{
		  node->type_enum = PT_TYPE_NONE;
		  goto error;
		}
	    }
	  node->info.expr.arg1 = arg1;
	  node->type_enum = arg2_type;
	  /* typed outside signature matching (a date or time plus or minus a number): pure date arithmetic */
	  node->info.expr.expr_volatility = PT_VOLATILITY_IMMUTABLE;
	  goto error;
	}
      break;
    case PT_MINUS:
      if (arg1_type == PT_TYPE_NULL || arg2_type == PT_TYPE_NULL)
	{
	  node->type_enum = PT_TYPE_NULL;
	  goto error;
	}
      if (arg1_type == PT_TYPE_MAYBE || arg2_type == PT_TYPE_MAYBE)
	{
	  node->type_enum = PT_TYPE_MAYBE;
	  goto cannot_use_signature;
	}
      if (prm_get_integer_value (PRM_ID_COMPAT_MODE) == COMPAT_MYSQL)
	{
	  /* in mysql mode - does is not defined on date and number */
	  break;
	}
      if (PT_IS_DATE_TIME_TYPE (arg1_type) && (PT_IS_NUMERIC_TYPE (arg2_type) || arg2_type == PT_TYPE_ENUMERATION))
	{
	  if (!PT_IS_DISCRETE_NUMBER_TYPE (arg2_type))
	    {
	      /* coerce arg2 to bigint */
	      int err = pt_coerce_expression_argument (parser, expr, &arg2, PT_TYPE_BIGINT, NULL);
	      if (err != NO_ERROR)
		{
		  node->type_enum = PT_TYPE_NONE;
		  goto error;
		}
	      node->info.expr.arg2 = arg2;
	    }
	  node->type_enum = arg1_type;
	  /* typed outside signature matching (a date or time plus or minus a number): pure date arithmetic */
	  node->info.expr.expr_volatility = PT_VOLATILITY_IMMUTABLE;
	  goto error;
	}
      break;
    case PT_BETWEEN_AND:
    case PT_BETWEEN_GE_LE:
    case PT_BETWEEN_GE_LT:
    case PT_BETWEEN_GT_LE:
    case PT_BETWEEN_GT_LT:
      /* these expressions will be handled by PT_BETWEEN */
      node->type_enum = pt_common_type (arg1_type, arg2_type);
      goto error;
      break;
    case PT_BETWEEN:
    case PT_NOT_BETWEEN:
      /* between and range operators are written like: PT_BETWEEN(arg1, PT_BETWEEN_AND(arg2,arg3)) We convert it to
       * PT_BETWEEN(arg1, arg2, arg2) to be able to decide the correct common type of all arguments and we will
       * convert it back once we apply the correct casts */
      if (arg2->node_type == PT_EXPR && pt_is_between_range_op (arg2->info.expr.op))
	{
	  arg2 = node->info.expr.arg2;
	  node->info.expr.arg2 = arg2->info.expr.arg1;
	  node->info.expr.arg3 = arg2->info.expr.arg2;
	}
      break;
    case PT_LIKE:
    case PT_NOT_LIKE:
      /* [NOT] LIKE operators with an escape clause are parsed like PT_LIKE(arg1, PT_LIKE_ESCAPE(arg2, arg3)). We
       * convert it to PT_LIKE(arg1, arg2, arg3) to be able to decide the correct common type of all arguments and we
       * will convert it back once we apply the correct casts.
       *
       * A better approach would be to modify the parser to output PT_LIKE(arg1, arg2, arg3) directly. */

      if (arg2->node_type == PT_EXPR && arg2->info.expr.op == PT_LIKE_ESCAPE)
	{
	  arg2 = node->info.expr.arg2;
	  node->info.expr.arg2 = arg2->info.expr.arg1;
	  node->info.expr.arg3 = arg2->info.expr.arg2;
	}
      break;

    case PT_LIKE_LOWER_BOUND:
    case PT_LIKE_UPPER_BOUND:
      /* Check if arguments have been handled by PT_LIKE and only the result type needs to be set */
      if (arg1->type_enum == PT_TYPE_MAYBE && arg1->expected_domain)
	{
	  /* CBRD-27583: the bound is the VARCHAR the function makes (db_get_like_optimization_bounds), not its
	   * pattern's CHAR: a key element of a CHAR column keeps its own domain. It is in the
	   * pattern's codeset and collation (DOMAIN_CHAR_FIRST), not the system's */
	  node->type_enum = PT_TYPE_VARCHAR;
	  PT_NODE *bound_type = TP_IS_CHAR_TYPE (TP_DOMAIN_TYPE (arg1->expected_domain))
	    ? pt_make_prim_data_type (parser, PT_TYPE_VARCHAR) : NULL;
	  if (bound_type != NULL)
	    {
	      bound_type->info.data_type.units = TP_DOMAIN_CODESET (arg1->expected_domain);
	      bound_type->info.data_type.collation_id = TP_DOMAIN_COLLATION (arg1->expected_domain);
	      bound_type->info.data_type.collation_flag = TP_DOMAIN_COLLATION_FLAG (arg1->expected_domain);
	      node->data_type = bound_type;
	    }
	  goto error;
	}
      break;

    case PT_IS_IN:
    case PT_IS_NOT_IN:
      if (arg2->node_type == PT_VALUE)
	{
	  if (PT_IS_COLLECTION_TYPE (arg2->type_enum) && arg2->info.value.data_value.set
	      && arg2->info.value.data_value.set->next == NULL)
	    {
	      /* only one element in set. convert expr as EQ/NE expr. */
	      PT_NODE *new_arg2;

	      new_arg2 = arg2->info.value.data_value.set;

	      /* free arg2 */
	      arg2->info.value.data_value.set = NULL;
	      parser_free_tree (parser, node->info.expr.arg2);

	      /* rewrite arg2 */
	      node->info.expr.arg2 = new_arg2;
	      node->info.expr.op = (op == PT_IS_IN) ? PT_EQ : PT_NE;
	    }
	  else if (PT_IS_NULL_NODE (arg2))
	    {
	      return node;
	    }
	}
      break;

    case PT_TO_CHAR:
      if (PT_IS_CHAR_STRING_TYPE (arg1_type) && PT_IS_NULL_NODE (arg2))
	{
	  arg1->line_number = node->line_number;
	  arg1->column_number = node->column_number;
	  arg1->alias_print = node->alias_print;
	  node->alias_print = NULL;
	  arg1->next = node->next;
	  node->next = NULL;
	  if (arg1->node_type == PT_EXPR)
	    {
	      arg1->info.expr.location = node->info.expr.location;
	    }
	  else if (arg1->node_type == PT_VALUE)
	    {
	      arg1->info.value.location = node->info.expr.location;
	    }
	  node->info.expr.arg1 = NULL;
	  parser_free_node (parser, node);

	  node = parser_copy_tree_list (parser, arg1);
	  parser_free_node (parser, arg1);

	  return node;
	}
      else if (PT_IS_NUMERIC_TYPE (arg1_type))
	{
	  bool has_user_format = false;
	  bool has_user_lang = false;
	  const char *lang_str;

	  assert (arg3 != NULL);
	  assert ((arg3->node_type == PT_HOST_VAR) ||
		  (arg3->node_type == PT_VALUE && arg3_type == PT_TYPE_INTEGER) ||
		  (parser->flag.is_parsing_static_sql && arg3->node_type == PT_EXPR && arg3->info.expr.op == PT_CAST));

	  if (arg3->node_type != PT_HOST_VAR)
	    {
	      if (arg3_type != PT_TYPE_INTEGER)
		{
		  assert (parser->flag.is_parsing_static_sql &&
			  arg3->node_type == PT_EXPR && arg3->info.expr.op == PT_CAST);
		  /* This part is not supported normally.
		   * This is a problem that has persisted since the previous version.
		   * I assume that you can enter here only when it is written as static sql in PLCSQL.
		   * Also, in this case, it is promised that actual execution will not be performed separately. 
		   * For this reason, we skip over the actual lang_id, etc. without obtaining them.
		   */
		}
	      else
		{
		  /* change locale from date_lang (set by grammar) to number_lang */
		  (void) lang_get_lang_id_from_flag (arg3->info.value.data_value.i, &has_user_format, &has_user_lang);
		  if (!has_user_lang)
		    {
		      int lang_flag;
		      lang_str = prm_get_string_value (PRM_ID_INTL_NUMBER_LANG);
		      (void) lang_set_flag_from_lang (lang_str, has_user_format, has_user_lang, &lang_flag);
		      arg3->info.value.data_value.i = lang_flag;
		      arg3->info.value.db_value_is_initialized = 0;
		      pt_value_to_db (parser, arg3);
		    }
		}
	    }
	}

      break;

    case PT_FROM_TZ:
    case PT_NEW_TIME:
      {
	if (arg1_type != PT_TYPE_DATETIME && arg1_type != PT_TYPE_TIME && arg1_type != PT_TYPE_MAYBE)
	  {
	    node->type_enum = PT_TYPE_NULL;
	    goto error;
	  }
      }
      break;

    case PT_COLLECTION_TO_STRING:
      if (arg1_type != PT_TYPE_NULL && arg1_type != PT_TYPE_MAYBE && !PT_IS_COLLECTION_TYPE (arg1_type))
	{
	  PT_ERRORmf2 (parser, arg1, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_CANT_COERCE_TO,
		       pt_short_print (parser, arg1), "collection type");
	  node->type_enum = PT_TYPE_NONE;
	  goto error;
	}
      break;

    case PT_INDEX_CARDINALITY:
    case PT_ESTIMATED_TABLE_ROWS:
    case PT_ESTIMATED_AVG_ROW_LENGTH:
    case PT_ESTIMATED_DATA_LENGTH:
    case PT_ESTIMATED_DATA_FREE:
      if (PT_IS_VALUE_NODE (arg1) && PT_IS_CHAR_STRING_TYPE (arg1->type_enum)
	  && arg1->info.value.data_value.str != NULL && arg1->info.value.data_value.str->length < DB_MAX_CLASS_LENGTH)
	{
	  const char *name = (const char *) PT_VALUE_GET_BYTES (arg1);
	  char realname[DB_MAX_IDENTIFIER_LENGTH];

	  if (strchr (name, '.') == NULL && sm_user_specified_name (name, realname, DB_MAX_IDENTIFIER_LENGTH) != NULL)
	    {
	      arg1->info.value.data_value.str = pt_append_bytes (parser, NULL, realname, strlen (realname));
	      /* text and db_value still hold the old name; clear so both are refreshed from the qualified one */
	      arg1->info.value.text = NULL;
	      arg1->info.value.db_value_is_initialized = false;
	      (void) pt_value_to_db (parser, arg1);
	    }
	}
      break;

    default:
      break;
    }

  if (pt_apply_expressions_definition (parser, &expr) != NO_ERROR)
    {
      expr = NULL;
      node->type_enum = PT_TYPE_NONE;
      goto error;
    }

  if (expr != NULL && PT_HAS_COLLATION_MODIFIER (expr))
    {
      if (!PT_HAS_COLLATION (arg1_type) && !PT_HAS_COLLATION (arg2_type) && !PT_HAS_COLLATION (arg3_type)
	  && !PT_HAS_COLLATION (node->type_enum) && (expr->info.expr.op != PT_CAST || arg1_type != PT_TYPE_MAYBE))
	{
	  if (!pt_has_error (parser))
	    {
	      PT_ERRORm (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_COLLATE_NOT_ALLOWED);
	    }
	  node->type_enum = PT_TYPE_NONE;
	  goto error;
	}
    }

  if (expr != NULL)
    {
      assert (check_expr_coll);
      if (pt_check_expr_collation (parser, &expr) != NO_ERROR)
	{
	  expr = NULL;
	  node->type_enum = PT_TYPE_NONE;
	  return node;
	}
    }

  check_expr_coll = false;

  if (expr != NULL)
    {
      expr = pt_wrap_expr_w_exp_dom_cast (parser, expr);

      node = expr;
      expr = NULL;

      switch (op)
	{
	case PT_BETWEEN:
	case PT_NOT_BETWEEN:
	  /* between and rage operators are written like: PT_BETWEEN(arg1, PT_BETWEEN_AND(arg2,arg3)) We convert it to
	   * PT_BETWEEN(arg1, arg2, arg2) to be able to decide the correct common type of all arguments and we will
	   * convert it back once we apply the correct casts */
	  if (arg2->node_type == PT_EXPR && pt_is_between_range_op (arg2->info.expr.op))
	    {
	      arg2->info.expr.arg1 = node->info.expr.arg2;
	      arg2->info.expr.arg2 = node->info.expr.arg3;
	      node->info.expr.arg2 = arg2;
	      node->info.expr.arg3 = NULL;
	    }
	  break;

	case PT_LIKE:
	case PT_NOT_LIKE:
	  /* convert PT_LIKE(arg1, arg2, arg3) back to PT_LIKE(arg1, PT_LIKE_ESCAPE(arg2, arg3)) A better approach
	   * would be to modify the parser to output PT_LIKE(arg1, arg2, arg3) directly. */
	  if (arg2->node_type == PT_EXPR && arg2->info.expr.op == PT_LIKE_ESCAPE)
	    {

	      arg2->info.expr.arg1 = node->info.expr.arg2;
	      arg2->info.expr.arg2 = node->info.expr.arg3;
	      node->info.expr.arg2 = arg2;
	      node->info.expr.arg3 = NULL;
	    }
	  break;

	case PT_RAND:
	case PT_RANDOM:
	case PT_DRAND:
	case PT_DRANDOM:
	  /* to keep mysql compatibility we should consider a NULL argument as the value 0. This is the only place
	   * where we can perform this check */
	  arg1 = node->info.expr.arg1;
	  if (arg1 && arg1->type_enum == PT_TYPE_NULL && arg1->node_type == PT_VALUE)
	    {
	      arg1->type_enum = arg1_type = PT_TYPE_INTEGER;
	      db_make_int (&arg1->info.value.db_value, 0);
	    }
	  break;

	case PT_EXTRACT:
	  if (arg1_type == PT_TYPE_MAYBE)
	    {
	      assert (node->type_enum == PT_TYPE_INTEGER);
	    }
	  else if (arg1_type == PT_TYPE_NA || arg1_type == PT_TYPE_NULL)
	    {
	      node->type_enum = arg1_type;
	    }
	  else if (PT_IS_CHAR_STRING_TYPE (arg1_type) || PT_IS_DATE_TIME_TYPE (arg1_type))
	    {
	      int incompatible_extract_type = false;

	      node->type_enum = PT_TYPE_NONE;
	      switch (node->info.expr.qualifier)
		{
		case PT_YEAR:
		case PT_MONTH:
		case PT_DAY:
		  if (PT_IS_CHAR_STRING_TYPE (arg1_type))
		    {
		      arg1_type = PT_TYPE_NONE;
		      if (pt_check_and_coerce_to_date (parser, arg1) == NO_ERROR)
			{
			  arg1_type = PT_TYPE_DATE;
			}
		      else
			{
			  parser_free_tree (parser, parser->error_msgs);
			  parser->error_msgs = NULL;

			  /* try coercing to utime */
			  if (pt_coerce_value (parser, arg1, arg1, PT_TYPE_TIMESTAMP, NULL) == NO_ERROR)
			    {
			      arg1_type = PT_TYPE_TIMESTAMP;
			    }
			  else
			    {
			      parser_free_tree (parser, parser->error_msgs);
			      parser->error_msgs = NULL;

			      /* try coercing to datetime */
			      if (pt_coerce_value (parser, arg1, arg1, PT_TYPE_DATETIME, NULL) == NO_ERROR)
				{
				  arg1_type = PT_TYPE_DATETIME;
				}
			    }
			}
		    }

		  if (PT_HAS_DATE_PART (arg1_type))
		    {
		      node->type_enum = PT_TYPE_INTEGER;
		    }
		  else if (arg1_type == PT_TYPE_TIME)
		    {
		      incompatible_extract_type = true;
		    }
		  break;

		case PT_HOUR:
		case PT_MINUTE:
		case PT_SECOND:
		  if (PT_IS_CHAR_STRING_TYPE (arg1_type))
		    {
		      arg1_type = PT_TYPE_NONE;
		      if (pt_check_and_coerce_to_time (parser, arg1) == NO_ERROR)
			{
			  arg1_type = PT_TYPE_TIME;
			}
		      else
			{
			  parser_free_tree (parser, parser->error_msgs);
			  parser->error_msgs = NULL;

			  /* try coercing to utime */
			  if (pt_coerce_value (parser, arg1, arg1, PT_TYPE_TIMESTAMP, NULL) == NO_ERROR)
			    {
			      arg1_type = PT_TYPE_TIMESTAMP;
			    }
			  else
			    {
			      parser_free_tree (parser, parser->error_msgs);
			      parser->error_msgs = NULL;

			      /* try coercing to datetime */
			      if (pt_coerce_value (parser, arg1, arg1, PT_TYPE_DATETIME, NULL) == NO_ERROR)
				{
				  arg1_type = PT_TYPE_DATETIME;
				}
			    }
			}
		    }

		  if (PT_HAS_TIME_PART (arg1_type))
		    {
		      node->type_enum = PT_TYPE_INTEGER;
		    }
		  else if (arg1_type == PT_TYPE_DATE)
		    {
		      incompatible_extract_type = true;
		    }
		  break;

		case PT_MILLISECOND:
		  if (PT_IS_CHAR_STRING_TYPE (arg1_type))
		    {
		      arg1_type = PT_TYPE_NONE;
		      /* try coercing to datetime */
		      if (pt_coerce_value (parser, arg1, arg1, PT_TYPE_DATETIME, NULL) == NO_ERROR)
			{
			  arg1_type = PT_TYPE_DATETIME;
			}
		    }

		  if (arg1_type == PT_TYPE_DATETIME || arg1_type == PT_TYPE_DATETIMELTZ
		      || arg1_type == PT_TYPE_DATETIMETZ)
		    {
		      node->type_enum = PT_TYPE_INTEGER;
		    }
		  else if (arg1_type == PT_TYPE_DATE || arg1_type == PT_TYPE_TIME || arg1_type == PT_TYPE_TIMESTAMP
			   || arg1_type == PT_TYPE_TIMESTAMPLTZ || arg1_type == PT_TYPE_TIMESTAMPTZ)
		    {
		      incompatible_extract_type = true;
		    }
		  break;
		default:
		  break;
		}

	      if (incompatible_extract_type)
		{
		  PT_ERRORmf2 (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_CANT_EXTRACT_FROM,
			       pt_show_misc_type (node->info.expr.qualifier), pt_show_type_enum (arg1->type_enum));
		  return node;
		}

	      if (node->type_enum != PT_TYPE_NONE && (node->data_type = parser_new_node (parser, PT_DATA_TYPE)) != NULL)
		{
		  node->data_type->type_enum = node->type_enum;
		}
	    }
	  else
	    {
	      /* argument is not date, string, MAYBE or NULL */
	      node->type_enum = PT_TYPE_NONE;
	    }
	  break;

	case PT_COALESCE:
	  if (common_type != PT_TYPE_NONE && arg1_type != PT_TYPE_NA && arg1_type != PT_TYPE_NULL
	      && arg2_type != PT_TYPE_NA && arg2_type != PT_TYPE_NULL && PT_IS_COLLECTION_TYPE (common_type))
	    {
	      pt_propagate_types (parser, node, arg1->data_type, arg2->data_type);
	    }
	  break;

	case PT_TIMEDIFF:
	  if (PT_IS_DATE_TIME_TYPE (arg1_type) && PT_IS_DATE_TIME_TYPE (arg2_type))
	    {
	      if (arg1_type == PT_TYPE_TIME || arg1_type == PT_TYPE_DATE)
		{
		  if (arg2_type != arg1_type)
		    {
		      node->type_enum = PT_TYPE_NONE;
		    }
		}
	      else
		{
		  /* arg1_type is PT_TYPE_DATETIME or PT_TYPE_TIMESTAMP. */
		  if (arg2_type == PT_TYPE_TIME || arg2_type == PT_TYPE_DATE)
		    {
		      node->type_enum = PT_TYPE_NONE;
		    }
		}
	    }
	  break;

	case PT_FROM_TZ:
	  if (arg1_type == PT_TYPE_DATETIME)
	    {
	      node->type_enum = PT_TYPE_DATETIMETZ;
	    }
	  break;
	default:
	  break;
	}
      goto error;
    }

  if (pt_is_symmetric_op (op))
    {
      /*
       * At most one of these next two cases will hold... these will
       * make a dynamic host var (one about whose type we know nothing
       * at this point) assume the type of its "mate" in a symmetric
       * dyadic operator.
       */
      if (arg1_hv && arg2_type != PT_TYPE_NONE && arg2_type != PT_TYPE_MAYBE)
	{
	  if (arg1_hv != arg1)
	    {
	      /* special case of the unary minus on host var no error will be returned in this case */
	      (void) pt_coerce_value (parser, arg1_hv, arg1_hv, arg2_type, arg2->data_type);
	      arg1_type = arg1->type_enum = arg1_hv->type_enum;
	      d = pt_xasl_type_enum_to_domain (arg1_type);
	      SET_EXPECTED_DOMAIN (arg1, d);
	      SET_EXPECTED_DOMAIN (arg1_hv, d);
	      pt_preset_hostvar (parser, arg1_hv);
	    }
	  else
	    {
	      /* no error will be returned in this case */
	      (void) pt_coerce_value (parser, arg1, arg1, arg2_type, arg2->data_type);
	      arg1_type = arg1->type_enum;
	      d = pt_xasl_type_enum_to_domain (arg1_type);
	      SET_EXPECTED_DOMAIN (arg1, d);
	      pt_preset_hostvar (parser, arg1);
	    }
	}

      if (arg2_hv && arg1_type != PT_TYPE_NONE && arg1_type != PT_TYPE_MAYBE)
	{
	  if (arg2_hv != arg2)
	    {
	      /* special case of the unary minus on host var no error will be returned in this case */
	      (void) pt_coerce_value (parser, arg2_hv, arg2_hv, arg1_type, arg1->data_type);
	      arg2_type = arg2->type_enum = arg2_hv->type_enum;
	      d = pt_xasl_type_enum_to_domain (arg2_type);
	      SET_EXPECTED_DOMAIN (arg2, d);
	      SET_EXPECTED_DOMAIN (arg2_hv, d);
	      pt_preset_hostvar (parser, arg2_hv);
	    }
	  else
	    {
	      /* no error will be returned in this case */
	      (void) pt_coerce_value (parser, arg2, arg2, arg1_type, arg1->data_type);
	      arg2_type = arg2->type_enum;
	      d = pt_xasl_type_enum_to_domain (arg2_type);
	      SET_EXPECTED_DOMAIN (arg2, d);
	      pt_preset_hostvar (parser, arg2);
	    }
	}

      if (arg2)
	{
	  if (pt_is_enumeration_special_comparison (arg1, op, arg2))
	    {
	      /* In case of 'ENUM = const' or 'ENUM IN ...' we need to convert the right argument to the ENUM type in
	       * order to preserve an eventual index scan on left argument */
	      common_type = PT_TYPE_ENUMERATION;
	    }
	  else
	    {
	      common_type = pt_common_type_op (arg1_type, op, arg2_type);
	    }
	}

      if (pt_is_symmetric_type (common_type))
	{
	  PT_NODE *data_type;

	  if (arg1_type != common_type)
	    {
	      /*
	       * pt_coerce_value may fail here, but it shouldn't be
	       * considered a real failure yet, because it could still
	       * be rescued by the gruesome date/time stuff below.
	       * DON'T set common_type here, or you'll surely screw up
	       * the next case when you least expect it.
	       */
	      if (PT_IS_NUMERIC_TYPE (common_type) || PT_IS_STRING_TYPE (common_type))
		{
		  data_type = NULL;
		}
	      else if (PT_IS_COLLECTION_TYPE (common_type))
		{
		  data_type = arg1->data_type;
		}
	      else
		{
		  data_type = arg2->data_type;
		}

	      pt_coerce_value (parser, arg1, arg1, common_type, data_type);
	      arg1_type = arg1->type_enum;
	    }

	  if (arg2 && arg2_type != common_type)
	    {
	      /* Same warning as above... */
	      if (PT_IS_NUMERIC_TYPE (common_type) || PT_IS_STRING_TYPE (common_type))
		{
		  data_type = NULL;
		}
	      else if (PT_IS_COLLECTION_TYPE (common_type))
		{
		  data_type = arg2->data_type;
		}
	      else
		{
		  data_type = arg1->data_type;
		}

	      pt_coerce_value (parser, arg2, arg2, common_type, data_type);
	      arg2_type = arg2->type_enum;
	    }
	}
    }
  else
    {
      if (!PT_DOES_FUNCTION_HAVE_DIFFERENT_ARGS (op))
	{
	  if (arg2 && arg2->type_enum == PT_TYPE_MAYBE)
	    {
	      if (PT_IS_NUMERIC_TYPE (arg1_type) || PT_IS_STRING_TYPE (arg1_type))
		{
		  d = pt_node_to_db_domain (parser, arg1, NULL);
		  d = tp_domain_cache (d);
		  SET_EXPECTED_DOMAIN (arg2, d);
		  if (arg2->node_type == PT_HOST_VAR)
		    {
		      pt_preset_hostvar (parser, arg2);
		    }
		}
	    }

	  if (PT_IS_FUNCTION (arg2) && PT_IS_COLLECTION_TYPE (arg2->type_enum))
	    {
	      /* a IN (?, ...) */
	      PT_NODE *temp;

	      for (temp = arg2->info.function.arg_list; temp; temp = temp->next)
		{
		  if (temp->node_type == PT_HOST_VAR && temp->type_enum == PT_TYPE_MAYBE)
		    {
		      if (arg1_type != PT_TYPE_NONE && arg1_type != PT_TYPE_MAYBE)
			{
			  (void) pt_coerce_value (parser, temp, temp, arg1_type, arg1->data_type);
			  d = pt_xasl_type_enum_to_domain (temp->type_enum);
			  SET_EXPECTED_DOMAIN (temp, d);
			  if (temp->node_type == PT_HOST_VAR)
			    {
			      pt_preset_hostvar (parser, temp);
			    }
			}
		    }
		}
	    }

	  if (arg3 && arg3->type_enum == PT_TYPE_MAYBE)
	    {
	      if (PT_IS_NUMERIC_TYPE (arg1_type) || PT_IS_STRING_TYPE (arg1_type))
		{
		  d = pt_node_to_db_domain (parser, arg1, NULL);
		  d = tp_domain_cache (d);
		  SET_EXPECTED_DOMAIN (arg3, d);
		  if (arg3->node_type == PT_HOST_VAR)
		    {
		      pt_preset_hostvar (parser, arg3);
		    }
		}
	    }
	}
    }

  if ((common_type == PT_TYPE_NA || common_type == PT_TYPE_NULL) && node->or_next)
    {
      common_type = node->or_next->type_enum;
    }

  node->type_enum = common_type;

  if (node->type_enum == PT_TYPE_MAYBE && pt_is_able_to_determine_return_type (op))
    {
      /* Because we can determine the return type of the expression regardless of its argument, go further to determine
       * it. temporary reset to NONE. */
      node->type_enum = PT_TYPE_NONE;
    }

  if (node->type_enum == PT_TYPE_MAYBE)
    {
      /* There can be a unbinded host variable at compile time */
      if (PT_DOES_FUNCTION_HAVE_DIFFERENT_ARGS (op))
	{
	  /* don't touch the args. leave it as it is */
	  return node;
	}

      if (arg1_type == PT_TYPE_MAYBE)
	{
	  if (node->expected_domain
	      && (TP_IS_NUMERIC_TYPE (TP_DOMAIN_TYPE (node->expected_domain))
		  || TP_IS_STRING_TYPE (TP_DOMAIN_TYPE (node->expected_domain))))
	    {
	      SET_EXPECTED_DOMAIN (arg1, node->expected_domain);
	      if (arg1->node_type == PT_HOST_VAR)
		{
		  pt_preset_hostvar (parser, arg1);
		}
	    }
	  else if (arg2 && (PT_IS_NUMERIC_TYPE (arg2_type) || PT_IS_STRING_TYPE (arg2_type)))
	    {
	      if (arg1->node_type == PT_NAME)
		{		/* subquery derived table */
		  PT_NODE *new_att;
		  int p, s;

		  if (arg2->data_type)
		    {
		      p = arg2->data_type->info.data_type.precision;
		      s = arg2->data_type->info.data_type.dec_precision;
		    }
		  else
		    {
		      p = TP_FLOATING_PRECISION_VALUE;
		      s = TP_FLOATING_PRECISION_VALUE;
		    }

		  new_att = pt_wrap_with_cast_op (parser, arg1, arg2_type, p, s, arg2->data_type);
		  if (new_att == NULL)
		    {
		      node->type_enum = PT_TYPE_NONE;
		      goto error;
		    }
		  node->info.expr.arg1 = arg1 = new_att;
		  arg1_type = arg2_type;
		}
	      else
		{		/* has a hostvar */
		  d = pt_node_to_db_domain (parser, arg2, NULL);
		  d = tp_domain_cache (d);
		  SET_EXPECTED_DOMAIN (arg1, d);
		  if (arg1->node_type == PT_HOST_VAR)
		    {
		      pt_preset_hostvar (parser, arg1);
		    }
		}
	    }
	}

      if (arg2_type == PT_TYPE_MAYBE)
	{
	  if (node->expected_domain
	      && (TP_IS_NUMERIC_TYPE (TP_DOMAIN_TYPE (node->expected_domain))
		  || TP_IS_STRING_TYPE (TP_DOMAIN_TYPE (node->expected_domain))))
	    {
	      SET_EXPECTED_DOMAIN (arg2, node->expected_domain);
	      if (arg2->node_type == PT_HOST_VAR)
		{
		  pt_preset_hostvar (parser, arg2);
		}
	    }
	  else if (arg1 && (PT_IS_NUMERIC_TYPE (arg1_type) || PT_IS_STRING_TYPE (arg1_type)))
	    {
	      if (arg2->node_type == PT_NAME)
		{		/* subquery derived table */
		  PT_NODE *new_att;
		  int p, s;

		  if (arg1->data_type)
		    {
		      p = arg1->data_type->info.data_type.precision;
		      s = arg1->data_type->info.data_type.dec_precision;
		    }
		  else
		    {
		      p = TP_FLOATING_PRECISION_VALUE;
		      s = TP_FLOATING_PRECISION_VALUE;
		    }

		  new_att = pt_wrap_with_cast_op (parser, arg2, arg1_type, p, s, arg1->data_type);
		  if (new_att == NULL)
		    {
		      node->type_enum = PT_TYPE_NONE;
		      goto error;
		    }
		  node->info.expr.arg2 = arg2 = new_att;
		  arg2_type = arg1_type;
		}
	      else
		{		/* has a hostvar */
		  d = pt_node_to_db_domain (parser, arg1, NULL);
		  d = tp_domain_cache (d);
		  SET_EXPECTED_DOMAIN (arg2, d);
		  if (arg2->node_type == PT_HOST_VAR)
		    {
		      pt_preset_hostvar (parser, arg2);
		    }
		}
	    }
	}

      return node;
    }				/* if node->type_enum == PT_TYPE_MAYBE */

  switch (op)
    {
    case PT_IF:
      if (arg1_type == PT_TYPE_MAYBE)
	{
	  d = tp_domain_resolve_default (DB_TYPE_STRING);
	  SET_EXPECTED_DOMAIN (arg1, d);
	  pt_preset_hostvar (parser, arg1);
	}
      else if (arg1_type != PT_TYPE_LOGICAL && arg2_type != PT_TYPE_NULL)
	{
	  node->type_enum = PT_TYPE_NONE;
	  break;
	}
      if (arg2_type == PT_TYPE_MAYBE || arg3_type == PT_TYPE_MAYBE)
	{
	  if (arg2_type == PT_TYPE_MAYBE && arg3_type == PT_TYPE_MAYBE)
	    {
	      if (node->expected_domain != NULL)
		{
		  /* the expected domain might have been set by a different pass through the tree */
		  common_type = pt_db_to_type_enum (TP_DOMAIN_TYPE (node->expected_domain));
		}
	      else
		{
		  common_type = PT_TYPE_VARCHAR;
		}
	    }
	  else
	    {
	      common_type = (arg2_type == PT_TYPE_MAYBE) ? arg3_type : arg2_type;
	      if (common_type == PT_TYPE_ENUMERATION)
		{
		  /* an ENUM with an undetermined argument is resolved as a string, as with a string literal */
		  common_type = PT_TYPE_VARCHAR;
		}
	    }
	}
      else
	{
	  /* We have to decide a common type for arg2 and arg3. We cannot use pt_common_type_op because this function
	   * is designed mostly for arithmetic expression. This is why we use the tp_is_more_general_type here. */
	  dbtype2 = pt_type_enum_to_db (arg2_type);
	  dbtype3 = pt_type_enum_to_db (arg3_type);
	  if (tp_more_general_type (dbtype2, dbtype3) > 0)
	    {
	      common_type = arg2_type;
	    }
	  else
	    {
	      common_type = arg3_type;
	    }
	}
      if (common_type == PT_TYPE_LOGICAL)
	{
	  /* we will end up with logical here if arg3 and arg2 are logical */
	  common_type = PT_TYPE_INTEGER;
	}
      // CBRD-22431 hack:
      //    we have an issue with different precision domains when value is packed into a list file and then used by a
      //    list scan. in the issue, the value is folded and packed with fixed precision, but the unpacking expects
      //    no precision, corrupting the read.
      //    next line is a quick fix to force no precision domain; however, we should consider a more robus list scan
      //    implementation that always matches domains used to generate the list file
      common_type = pt_to_variable_size_type (common_type);
      if (pt_coerce_expression_argument (parser, node, &arg2, common_type, NULL) != NO_ERROR)
	{
	  node->type_enum = PT_TYPE_NONE;
	  break;
	}
      node->info.expr.arg2 = arg2;

      if (pt_coerce_expression_argument (parser, node, &arg3, common_type, NULL) != NO_ERROR)
	{
	  node->type_enum = PT_TYPE_NONE;
	  break;
	}
      node->info.expr.arg3 = arg3;
      node->type_enum = common_type;

      if (PT_HAS_COLLATION (common_type))
	{
	  check_expr_coll = true;
	}
      break;

    case PT_FIELD:
      if ((arg1 && arg1_type == PT_TYPE_LOGICAL) || (arg2 && arg2_type == PT_TYPE_LOGICAL)
	  || pt_list_has_logical_nodes (arg3))
	{
	  node->type_enum = PT_TYPE_NONE;
	  break;
	}

      check_expr_coll = true;

      node->type_enum = common_type = PT_TYPE_INTEGER;

      if (arg3_type != PT_TYPE_NULL && arg3_type != PT_TYPE_NA && arg3_type != PT_TYPE_MAYBE)
	{
	  first_node = (arg3->next && arg3->next->info.value.data_value.i == 1);

	  if (!((first_node ? PT_IS_STRING_TYPE (arg1_type) : true)
		&& (arg2_type != PT_TYPE_NULL && arg2_type != PT_TYPE_NA ? PT_IS_STRING_TYPE (arg2_type) : true)
		&& (PT_IS_STRING_TYPE (arg3_type) || arg3_type == PT_TYPE_ENUMERATION))
	      && !((first_node ? PT_IS_NUMERIC_TYPE (arg1_type) : true)
		   && (arg2_type != PT_TYPE_NULL && arg2_type != PT_TYPE_NA ? PT_IS_NUMERIC_TYPE (arg2_type) : true)
		   && (PT_IS_NUMERIC_TYPE (arg3_type) || arg3_type == PT_TYPE_ENUMERATION)))
	    {
	      /* cast to type of first parameter */
	      new_type = (arg3_type == PT_TYPE_CHAR) ? PT_TYPE_VARCHAR : arg3_type;

	      if (first_node)
		{
		  new_att = pt_wrap_with_cast_op (parser, arg1, new_type, TP_FLOATING_PRECISION_VALUE, 0, NULL);
		  if (new_att == NULL)
		    {
		      node->type_enum = PT_TYPE_NONE;
		      goto error;
		    }
		  assert (new_att->node_type == PT_EXPR);
		  PT_EXPR_INFO_SET_FLAG (new_att, PT_EXPR_INFO_CAST_NOFAIL);
		  node->info.expr.arg1 = arg1 = new_att;
		  arg1_type = new_type;
		}

	      new_att = pt_wrap_with_cast_op (parser, arg2, new_type, TP_FLOATING_PRECISION_VALUE, 0, NULL);
	      if (new_att == NULL)
		{
		  node->type_enum = PT_TYPE_NONE;
		  goto error;
		}
	      assert (new_att->node_type == PT_EXPR);
	      PT_EXPR_INFO_SET_FLAG (new_att, PT_EXPR_INFO_CAST_NOFAIL);
	      node->info.expr.arg2 = arg2 = new_att;
	      arg2_type = new_type;
	    }
	}
      break;

    case PT_CONNECT_BY_ROOT:
      node->type_enum = node->info.expr.arg1->type_enum;
      break;

    case PT_ASSIGN:
      /* CBRD-27976: an assignment typed again, as in a copy of an UPDATE made for one execution, had one */
      if (node->data_type != NULL)
	{
	  parser_free_tree (parser, node->data_type);
	}
      node->data_type = parser_copy_tree_list (parser, arg1->data_type);
      node->type_enum = arg1_type;

      if (PT_IS_HOSTVAR (arg2) && arg2->expected_domain == NULL)
	{
	  d = pt_node_to_db_domain (parser, arg1, NULL);
	  d = tp_domain_cache (d);
	  SET_EXPECTED_DOMAIN (arg2, d);
	  pt_preset_hostvar (parser, arg2);
	  if (pt_coerce_auto_param_as_literal (parser, arg2, arg1_type, arg1->data_type) != NO_ERROR)
	    {
	      goto error;
	    }
	}
      if (PT_IS_VALUE_NODE (arg2))
	{
	  if (pt_coerce_value_explicit (parser, arg2, arg2, arg1_type, arg1->data_type) != NO_ERROR)
	    {
	      goto error;
	    }
	}
      break;

    case PT_LIKE_ESCAPE:
      /* PT_LIKE_ESCAPE is handled by PT_LIKE */
      break;

    case PT_EXISTS:
      if (common_type != PT_TYPE_NONE && (pt_is_query (arg1) || PT_IS_COLLECTION_TYPE (arg1_type)))
	{
	  node->type_enum = PT_TYPE_LOGICAL;
	  if (pt_is_query (arg1))
	    {
	      /* only whether a row exists counts, which the duplicates a folded set operation removes do not change */
	      node->info.expr.arg1 = arg1 = pt_fold_union_unwrap (parser, arg1);
	      pt_chop_to_one_select_item (parser, arg1);
	    }
	}
      else if (PT_IS_VALUE_NODE (arg1) && arg1->info.value.is_false_where)
	{
	  /* a subquery that returns no row, folded to a NULL value: EXISTS over it is false, never NULL. With the NULL
	   * type the folded value 0 would print as null and share the XASL cache key of an expression that is NULL. */
	  node->type_enum = PT_TYPE_LOGICAL;
	}
      else if (arg1_type == PT_TYPE_NA || arg1_type == PT_TYPE_NULL)
	{
	  node->type_enum = PT_TYPE_NULL;
	}
      else
	{
	  node->type_enum = PT_TYPE_NONE;
	}
      break;

    case PT_RANGE:
      node->type_enum = PT_TYPE_NONE;
      if (arg2 == NULL)
	{
	  goto error;
	}
      for (PT_NODE * range = arg2; range != NULL; range = range->or_next)
	{
	  if (range->node_type == PT_EXPR)
	    {
	      pt_type_bind_by_comparison (parser, range->info.expr.arg1, range, node);
	      pt_type_bind_by_comparison (parser, range->info.expr.arg2, range, node);
	    }
	}
      node->type_enum = PT_TYPE_LOGICAL;
      break;

    case PT_OID_OF_DUPLICATE_KEY:
      /* The argument should already have the type of the spec's OID; see pt_dup_key_update_stmt () */
      node->data_type = parser_copy_tree (parser, node->info.expr.arg1->data_type);
      node->type_enum = PT_TYPE_OBJECT;
      break;

    case PT_STR_TO_DATE:
      {
	int type_specifier = 0;

	assert (arg3_type == PT_TYPE_INTEGER);

	if (arg2_type == PT_TYPE_NULL)
	  {
	    node->type_enum = PT_TYPE_NULL;
	    break;
	  }
	if (!PT_IS_VALUE_NODE (arg2) && !PT_IS_INPUT_HOSTVAR (arg2)
	    && !(arg2->node_type == PT_EXPR && arg2->info.expr.op == PT_EVALUATE_VARIABLE))
	  {
	    node->type_enum = PT_TYPE_NONE;
	    break;
	  }
	if (!PT_IS_CHAR_STRING_TYPE (arg1_type))
	  {
	    if (arg1_type == PT_TYPE_MAYBE)
	      {
		d = pt_xasl_type_enum_to_domain (PT_TYPE_VARCHAR);
		SET_EXPECTED_DOMAIN (arg1, d);
		pt_preset_hostvar (parser, arg1);
	      }
	    else
	      {
		new_att = pt_wrap_with_cast_op (parser, arg1, PT_TYPE_VARCHAR, TP_FLOATING_PRECISION_VALUE, 0, NULL);
		if (new_att == NULL)
		  {
		    node->type_enum = PT_TYPE_NONE;
		    goto error;
		  }
		if (prm_get_bool_value (PRM_ID_RETURN_NULL_ON_FUNCTION_ERRORS))
		  {
		    assert (new_att->node_type == PT_EXPR);
		    PT_EXPR_INFO_SET_FLAG (new_att, PT_EXPR_INFO_CAST_NOFAIL);
		  }
		node->info.expr.arg1 = arg1 = new_att;
	      }
	  }

	if (arg2_hv && arg2_type == PT_TYPE_MAYBE)
	  {
	    d = tp_domain_resolve_default (DB_TYPE_VARCHAR);
	    SET_EXPECTED_DOMAIN (arg2, d);
	    pt_preset_hostvar (parser, arg2);
	  }

	if (arg2->node_type == PT_VALUE)
	  {
	    type_specifier = db_check_time_date_format ((char *) arg2->info.value.data_value.str->bytes);
	  }
	else if (PT_IS_INPUT_HOSTVAR (arg2) && arg2->info.host_var.index < parser->host_var_count
		 && pt_host_var_format_classes (parser) != NULL)
	  {
	    /* CBRD-27583: a bound format types the result by its class, which the bind type signature carries */
	    int *format_class = &parser->host_var_format_classes[arg2->info.host_var.index];
	    *format_class |= PT_HOST_VAR_FORMAT_POSITION;
	    if (PT_HOST_VAR_FORMAT_CLASS (*format_class) == PT_HOST_VAR_FORMAT_NULL)
	      {
		/* as a NULL literal format */
		node->type_enum = PT_TYPE_NULL;
		break;
	      }
	    type_specifier = PT_HOST_VAR_FORMAT_CLASS (*format_class) == PT_HOST_VAR_FORMAT_UNKNOWN
	      ? PT_TYPE_MAYBE : PT_HOST_VAR_FORMAT_CLASS (*format_class);
	  }
	else
	  {
	    type_specifier = PT_TYPE_MAYBE;
	  }

	/* default is date (i.e.: -> when no format supplied) */
	node->type_enum = PT_TYPE_DATE;
	if (type_specifier == TIME_SPECIFIER)
	  {
	    node->type_enum = PT_TYPE_TIME;
	  }
	else if (type_specifier == DATE_SPECIFIER)
	  {
	    node->type_enum = PT_TYPE_DATE;
	  }
	else if (type_specifier == DATETIME_SPECIFIER)
	  {
	    node->type_enum = PT_TYPE_DATETIME;
	  }
	else if (type_specifier == DATETIMETZ_SPECIFIER)
	  {
	    node->type_enum = PT_TYPE_DATETIMETZ;
	  }
	else if (arg1_type == PT_TYPE_NULL || arg2_type == PT_TYPE_NULL)
	  {
	    /* if other value, the db_str_to_date will return NULL */
	    node->type_enum = PT_TYPE_NULL;
	  }
	else if (type_specifier == PT_TYPE_MAYBE && (arg1_type == PT_TYPE_MAYBE || arg2_type == PT_TYPE_MAYBE))
	  {
	    /* CBRD-28134: only an unknown format leaves the result open; a known one without a specifier is a DATE, as
	     * a literal format of no specifier types it, and the row raises the literal's error */
	    node->type_enum = PT_TYPE_MAYBE;
	  }
	break;
      }

    case PT_DATE_ADD:
    case PT_DATE_SUB:
      if (arg1_hv && arg1_type == PT_TYPE_MAYBE)
	{
	  /* Though arg1 can be date/timestamp/datetime/string, assume it is a string which is the most general. */
	  d = tp_domain_resolve_default (DB_TYPE_STRING);
	  SET_EXPECTED_DOMAIN (arg1, d);
	  pt_preset_hostvar (parser, arg1);
	  common_type = node->type_enum = PT_TYPE_VARCHAR;
	}
      if (arg2_hv && arg2_type == PT_TYPE_MAYBE)
	{
	  d = tp_domain_resolve_default (DB_TYPE_STRING);
	  SET_EXPECTED_DOMAIN (arg2, d);
	  pt_preset_hostvar (parser, arg2);
	}

      /* arg1 -> date or string, arg2 -> integer or string acc to unit */
      if ((PT_HAS_DATE_PART (arg1_type) || PT_IS_CHAR_STRING_TYPE (arg1_type) || arg1_type == PT_TYPE_MAYBE)
	  && (PT_IS_CHAR_STRING_TYPE (arg2_type) || PT_IS_NUMERIC_TYPE (arg2_type) || arg2_type == PT_TYPE_MAYBE))
	{
	  /* if arg2 is integer, unit must be one of MILLISECOND, SECOND, MINUTE, HOUR, DAY, WEEK, MONTH, QUARTER,
	   * YEAR. */
	  bool type_date_flag = false;

	  assert (arg3);
	  switch ((PT_MISC_TYPE) arg3->info.value.data_value.i)
	    {
	    case PT_DAY:
	    case PT_WEEK:
	    case PT_MONTH:
	    case PT_QUARTER:
	    case PT_YEAR:
	      type_date_flag = true;
	      [[fallthrough]];	/* fallthrough */
	    case PT_MILLISECOND:
	    case PT_HOUR:
	    case PT_SECOND:
	    case PT_MINUTE:
	      if (!PT_IS_COUNTER_TYPE (arg2_type))
		{		// cast to int type for arg2
		  if (pt_coerce_expression_argument (parser, arg2, &arg2, PT_TYPE_BIGINT, NULL) != NO_ERROR)
		    {
		      node->type_enum = PT_TYPE_NONE;
		      goto error;
		    }
		  node->info.expr.arg2 = arg2;
		}
	      break;

	    case PT_YEAR_MONTH:
	      type_date_flag = true;
	      [[fallthrough]];	/* fallthrough */
	    default:
	      if (!PT_IS_CHAR_STRING_TYPE (arg2_type))
		{		// cast to char type for arg2
		  if (pt_coerce_expression_argument (parser, arg2, &arg2, PT_TYPE_CHAR, NULL) != NO_ERROR)
		    {
		      node->type_enum = PT_TYPE_NONE;
		      goto error;
		    }
		  node->info.expr.arg2 = arg2;
		}
	      break;
	    }


	  if (arg1_type == PT_TYPE_DATETIMETZ || arg1_type == PT_TYPE_TIMESTAMPTZ)
	    {
	      node->type_enum = PT_TYPE_DATETIMETZ;
	    }
	  else if (arg1_type == PT_TYPE_DATETIMELTZ || arg1_type == PT_TYPE_TIMESTAMPLTZ)
	    {
	      node->type_enum = PT_TYPE_DATETIMELTZ;
	    }
	  else if (arg1_type == PT_TYPE_DATETIME || arg1_type == PT_TYPE_TIMESTAMP)
	    {
	      node->type_enum = PT_TYPE_DATETIME;
	    }
	  else if (arg1_type == PT_TYPE_DATE)
	    {
	      if (type_date_flag)
		{
		  node->type_enum = PT_TYPE_DATE;
		}
	      else
		{
		  node->type_enum = PT_TYPE_DATETIME;
		}
	    }
	  else
	    {
	      node->type_enum = PT_TYPE_VARCHAR;
	      common_type = node->type_enum;
	    }
	}
      else if (arg1_type == PT_TYPE_NULL || arg2_type == PT_TYPE_NULL)
	{
	  node->type_enum = PT_TYPE_NULL;
	}
      else
	{
	  /* if we got here, we have a type incompatibility; however, if one of the arguments is of type MAYBE, the
	   * error will not be caught. NOTE: see label 'error' at end of function */
	  if (arg1 && arg1->type_enum == PT_TYPE_MAYBE)
	    {
	      arg1 = NULL;
	    }

	  if (arg2 && arg2->type_enum == PT_TYPE_MAYBE)
	    {
	      arg2 = NULL;
	    }

	  if (arg3 && arg3->type_enum == PT_TYPE_MAYBE)
	    {
	      arg3 = NULL;
	    }

	  /* set type to NONE so error message is shown */
	  node->type_enum = PT_TYPE_NONE;
	}
      break;
    case PT_CAST:
      cast_type = node->info.expr.cast_type;

      if (PT_EXPR_INFO_IS_FLAGED (node, PT_EXPR_INFO_CAST_COLL_MODIFIER) && cast_type == NULL)
	{
	  if (arg1->type_enum == PT_TYPE_ENUMERATION)
	    {
	      LANG_COLLATION *lc;

	      lc = lang_get_collation (PT_GET_COLLATION_MODIFIER (node));

	      /* silently rewrite the COLLATE modifier into full CAST: CAST (ENUM as STRING) */
	      cast_type = pt_make_prim_data_type (parser, PT_TYPE_VARCHAR);
	      cast_type->info.data_type.collation_id = PT_GET_COLLATION_MODIFIER (node);
	      cast_type->info.data_type.units = lc->codeset;
	    }
	  else
	    {
	      /* cast_type should be the same as arg1 type */
	      cast_type = parser_copy_tree (parser, arg1->data_type);
	    }

	  /* for HV argument, attempt to resolve using the expected domain of expression's node or arg1 node */
	  if (cast_type == NULL && node->expected_domain != NULL
	      && TP_TYPE_HAS_COLLATION (TP_DOMAIN_TYPE (node->expected_domain)))
	    {
	      cast_type = pt_domain_to_data_type (parser, node->expected_domain);
	    }

	  if (cast_type == NULL && arg1->expected_domain != NULL
	      && TP_TYPE_HAS_COLLATION (TP_DOMAIN_TYPE (arg1->expected_domain)))
	    {
	      /* create data type from expected domain */
	      cast_type = pt_domain_to_data_type (parser, arg1->expected_domain);
	    }

	  if (cast_type != NULL)
	    {
	      node->info.expr.cast_type = cast_type;
	      cast_type->info.data_type.collation_id = PT_GET_COLLATION_MODIFIER (node);
	    }
	}

      if (cast_type && pt_check_cast_op (parser, node))
	{
	  node->type_enum = cast_type->type_enum;
	  if (pt_is_set_type (cast_type))
	    {
	      /* use canonical set data type */
	      node->data_type = parser_copy_tree_list (parser, cast_type->data_type);
	    }
	  else if (PT_IS_COMPLEX_TYPE (cast_type->type_enum))
	    {
	      node->data_type = parser_copy_tree_list (parser, cast_type);
	    }

	  /* TODO : this requires a generic fix: maybe 'arg1_hv' should never be set to arg1->info.expr.arg1; arg1 may
	   * not be necessarily a HV node, but arg1_hv may be a direct link to argument of arg1 (in case arg1 is an
	   * expression with unary operator)- see code at beginning of function when arguments are checked; for now,
	   * this fix is enough for PT_CAST ( PT_UNARY_MINUS (.. ) */
	  if (arg1_hv && arg1_type == PT_TYPE_MAYBE && arg1->node_type == PT_HOST_VAR)
	    {
	      d = pt_node_to_db_domain (parser, node, NULL);
	      d = tp_domain_cache (d);
	      SET_EXPECTED_DOMAIN (arg1, d);
	      pt_preset_hostvar (parser, arg1);
	    }
	}
      else
	{
	  node->type_enum = PT_TYPE_NONE;
	}
      break;

    case PT_DECODE:
    case PT_CASE:
      if (arg3_hv && pt_coerce_value (parser, arg3, arg3, PT_TYPE_LOGICAL, NULL) != NO_ERROR)
	{
	  node->type_enum = PT_TYPE_NONE;
	  break;
	}

      if (arg3_type != PT_TYPE_NA && arg3_type != PT_TYPE_NULL && arg3_type != PT_TYPE_LOGICAL
	  && arg3_type != PT_TYPE_MAYBE)
	{
	  PT_ERRORm (parser, arg3, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_WANT_LOGICAL_CASE_COND);
	  return node;
	}

      arg3 = NULL;
      common_type = node->info.expr.recursive_type;
      if (common_type == PT_TYPE_NONE)
	{
	  common_type = pt_common_type_op (arg1_type, op, arg2_type);
	}
      if (common_type == PT_TYPE_NONE)
	{
	  node->type_enum = PT_TYPE_NONE;
	  break;
	}

      if (common_type == PT_TYPE_MAYBE && arg1_type != PT_TYPE_NULL && arg2_type != PT_TYPE_NULL)
	{
	  common_type = (arg1_type == PT_TYPE_MAYBE) ? arg2_type : arg1_type;
	}

      if (common_type == PT_TYPE_MAYBE)
	{
	  /* both args are MAYBE, default to VARCHAR */
	  common_type = PT_TYPE_VARCHAR;
	}

      if (PT_IS_COLLECTION_TYPE (common_type))
	{
	  /* we're not casting collections */
	  pt_propagate_types (parser, node, arg1->data_type, arg2->data_type);
	  node->type_enum = common_type;
	  break;
	}
      node->type_enum = common_type;
      if (arg1_type != common_type && arg1_type != PT_TYPE_NULL)
	{
	  /* cast arg1_type to common type */
	  if (pt_coerce_expression_argument (parser, node, &arg1, common_type, NULL) != NO_ERROR)
	    {
	      node->type_enum = PT_TYPE_NONE;
	      goto error;
	    }
	  node->info.expr.arg1 = arg1;
	}

      if (arg2_type != common_type)
	{
	  /* arg2 is a case list, we need to walk it and cast all arguments */
	  if (pt_coerce_continued_case (parser, node, common_type) != NO_ERROR)
	    {
	      /* abandon implicit casting and return error */
	      node->type_enum = PT_TYPE_NONE;
	      goto error;
	    }
	  /* re-read arg2 to include the wrapped cast, as arg1 is above */
	  arg2 = node->info.expr.arg2;
	}
      break;

    case PT_PATH_EXPR_SET:
      /* temporary setting with the first element */
      node->type_enum = node->info.expr.arg1->type_enum;
      break;

    default:
      node->type_enum = PT_TYPE_NONE;
      break;
    }

  if (PT_IS_PARAMETERIZED_TYPE (common_type)
      && pt_upd_domain_info (parser, (op == PT_IF) ? arg3 : arg1, arg2, op, common_type, node) != NO_ERROR)
    {
      node->type_enum = PT_TYPE_NONE;
    }

cannot_use_signature:
  if (expr != NULL)
    {
      expr = pt_wrap_expr_w_exp_dom_cast (parser, expr);
      node = expr;
      expr = NULL;
    }

error:
  if (node->type_enum == PT_TYPE_NONE)
    {
      if ((arg1 && arg1->type_enum == PT_TYPE_MAYBE) || (arg2 && arg2->type_enum == PT_TYPE_MAYBE)
	  || (arg3 && arg3->type_enum == PT_TYPE_MAYBE))
	{
	  node->type_enum = PT_TYPE_MAYBE;
	}
    }

  if (check_expr_coll && node->type_enum != PT_TYPE_NONE)
    {
      if (pt_check_expr_collation (parser, &node) != NO_ERROR)
	{
	  node->type_enum = PT_TYPE_NONE;
	  return node;
	}
    }

  if (node->type_enum == PT_TYPE_NONE)
    {
      if (!pt_has_error (parser))
	{
	  if (arg2 && arg3)
	    {
	      assert (arg1 != NULL);
	      PT_ERRORmf4 (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_OP_NOT_DEFINED_ON_3,
			   pt_show_binopcode (op), pt_show_type_enum (arg1->type_enum),
			   pt_show_type_enum (arg2->type_enum), pt_show_type_enum (arg3->type_enum));
	    }
	  else if (arg2)
	    {
	      assert (arg1 != NULL);
	      PT_ERRORmf3 (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_OP_NOT_DEFINED_ON,
			   pt_show_binopcode (op), pt_show_type_enum (arg1->type_enum),
			   pt_show_type_enum (arg2->type_enum));
	    }
	  else if (arg1)
	    {
	      PT_ERRORmf2 (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_OP_NOT_DEFINED_ON_1,
			   pt_show_binopcode (op), pt_show_type_enum (arg1->type_enum));
	    }
	  else
	    {
	      PT_ERRORmf2 (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_OP_NOT_DEFINED_ON_1,
			   pt_show_binopcode (op), pt_show_type_enum (PT_TYPE_NONE));
	    }
	}
    }

  return node;
}

/*
 * pt_eval_opt_type () -
 *   return:
 *   parser(in):
 *   node(in/out):
 */
static PT_NODE *
pt_eval_opt_type (PARSER_CONTEXT * parser, PT_NODE * node)
{
  PT_MISC_TYPE option;
  PT_NODE *arg1, *arg2;

  switch (node->node_type)
    {
    case PT_GET_OPT_LVL:
      option = node->info.get_opt_lvl.option;
      if (option == PT_OPT_COST)
	{
	  arg1 = node->info.get_opt_lvl.args;
	  if (PT_IS_CHAR_STRING_TYPE (arg1->type_enum))
	    {
	      node->type_enum = PT_TYPE_VARCHAR;
	    }
	  else
	    {
	      PT_ERRORmf (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_WANT_TYPE,
			  pt_show_type_enum (PT_TYPE_CHAR));
	      node->type_enum = PT_TYPE_NONE;
	      node = NULL;
	    }
	}
      else
	{
	  node->type_enum = PT_TYPE_INTEGER;
	}
      break;

    case PT_SET_OPT_LVL:
      node->type_enum = PT_TYPE_NONE;
      option = node->info.set_opt_lvl.option;
      arg1 = node->info.set_opt_lvl.val;

      switch (option)
	{
	case PT_OPT_LVL:
	  if (arg1->type_enum != PT_TYPE_INTEGER)
	    {
	      PT_ERRORmf (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_WANT_TYPE,
			  pt_show_type_enum (PT_TYPE_INTEGER));
	      node = NULL;
	    }
	  break;

	case PT_OPT_COST:
	  arg2 = arg1->next;
	  if (!PT_IS_CHAR_STRING_TYPE (arg1->type_enum) || !PT_IS_CHAR_STRING_TYPE (arg2->type_enum))
	    {
	      PT_ERRORmf (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_WANT_TYPE,
			  pt_show_type_enum (PT_TYPE_CHAR));
	      node = NULL;
	    }
	  break;

	default:
	  break;
	}
      break;

    default:
      break;
    }

  return node;
}

/*
 * pt_common_type () -
 *   return: returns the type into which these two types can be coerced
 *           or PT_TYPE_NONE if no such type exists
 *   arg1_type(in): a data type
 *   arg2_type(in): a data type
 */

PT_TYPE_ENUM
pt_common_type (PT_TYPE_ENUM arg1_type, PT_TYPE_ENUM arg2_type)
{
  PT_TYPE_ENUM common_type = PT_TYPE_NONE;

  if (arg1_type == arg2_type)
    {
      if (arg1_type == PT_TYPE_ENUMERATION)
	{
	  /* The common type between two ENUMs is string */
	  common_type = PT_TYPE_VARCHAR;
	}
      else
	{
	  common_type = arg1_type;
	}
    }
  else if ((PT_IS_NUMERIC_TYPE (arg1_type) && PT_IS_STRING_TYPE (arg2_type))
	   || (PT_IS_NUMERIC_TYPE (arg2_type) && PT_IS_STRING_TYPE (arg1_type)))
    {
      common_type = PT_TYPE_DOUBLE;
    }
  else if ((PT_IS_STRING_TYPE (arg1_type) && arg2_type == PT_TYPE_JSON)
	   || (arg1_type == PT_TYPE_JSON && PT_IS_STRING_TYPE (arg2_type)))
    {
      common_type = PT_TYPE_VARCHAR;
    }
  else if ((PT_IS_NUMERIC_TYPE (arg1_type) && arg2_type == PT_TYPE_MAYBE)
	   || (PT_IS_NUMERIC_TYPE (arg2_type) && arg1_type == PT_TYPE_MAYBE))
    {
      common_type = PT_TYPE_DOUBLE;
    }
  else
    {
      switch (arg1_type)
	{
	case PT_TYPE_DOUBLE:
	  switch (arg2_type)
	    {
	    case PT_TYPE_SMALLINT:
	    case PT_TYPE_INTEGER:
	    case PT_TYPE_BIGINT:
	    case PT_TYPE_FLOAT:
	    case PT_TYPE_DOUBLE:
	    case PT_TYPE_NUMERIC:
	    case PT_TYPE_LOGICAL:
	    case PT_TYPE_ENUMERATION:
	      common_type = PT_TYPE_DOUBLE;
	      break;
	    case PT_TYPE_MONETARY:
	      common_type = PT_TYPE_MONETARY;
	      break;
	    default:
	      /* badly formed expression */
	      common_type = PT_TYPE_NONE;
	      break;
	    }
	  break;

	case PT_TYPE_NUMERIC:
	  switch (arg2_type)
	    {
	    case PT_TYPE_NUMERIC:
	    case PT_TYPE_SMALLINT:
	    case PT_TYPE_INTEGER:
	    case PT_TYPE_BIGINT:
	    case PT_TYPE_LOGICAL:
	    case PT_TYPE_ENUMERATION:
	      common_type = PT_TYPE_NUMERIC;
	      break;
	    case PT_TYPE_FLOAT:
	    case PT_TYPE_DOUBLE:
	      common_type = PT_TYPE_DOUBLE;
	      break;
	    case PT_TYPE_MONETARY:
	      common_type = PT_TYPE_MONETARY;
	      break;
	    default:
	      common_type = PT_TYPE_NONE;
	      break;
	    }
	  break;

	case PT_TYPE_FLOAT:
	  switch (arg2_type)
	    {
	    case PT_TYPE_SMALLINT:
	    case PT_TYPE_INTEGER:
	    case PT_TYPE_BIGINT:
	    case PT_TYPE_FLOAT:
	    case PT_TYPE_LOGICAL:
	    case PT_TYPE_ENUMERATION:
	      common_type = PT_TYPE_FLOAT;
	      break;
	    case PT_TYPE_DOUBLE:
	    case PT_TYPE_NUMERIC:
	      common_type = PT_TYPE_DOUBLE;
	      break;
	    case PT_TYPE_MONETARY:
	      common_type = PT_TYPE_MONETARY;
	      break;
	    default:
	      common_type = PT_TYPE_NONE;
	      break;
	    }
	  break;

	case PT_TYPE_INTEGER:
	  switch (arg2_type)
	    {
	    case PT_TYPE_SMALLINT:
	    case PT_TYPE_INTEGER:
	    case PT_TYPE_LOGICAL:
	    case PT_TYPE_ENUMERATION:
	      common_type = PT_TYPE_INTEGER;
	      break;
	    case PT_TYPE_BIGINT:
	    case PT_TYPE_FLOAT:
	    case PT_TYPE_DOUBLE:
	    case PT_TYPE_DATE:
	    case PT_TYPE_MONETARY:
	    case PT_TYPE_TIMESTAMP:
	    case PT_TYPE_TIMESTAMPLTZ:
	    case PT_TYPE_TIMESTAMPTZ:
	    case PT_TYPE_DATETIME:
	    case PT_TYPE_DATETIMELTZ:
	    case PT_TYPE_DATETIMETZ:
	    case PT_TYPE_TIME:
	    case PT_TYPE_NUMERIC:
	      common_type = arg2_type;
	      break;
	    default:
	      common_type = PT_TYPE_NONE;
	      break;
	    }
	  break;

	case PT_TYPE_SMALLINT:
	  switch (arg2_type)
	    {
	    case PT_TYPE_SMALLINT:
	    case PT_TYPE_LOGICAL:
	    case PT_TYPE_ENUMERATION:
	      common_type = PT_TYPE_SMALLINT;
	      break;
	    case PT_TYPE_INTEGER:
	    case PT_TYPE_BIGINT:
	    case PT_TYPE_FLOAT:
	    case PT_TYPE_DOUBLE:
	    case PT_TYPE_DATE:
	    case PT_TYPE_MONETARY:
	    case PT_TYPE_TIMESTAMP:
	    case PT_TYPE_TIMESTAMPLTZ:
	    case PT_TYPE_TIMESTAMPTZ:
	    case PT_TYPE_DATETIME:
	    case PT_TYPE_DATETIMELTZ:
	    case PT_TYPE_DATETIMETZ:
	    case PT_TYPE_TIME:
	    case PT_TYPE_NUMERIC:
	      common_type = arg2_type;
	      break;
	    default:
	      common_type = PT_TYPE_NONE;
	      break;
	    }
	  break;

	case PT_TYPE_BIGINT:
	  switch (arg2_type)
	    {
	    case PT_TYPE_SMALLINT:
	    case PT_TYPE_INTEGER:
	    case PT_TYPE_BIGINT:
	    case PT_TYPE_LOGICAL:
	    case PT_TYPE_ENUMERATION:
	      common_type = PT_TYPE_BIGINT;
	      break;
	    case PT_TYPE_FLOAT:
	      common_type = PT_TYPE_FLOAT;
	      break;
	    case PT_TYPE_DOUBLE:
	      common_type = PT_TYPE_DOUBLE;
	      break;
	    case PT_TYPE_DATE:
	    case PT_TYPE_MONETARY:
	    case PT_TYPE_TIMESTAMP:
	    case PT_TYPE_TIMESTAMPLTZ:
	    case PT_TYPE_TIMESTAMPTZ:
	    case PT_TYPE_DATETIME:
	    case PT_TYPE_DATETIMELTZ:
	    case PT_TYPE_DATETIMETZ:
	    case PT_TYPE_TIME:
	    case PT_TYPE_NUMERIC:
	      common_type = arg2_type;
	      break;
	    default:
	      common_type = PT_TYPE_NONE;
	      break;
	    }
	  break;

	case PT_TYPE_MONETARY:
	  switch (arg2_type)
	    {
	    case PT_TYPE_MONETARY:
	    case PT_TYPE_SMALLINT:
	    case PT_TYPE_INTEGER:
	    case PT_TYPE_BIGINT:
	    case PT_TYPE_FLOAT:
	    case PT_TYPE_DOUBLE:
	    case PT_TYPE_NUMERIC:
	    case PT_TYPE_LOGICAL:
	    case PT_TYPE_ENUMERATION:
	      common_type = PT_TYPE_MONETARY;
	      break;
	    default:
	      common_type = PT_TYPE_NONE;
	      break;
	    }
	  break;

	case PT_TYPE_DATETIME:
	  switch (arg2_type)
	    {
	    case PT_TYPE_SMALLINT:
	    case PT_TYPE_INTEGER:
	    case PT_TYPE_BIGINT:
	    case PT_TYPE_CHAR:
	    case PT_TYPE_VARCHAR:
	    case PT_TYPE_ENUMERATION:
	    case PT_TYPE_DATETIME:
	    case PT_TYPE_TIMESTAMP:
	    case PT_TYPE_DATE:
	      common_type = PT_TYPE_DATETIME;
	      break;
	    case PT_TYPE_TIMESTAMPLTZ:
	    case PT_TYPE_DATETIMELTZ:
	      common_type = PT_TYPE_DATETIMELTZ;
	      break;
	    case PT_TYPE_TIMESTAMPTZ:
	    case PT_TYPE_DATETIMETZ:
	      common_type = PT_TYPE_DATETIMETZ;
	      break;
	    default:
	      common_type = PT_TYPE_NONE;
	      break;
	    }
	  break;

	case PT_TYPE_DATETIMELTZ:
	  switch (arg2_type)
	    {
	    case PT_TYPE_SMALLINT:
	    case PT_TYPE_INTEGER:
	    case PT_TYPE_BIGINT:
	    case PT_TYPE_CHAR:
	    case PT_TYPE_VARCHAR:
	    case PT_TYPE_ENUMERATION:
	    case PT_TYPE_DATETIME:
	    case PT_TYPE_TIMESTAMP:
	    case PT_TYPE_DATE:
	    case PT_TYPE_TIMESTAMPLTZ:
	    case PT_TYPE_DATETIMELTZ:
	      common_type = PT_TYPE_DATETIMELTZ;
	      break;
	    case PT_TYPE_TIMESTAMPTZ:
	    case PT_TYPE_DATETIMETZ:
	      common_type = PT_TYPE_DATETIMETZ;
	      break;
	    default:
	      common_type = PT_TYPE_NONE;
	      break;
	    }
	  break;

	case PT_TYPE_DATETIMETZ:
	  switch (arg2_type)
	    {
	    case PT_TYPE_SMALLINT:
	    case PT_TYPE_INTEGER:
	    case PT_TYPE_BIGINT:
	    case PT_TYPE_CHAR:
	    case PT_TYPE_VARCHAR:
	    case PT_TYPE_ENUMERATION:
	    case PT_TYPE_DATETIME:
	    case PT_TYPE_DATETIMELTZ:
	    case PT_TYPE_TIMESTAMP:
	    case PT_TYPE_TIMESTAMPLTZ:
	    case PT_TYPE_TIMESTAMPTZ:
	    case PT_TYPE_DATE:
	      common_type = PT_TYPE_DATETIMETZ;
	      break;

	    default:
	      common_type = PT_TYPE_NONE;
	      break;
	    }
	  break;

	case PT_TYPE_TIMESTAMP:
	  switch (arg2_type)
	    {
	    case PT_TYPE_SMALLINT:
	    case PT_TYPE_INTEGER:
	    case PT_TYPE_BIGINT:
	      if (prm_get_integer_value (PRM_ID_COMPAT_MODE) != COMPAT_MYSQL)
		{
		  common_type = PT_TYPE_TIMESTAMP;
		}
	      else
		{
		  common_type = PT_TYPE_BIGINT;
		}
	      break;

	    case PT_TYPE_CHAR:
	    case PT_TYPE_VARCHAR:
	    case PT_TYPE_ENUMERATION:
	    case PT_TYPE_TIMESTAMP:
	    case PT_TYPE_DATE:
	      common_type = PT_TYPE_TIMESTAMP;
	      break;
	    case PT_TYPE_DATETIME:
	    case PT_TYPE_DATETIMELTZ:
	    case PT_TYPE_DATETIMETZ:
	    case PT_TYPE_TIMESTAMPLTZ:
	    case PT_TYPE_TIMESTAMPTZ:
	      common_type = arg2_type;
	      break;
	    default:
	      common_type = PT_TYPE_NONE;
	      break;
	    }
	  break;

	case PT_TYPE_TIMESTAMPLTZ:
	  switch (arg2_type)
	    {
	    case PT_TYPE_SMALLINT:
	    case PT_TYPE_INTEGER:
	    case PT_TYPE_BIGINT:
	      if (prm_get_integer_value (PRM_ID_COMPAT_MODE) != COMPAT_MYSQL)
		{
		  common_type = PT_TYPE_TIMESTAMPLTZ;
		}
	      else
		{
		  common_type = PT_TYPE_BIGINT;
		}
	      break;

	    case PT_TYPE_CHAR:
	    case PT_TYPE_VARCHAR:
	    case PT_TYPE_ENUMERATION:
	    case PT_TYPE_TIMESTAMP:
	    case PT_TYPE_DATE:
	      common_type = PT_TYPE_TIMESTAMPLTZ;
	      break;
	    case PT_TYPE_DATETIME:
	    case PT_TYPE_DATETIMELTZ:
	      common_type = PT_TYPE_DATETIMELTZ;
	      break;
	    case PT_TYPE_DATETIMETZ:
	    case PT_TYPE_TIMESTAMPLTZ:
	    case PT_TYPE_TIMESTAMPTZ:
	      common_type = arg2_type;
	      break;
	    default:
	      common_type = PT_TYPE_NONE;
	      break;
	    }
	  break;

	case PT_TYPE_TIMESTAMPTZ:
	  switch (arg2_type)
	    {
	    case PT_TYPE_SMALLINT:
	    case PT_TYPE_INTEGER:
	    case PT_TYPE_BIGINT:
	      if (prm_get_integer_value (PRM_ID_COMPAT_MODE) != COMPAT_MYSQL)
		{
		  common_type = PT_TYPE_TIMESTAMPTZ;
		}
	      else
		{
		  common_type = PT_TYPE_BIGINT;
		}
	      break;

	    case PT_TYPE_CHAR:
	    case PT_TYPE_VARCHAR:
	    case PT_TYPE_ENUMERATION:
	    case PT_TYPE_TIMESTAMP:
	    case PT_TYPE_TIMESTAMPLTZ:
	    case PT_TYPE_TIMESTAMPTZ:
	    case PT_TYPE_DATE:
	      common_type = PT_TYPE_TIMESTAMPTZ;
	      break;
	    case PT_TYPE_DATETIME:
	    case PT_TYPE_DATETIMELTZ:
	    case PT_TYPE_DATETIMETZ:
	      common_type = PT_TYPE_DATETIMETZ;
	      break;
	    default:
	      common_type = PT_TYPE_NONE;
	      break;
	    }
	  break;

	case PT_TYPE_TIME:
	  switch (arg2_type)
	    {
	    case PT_TYPE_SMALLINT:
	    case PT_TYPE_INTEGER:
	    case PT_TYPE_BIGINT:
	      if (prm_get_integer_value (PRM_ID_COMPAT_MODE) != COMPAT_MYSQL)
		{
		  common_type = PT_TYPE_TIME;
		}
	      else
		{
		  common_type = arg2_type;
		}
	      break;
	    case PT_TYPE_CHAR:
	    case PT_TYPE_VARCHAR:
	    case PT_TYPE_ENUMERATION:
	    case PT_TYPE_TIME:
	      common_type = PT_TYPE_TIME;
	      break;
	    default:
	      common_type = PT_TYPE_NONE;
	      break;
	    }
	  break;

	case PT_TYPE_DATE:
	  switch (arg2_type)
	    {
	    case PT_TYPE_SMALLINT:
	    case PT_TYPE_INTEGER:
	    case PT_TYPE_BIGINT:
	      if (prm_get_integer_value (PRM_ID_COMPAT_MODE) != COMPAT_MYSQL)
		{
		  common_type = PT_TYPE_DATE;
		}
	      else
		{
		  common_type = arg2_type;
		}
	      break;

	    case PT_TYPE_VARCHAR:
	    case PT_TYPE_CHAR:
	    case PT_TYPE_ENUMERATION:
	    case PT_TYPE_DATE:
	      common_type = PT_TYPE_DATE;
	      break;
	    case PT_TYPE_TIMESTAMP:
	    case PT_TYPE_TIMESTAMPLTZ:
	    case PT_TYPE_TIMESTAMPTZ:
	    case PT_TYPE_DATETIME:
	    case PT_TYPE_DATETIMELTZ:
	    case PT_TYPE_DATETIMETZ:
	      common_type = arg2_type;
	      break;

	    default:
	      common_type = PT_TYPE_NONE;
	      break;
	    }
	  break;
	case PT_TYPE_CHAR:
	  switch (arg2_type)
	    {
	    case PT_TYPE_DATE:
	    case PT_TYPE_TIME:
	    case PT_TYPE_TIMESTAMP:
	    case PT_TYPE_TIMESTAMPLTZ:
	    case PT_TYPE_TIMESTAMPTZ:
	    case PT_TYPE_DATETIME:
	    case PT_TYPE_DATETIMELTZ:
	    case PT_TYPE_DATETIMETZ:
	    case PT_TYPE_VARCHAR:
	    case PT_TYPE_CHAR:
	      common_type = arg2_type;
	      break;
	    case PT_TYPE_ENUMERATION:
	      common_type = PT_TYPE_VARCHAR;
	      break;
	    default:
	      common_type = PT_TYPE_NONE;
	      break;
	    }
	  break;

	case PT_TYPE_VARCHAR:
	  switch (arg2_type)
	    {
	    case PT_TYPE_DATE:
	    case PT_TYPE_TIME:
	    case PT_TYPE_TIMESTAMP:
	    case PT_TYPE_TIMESTAMPLTZ:
	    case PT_TYPE_TIMESTAMPTZ:
	    case PT_TYPE_DATETIME:
	    case PT_TYPE_DATETIMELTZ:
	    case PT_TYPE_DATETIMETZ:
	    case PT_TYPE_VARCHAR:
	      common_type = arg2_type;
	      break;
	    case PT_TYPE_CHAR:
	    case PT_TYPE_ENUMERATION:
	      common_type = PT_TYPE_VARCHAR;
	      break;
	    default:
	      common_type = PT_TYPE_NONE;
	      break;
	    }
	  break;

	case PT_TYPE_VARBIT:
	  switch (arg2_type)
	    {
	    case PT_TYPE_VARBIT:
	    case PT_TYPE_BIT:
	      common_type = PT_TYPE_VARBIT;
	      break;
	    default:
	      common_type = PT_TYPE_NONE;
	      break;
	    }
	  break;

	case PT_TYPE_BIT:
	  switch (arg2_type)
	    {
	    case PT_TYPE_BIT:
	      common_type = PT_TYPE_BIT;
	      break;
	    case PT_TYPE_VARBIT:
	      common_type = PT_TYPE_VARBIT;
	      break;
	    default:
	      common_type = PT_TYPE_NONE;
	      break;
	    }
	  break;

	case PT_TYPE_OBJECT:
	  switch (arg2_type)
	    {
	    case PT_TYPE_OBJECT:
	      common_type = PT_TYPE_OBJECT;
	      break;
	    default:
	      common_type = PT_TYPE_NONE;
	      break;
	    }
	  break;

	case PT_TYPE_SET:
	case PT_TYPE_MULTISET:
	case PT_TYPE_SEQUENCE:
	  switch (arg2_type)
	    {
	    case PT_TYPE_SET:
	    case PT_TYPE_MULTISET:
	    case PT_TYPE_SEQUENCE:
	      common_type = PT_TYPE_MULTISET;
	      break;
	    default:
	      common_type = PT_TYPE_NONE;
	      break;
	    }
	  break;

	case PT_TYPE_LOGICAL:
	  switch (arg2_type)
	    {
	    case PT_TYPE_LOGICAL:
	      common_type = PT_TYPE_LOGICAL;
	      break;
	    case PT_TYPE_DOUBLE:
	      common_type = PT_TYPE_DOUBLE;
	      break;
	    case PT_TYPE_NUMERIC:
	      common_type = PT_TYPE_NUMERIC;
	      break;
	    case PT_TYPE_FLOAT:
	      common_type = PT_TYPE_FLOAT;
	      break;
	    case PT_TYPE_INTEGER:
	      common_type = PT_TYPE_INTEGER;
	      break;
	    case PT_TYPE_SMALLINT:
	      common_type = PT_TYPE_SMALLINT;
	      break;
	    case PT_TYPE_BIGINT:
	      common_type = PT_TYPE_BIGINT;
	      break;
	    case PT_TYPE_MONETARY:
	      common_type = PT_TYPE_MONETARY;
	      break;
	    default:
	      common_type = PT_TYPE_NONE;
	      break;
	    }
	  break;

	case PT_TYPE_ENUMERATION:
	  switch (arg2_type)
	    {
	    case PT_TYPE_SMALLINT:
	    case PT_TYPE_INTEGER:
	    case PT_TYPE_FLOAT:
	    case PT_TYPE_BIGINT:
	    case PT_TYPE_NUMERIC:
	    case PT_TYPE_DOUBLE:
	    case PT_TYPE_MONETARY:
	    case PT_TYPE_VARCHAR:
	    case PT_TYPE_ENUMERATION:
	      common_type = arg2_type;
	      break;
	    case PT_TYPE_CHAR:
	      common_type = PT_TYPE_VARCHAR;
	      break;
	    default:
	      common_type = pt_common_type (PT_TYPE_VARCHAR, arg2_type);
	      break;
	    }
	  break;

	case PT_TYPE_CLOB:
	  common_type = PT_TYPE_NONE;
	  break;

	case PT_TYPE_BLOB:
	  common_type = PT_TYPE_NONE;
	  break;

	default:
	  common_type = PT_TYPE_NONE;
	  break;
	}
    }

  if (common_type == PT_TYPE_NONE)
    {
      if (arg1_type == PT_TYPE_MAYBE || arg2_type == PT_TYPE_MAYBE)
	{
	  common_type = PT_TYPE_MAYBE;
	}
      else if (arg1_type == PT_TYPE_NA || arg1_type == PT_TYPE_NULL)
	{
	  common_type = arg2_type;
	}
      else if (arg2_type == PT_TYPE_NA || arg2_type == PT_TYPE_NULL)
	{
	  common_type = arg1_type;
	}
    }

  return common_type;
}

/*
 * pt_common_type_op () - return the result type of t1 op t2
 *   return: returns the result type of t1 op t2
 *           or PT_TYPE_NONE if no such type exists
 *   t1(in): a data type
 *   op(in): a binary operator
 *   t2(in): a data type
 */

static PT_TYPE_ENUM
pt_common_type_op (PT_TYPE_ENUM t1, PT_OP_TYPE op, PT_TYPE_ENUM t2)
{
  PT_TYPE_ENUM result_type;

  /* it should not be static because the parameter could be changed without broker restart */
  bool oracle_compat_number = prm_get_bool_value (PRM_ID_ORACLE_COMPAT_NUMBER_BEHAVIOR);

  if (pt_is_op_hv_late_bind (op) && (t1 == PT_TYPE_MAYBE || t2 == PT_TYPE_MAYBE))
    {
      result_type = PT_TYPE_MAYBE;
    }
  else
    {
      result_type = pt_common_type (t1, t2);
    }

  switch (op)
    {
    case PT_DIVIDE:
      if (oracle_compat_number && PT_IS_DISCRETE_NUMBER_TYPE (t1) && PT_IS_DISCRETE_NUMBER_TYPE (t2))
	{
	  result_type = PT_TYPE_NUMERIC;
	}
      break;
    case PT_MINUS:
    case PT_TIMES:
      if (result_type == PT_TYPE_SEQUENCE)
	{
	  result_type = PT_TYPE_MULTISET;
	}
      else if ((PT_IS_STRING_TYPE (t1) && PT_IS_NUMERIC_TYPE (t2))
	       || (PT_IS_NUMERIC_TYPE (t1) && PT_IS_STRING_TYPE (t2)))
	{
	  /* + and - have their own way of handling this situation */
	  return PT_TYPE_NONE;
	}
      break;
    case PT_SUPERSET:
    case PT_SUPERSETEQ:
    case PT_SUBSET:
    case PT_SUBSETEQ:
      if (result_type == PT_TYPE_SEQUENCE)
	{
	  result_type = PT_TYPE_NONE;
	}
      break;
    case PT_IFNULL:
      if (result_type == PT_TYPE_MAYBE)
	{
	  result_type = PT_TYPE_VARCHAR;
	}
      break;
    case PT_COALESCE:
      if (t1 == PT_TYPE_MAYBE)
	{
	  if (t2 == PT_TYPE_MAYBE || t2 == PT_TYPE_NULL)
	    {
	      result_type = PT_TYPE_MAYBE;
	    }
	  else
	    {
	      result_type = t2;
	    }
	}
      else if (t2 == PT_TYPE_MAYBE)
	{
	  if (t1 == PT_TYPE_MAYBE || t1 == PT_TYPE_NULL)
	    {
	      result_type = PT_TYPE_MAYBE;
	    }
	  else
	    {
	      result_type = t1;
	    }
	}
      else if (PT_IS_DATE_TIME_TYPE (result_type) && (t1 != t2))
	{
	  if (PT_IS_DATE_TIME_TYPE (t1))
	    {
	      result_type = (PT_IS_DATE_TIME_TYPE (t2)) ? PT_TYPE_DATETIME : t1;
	    }
	  else if (PT_IS_DATE_TIME_TYPE (t2))
	    {
	      result_type = (PT_IS_DATE_TIME_TYPE (t1)) ? PT_TYPE_DATETIME : t2;
	    }
	}
      break;
    case PT_IS_IN:
    case PT_IS_NOT_IN:
      if (result_type == PT_TYPE_MAYBE)
	{
	  if (t1 != PT_TYPE_MAYBE)
	    {
	      result_type = t1;
	    }
	  else if (t2 != PT_TYPE_MAYBE)
	    {
	      result_type = t2;
	    }
	}
      break;
    default:
      break;
    }
  /*
   * true + true must not be logical.
   * Same goes for true*true, (i or j)+(i and j) etc.
   * Basic rule: if both operands are logical but the operation is not logical,
   * then the resulting type MUST be integer. Otherwise strange things happen
   * while generating xasl: predicate expressions with wrong operators.
   */
  if (result_type == PT_TYPE_LOGICAL && !pt_is_operator_logical (op))
    {
      result_type = PT_TYPE_INTEGER;
    }

  if (pt_is_comp_op (op) && ((PT_IS_NUMERIC_TYPE (t1) && t2 == PT_TYPE_JSON)
			     || (t1 == PT_TYPE_JSON && PT_IS_NUMERIC_TYPE (t2))))
    {
      result_type = PT_TYPE_JSON;
    }

  return result_type;
}


/*
 * pt_upd_domain_info () - preparing a node for a binary operation
 * 			   involving a parameterized type
 *   return: NO_ERROR on success, non-zero for ERROR
 *   parser(in):
 *   arg1(in):
 *   arg2(in):
 *   op(in):
 *   common_type(in):
 *   node(out):
 */

static int
pt_upd_domain_info (PARSER_CONTEXT * parser, PT_NODE * arg1, PT_NODE * arg2, PT_OP_TYPE op, PT_TYPE_ENUM common_type,
		    PT_NODE * node)
{
  int arg1_prec = 0;
  int arg1_dec_prec = 0;
  int arg1_units = 0;
  int arg2_prec = 0;
  int arg2_dec_prec = 0;
  int arg2_units = 0;
  PT_NODE *dt = NULL;
  bool do_detect_collation = true;
  TP_DOMAIN_COLL_ACTION collation_flag = TP_DOMAIN_COLL_LEAVE;

  if (node->data_type)
    {
      PT_TYPE_ENUM dt_type = node->data_type->type_enum;

      if (dt_type == common_type || dt_type == node->type_enum
	  || !((PT_IS_CHAR_STRING_TYPE (dt_type) && PT_IS_CHAR_STRING_TYPE (common_type))
	       || (PT_IS_BIT_STRING_TYPE (dt_type) && PT_IS_BIT_STRING_TYPE (common_type))))
	{
	  /* node has already been resolved: a data type that agrees with the type of the node, such as the target
	   * of a CAST, stays as it is */
	  return NO_ERROR;
	}
      /* resolved as the fixed or the varying string of its kind by an earlier evaluation, which typing again changed:
       * a CASE typed CHAR from its own branches, then VARCHAR once a CASE above it cast its ELSE (CBRD-28500). Its
       * data type no longer agrees with its type. Kept, the domain the XASL takes from it would not be the type of
       * the node, and a fold that copies the node by its type would carry the old domain. */
      parser_free_tree (parser, node->data_type);
      node->data_type = NULL;
    }

  /* Retrieve the domain information for arg1 & arg2 */
  if (arg1 && arg1->data_type)
    {
      arg1_prec = arg1->data_type->info.data_type.precision;
      arg1_dec_prec = arg1->data_type->info.data_type.dec_precision;
      arg1_units = arg1->data_type->info.data_type.units;
      if (PT_HAS_COLLATION (arg1->type_enum) && arg1->data_type->info.data_type.collation_flag != TP_DOMAIN_COLL_LEAVE)
	{
	  collation_flag = TP_DOMAIN_COLL_NORMAL;
	}
    }
  else if (arg1 && arg1->type_enum == PT_TYPE_INTEGER)
    {
      arg1_prec = TP_INTEGER_PRECISION;
      arg1_dec_prec = 0;
      arg1_units = 0;
    }
  else if (arg1 && arg1->type_enum == PT_TYPE_BIGINT)
    {
      arg1_prec = TP_BIGINT_PRECISION;
      arg1_dec_prec = 0;
      arg1_units = 0;
    }
  else if (arg1 && arg1->type_enum == PT_TYPE_SMALLINT)
    {
      arg1_prec = TP_SMALLINT_PRECISION;
      arg1_dec_prec = 0;
      arg1_units = 0;
    }
  else if (arg1 && arg1->type_enum == PT_TYPE_NUMERIC)
    {
      arg1_prec = DB_DEFAULT_NUMERIC_PRECISION;
      arg1_dec_prec = DB_DEFAULT_NUMERIC_SCALE;
      arg1_units = 0;
    }
  else if (arg1 && arg1->type_enum == PT_TYPE_MAYBE)
    {
      arg1_prec = TP_FLOATING_PRECISION_VALUE;
      arg1_dec_prec = 0;
      arg1_units = 0;
    }
  else
    {
      arg1_prec = 0;
      arg1_dec_prec = 0;
      arg1_units = 0;
    }

  if (arg2 && arg2->data_type)
    {
      arg2_prec = arg2->data_type->info.data_type.precision;
      arg2_dec_prec = arg2->data_type->info.data_type.dec_precision;
      arg2_units = arg2->data_type->info.data_type.units;
      if (PT_HAS_COLLATION (arg2->type_enum) && arg2->data_type->info.data_type.collation_flag != TP_DOMAIN_COLL_LEAVE)
	{
	  collation_flag = TP_DOMAIN_COLL_NORMAL;
	}
    }
  else if (arg2 && arg2->type_enum == PT_TYPE_INTEGER)
    {
      arg2_prec = TP_INTEGER_PRECISION;
      arg2_dec_prec = 0;
      arg2_units = 0;
    }
  else if (arg2 && arg2->type_enum == PT_TYPE_BIGINT)
    {
      arg2_prec = TP_BIGINT_PRECISION;
      arg2_dec_prec = 0;
      arg2_units = 0;
    }
  else if (arg2 && arg2->type_enum == PT_TYPE_SMALLINT)
    {
      arg2_prec = TP_SMALLINT_PRECISION;
      arg2_dec_prec = 0;
      arg2_units = 0;
    }
  else if (arg2 && arg2->type_enum == PT_TYPE_NUMERIC)
    {
      arg2_prec = DB_DEFAULT_NUMERIC_PRECISION;
      arg2_dec_prec = DB_DEFAULT_NUMERIC_SCALE;
      arg2_units = 0;
    }
  else if (arg2 && arg2->type_enum == PT_TYPE_MAYBE)
    {
      arg2_prec = TP_FLOATING_PRECISION_VALUE;
      arg2_dec_prec = 0;
      arg2_units = 0;
    }
  else
    {
      arg2_prec = 0;
      arg2_dec_prec = 0;
      arg2_units = 0;
    }

  if (op == PT_MINUS || op == PT_PLUS || op == PT_STRCAT || op == PT_SYS_CONNECT_BY_PATH || op == PT_PRIOR
      || op == PT_CONNECT_BY_ROOT || op == PT_QPRIOR || op == PT_UNARY_MINUS || op == PT_FLOOR || op == PT_CEIL
      || op == PT_ABS || op == PT_ROUND || op == PT_TRUNC || op == PT_CASE || op == PT_NULLIF || op == PT_COALESCE
      || op == PT_NVL || op == PT_NVL2 || op == PT_DECODE || op == PT_LEAST || op == PT_GREATEST || op == PT_CHR
      || op == PT_BIT_NOT || op == PT_BIT_AND || op == PT_BIT_OR || op == PT_BIT_XOR || op == PT_BITSHIFT_LEFT
      || op == PT_BITSHIFT_RIGHT || op == PT_DIV || op == PT_MOD || op == PT_IF || op == PT_IFNULL || op == PT_CONCAT
      || op == PT_CONCAT_WS || op == PT_FIELD || op == PT_UNIX_TIMESTAMP || op == PT_BIT_COUNT || op == PT_REPEAT
      || op == PT_SPACE || op == PT_MD5 || op == PT_TIMEF || op == PT_AES_ENCRYPT || op == PT_AES_DECRYPT
      || op == PT_SHA_TWO || op == PT_SHA_ONE || op == PT_TO_BASE64 || op == PT_FROM_BASE64 || op == PT_DEFAULTF
      || op == PT_NEXT_VALUE || op == PT_CURRENT_VALUE || op == PT_CURRENT_VALUE_BY_OID || op == PT_UUID_FORMAT)
    {
      dt = parser_new_node (parser, PT_DATA_TYPE);
      if (dt == NULL)
	{
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
    }
  else if (common_type == PT_TYPE_NUMERIC && (op == PT_TIMES || op == PT_POWER || op == PT_DIVIDE || op == PT_MODULUS))
    {
      dt = parser_new_node (parser, PT_DATA_TYPE);
      if (dt == NULL)
	{
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
    }

  switch (op)
    {
    case PT_MINUS:
    case PT_PLUS:
      if (arg1_prec == TP_FLOATING_PRECISION_VALUE || arg2_prec == TP_FLOATING_PRECISION_VALUE)
	{
	  dt->info.data_type.precision = TP_FLOATING_PRECISION_VALUE;
	  dt->info.data_type.dec_precision = 0;
	  dt->info.data_type.units = 0;
	}
      else if (common_type == PT_TYPE_NUMERIC)
	{
	  dt->info.data_type.precision = DB_DEFAULT_NUMERIC_PRECISION;
	  dt->info.data_type.dec_precision = DB_DEFAULT_NUMERIC_SCALE;
	  dt->info.data_type.units = 0;
	}
      else
	{
	  dt->info.data_type.precision = arg1_prec + arg2_prec;
	  dt->info.data_type.dec_precision = 0;
	  dt->info.data_type.units = arg1_units;
	}
      break;

    case PT_REPEAT:
      {
	int precision = TP_FLOATING_PRECISION_VALUE;
	if (arg1_prec != TP_FLOATING_PRECISION_VALUE && arg2->node_type == PT_VALUE
	    && arg2->type_enum == PT_TYPE_INTEGER)
	  {
	    precision = arg1_prec * arg2->info.value.data_value.i;
	  }
	dt->info.data_type.precision = precision;
	dt->info.data_type.dec_precision = 0;
	dt->info.data_type.units = arg1_units;
      }
      break;

    case PT_SPACE:
      if (arg1->node_type == PT_VALUE)
	{
	  switch (arg1->type_enum)
	    {
	    case PT_TYPE_SMALLINT:
	      if (arg1->info.value.data_value.b < 0)
		{
		  dt->info.data_type.precision = 0;
		}
	      else
		{
		  dt->info.data_type.precision = arg1->info.value.data_value.b;
		}
	      break;
	    case PT_TYPE_INTEGER:
	      if (arg1->info.value.data_value.i > DB_MAX_VARCHAR_PRECISION)
		{
		  node->type_enum = PT_TYPE_NULL;
		}
	      else
		{
		  if (arg1->info.value.data_value.i < 0)
		    {
		      dt->info.data_type.precision = 0;
		    }
		  else
		    {
		      dt->info.data_type.precision = arg1->info.value.data_value.i;
		    }
		}
	      break;
	    case PT_TYPE_BIGINT:
	      if (arg1->info.value.data_value.bigint > DB_MAX_VARCHAR_PRECISION)
		{
		  node->type_enum = PT_TYPE_NULL;
		}
	      else
		{
		  if (arg1->info.value.data_value.bigint < 0)
		    {
		      dt->info.data_type.precision = 0;
		    }
		  else
		    {
		      dt->info.data_type.precision = (int) arg1->info.value.data_value.bigint;
		    }
		}
	      break;
	    default:
	      dt->info.data_type.precision = TP_FLOATING_PRECISION_VALUE;
	      break;
	    }
	}
      else
	{
	  dt->info.data_type.precision = TP_FLOATING_PRECISION_VALUE;
	}
      break;

    case PT_CONCAT:
    case PT_CONCAT_WS:
    case PT_FIELD:
    case PT_STRCAT:
    case PT_SYS_CONNECT_BY_PATH:
      dt->info.data_type.precision = TP_FLOATING_PRECISION_VALUE;
      dt->info.data_type.dec_precision = 0;
      dt->info.data_type.units = 0;
      break;

    case PT_TIMES:
    case PT_POWER:
      if (common_type == PT_TYPE_NUMERIC)
	{
	  if (arg1_prec == TP_FLOATING_PRECISION_VALUE || arg2_prec == TP_FLOATING_PRECISION_VALUE)
	    {
	      dt->info.data_type.precision = TP_FLOATING_PRECISION_VALUE;
	      dt->info.data_type.dec_precision = 0;
	      dt->info.data_type.units = 0;
	    }
	  else
	    {
	      dt->info.data_type.precision = DB_DEFAULT_NUMERIC_PRECISION;
	      dt->info.data_type.dec_precision = DB_DEFAULT_NUMERIC_SCALE;
	      dt->info.data_type.units = 0;
	    }
	}
      break;

    case PT_DIVIDE:
    case PT_MODULUS:
      if (common_type == PT_TYPE_NUMERIC)
	{
	  if (arg1_prec == TP_FLOATING_PRECISION_VALUE || arg2_prec == TP_FLOATING_PRECISION_VALUE)
	    {
	      dt->info.data_type.precision = TP_FLOATING_PRECISION_VALUE;
	      dt->info.data_type.dec_precision = 0;
	      dt->info.data_type.units = 0;
	    }
	  else
	    {
	      dt->info.data_type.precision = DB_DEFAULT_NUMERIC_PRECISION;
	      dt->info.data_type.dec_precision = DB_DEFAULT_NUMERIC_SCALE;
	      dt->info.data_type.units = 0;
	    }
	}
      break;
    case PT_TIMEF:
      dt->info.data_type.precision = 12;
      dt->info.data_type.dec_precision = 0;
      dt->info.data_type.units = 0;
      break;

    case PT_UNARY_MINUS:
    case PT_FLOOR:
    case PT_CEIL:
    case PT_ABS:
    case PT_ROUND:
    case PT_TRUNC:
    case PT_PRIOR:
    case PT_CONNECT_BY_ROOT:
    case PT_QPRIOR:
    case PT_BIT_NOT:
    case PT_BIT_AND:
    case PT_BIT_OR:
    case PT_BIT_XOR:
    case PT_BIT_COUNT:
    case PT_BITSHIFT_LEFT:
    case PT_BITSHIFT_RIGHT:
    case PT_DIV:
    case PT_MOD:
      dt->info.data_type.precision = arg1_prec;
      dt->info.data_type.dec_precision = arg1_dec_prec;
      dt->info.data_type.units = arg1_units;
      break;

    case PT_IF:
    case PT_IFNULL:
    case PT_CASE:
    case PT_NULLIF:
    case PT_COALESCE:
    case PT_NVL:
    case PT_NVL2:
    case PT_DECODE:
    case PT_LEAST:
    case PT_GREATEST:
      if (arg1_prec == TP_FLOATING_PRECISION_VALUE || arg2_prec == TP_FLOATING_PRECISION_VALUE)
	{
	  dt->info.data_type.precision = TP_FLOATING_PRECISION_VALUE;
	  dt->info.data_type.dec_precision = 0;
	  dt->info.data_type.units = 0;
	}
      else if (common_type == PT_TYPE_NUMERIC)
	{
	  dt->info.data_type.precision = DB_DEFAULT_NUMERIC_PRECISION;
	  dt->info.data_type.dec_precision = DB_DEFAULT_NUMERIC_SCALE;
	  dt->info.data_type.units = 0;
	}
      else if ((arg1->type_enum != arg2->type_enum) && pt_is_op_with_forced_common_type (op))
	{
	  dt->info.data_type.precision = TP_FLOATING_PRECISION_VALUE;
	  dt->info.data_type.dec_precision = 0;
	  dt->info.data_type.units = 0;
	}
      else
	{
	  dt->info.data_type.precision = MAX (arg1_prec, arg2_prec);
	  dt->info.data_type.dec_precision = 0;
	  if (arg1 && arg1->type_enum == common_type)
	    {
	      dt->info.data_type.units = arg1_units;
	    }
	  else
	    {
	      dt->info.data_type.units = arg2_units;
	    }
	}
      break;

    case PT_BIT_TO_BFILE:
    case PT_CHAR_TO_BFILE:
    case PT_BFILE_FROM_FILE:
    case PT_BLOB_TO_BFILE:
      assert (dt == NULL);
      dt = pt_make_prim_data_type (parser, PT_TYPE_BFILE);
      if (dt == NULL)
	{
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
      break;

    case PT_BFILE_LENGTH:
    case PT_CFILE_LENGTH:
      assert (dt == NULL);
      dt = pt_make_prim_data_type (parser, PT_TYPE_BIGINT);
      if (dt == NULL)
	{
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
      break;

    case PT_BFILE_TO_BIT:
      assert (dt == NULL);
      dt = pt_make_prim_data_type (parser, PT_TYPE_VARBIT);
      if (dt == NULL)
	{
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
      break;
    case PT_CFILE_TO_CHAR:
      assert (dt == NULL);
      dt = pt_make_prim_data_type (parser, PT_TYPE_VARCHAR);
      if (dt == NULL)
	{
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
      if (arg2 != NULL)
	{
	  assert (arg2->node_type == PT_VALUE);
	  assert (arg2->type_enum == PT_TYPE_INTEGER);
	  dt->info.data_type.units = arg2->info.value.data_value.i;
	  dt->info.data_type.collation_id = LANG_GET_BINARY_COLLATION (dt->info.data_type.units);
	  do_detect_collation = false;
	}
      break;


    case PT_CHAR_TO_CFILE:
    case PT_CFILE_FROM_FILE:
    case PT_CLOB_TO_CFILE:
      assert (dt == NULL);
      dt = pt_make_prim_data_type (parser, PT_TYPE_CFILE);
      if (dt == NULL)
	{
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
      break;

    case PT_BIT_TO_BLOB:
    case PT_CHAR_TO_BLOB:
    case PT_BLOB_FROM_FILE:
    case PT_BFILE_TO_BLOB:
      assert (dt == NULL);
      dt = pt_make_prim_data_type (parser, PT_TYPE_BLOB);
      if (dt == NULL)
	{
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
      break;

    case PT_BLOB_LENGTH:
    case PT_CLOB_LENGTH:
      assert (dt == NULL);
      dt = pt_make_prim_data_type (parser, PT_TYPE_BIGINT);
      if (dt == NULL)
	{
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
      break;

    case PT_BLOB_TO_BIT:
      assert (dt == NULL);
      dt = pt_make_prim_data_type (parser, PT_TYPE_VARBIT);
      if (dt == NULL)
	{
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
      break;
    case PT_CLOB_TO_CHAR:
      assert (dt == NULL);
      dt = pt_make_prim_data_type (parser, PT_TYPE_VARCHAR);
      if (dt == NULL)
	{
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
      if (arg2 != NULL)
	{
	  assert (arg2->node_type == PT_VALUE);
	  assert (arg2->type_enum == PT_TYPE_INTEGER);
	  dt->info.data_type.units = arg2->info.value.data_value.i;
	  dt->info.data_type.collation_id = LANG_GET_BINARY_COLLATION (dt->info.data_type.units);
	  do_detect_collation = false;
	}
      break;


    case PT_CHAR_TO_CLOB:
    case PT_CLOB_FROM_FILE:
    case PT_CFILE_TO_CLOB:
      assert (dt == NULL);
      dt = pt_make_prim_data_type (parser, PT_TYPE_CLOB);
      if (dt == NULL)
	{
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
      break;
    case PT_LIST_DBS:
    case PT_TO_CHAR:
    case PT_USER:
    case PT_DATABASE:
    case PT_SCHEMA:
    case PT_CURRENT_USER:
    case PT_INET_NTOA:
    case PT_SCHEMA_DEF:
      assert (dt == NULL);
      dt = pt_make_prim_data_type (parser, PT_TYPE_VARCHAR);
      if (op != PT_TO_CHAR)
	{
	  do_detect_collation = false;
	}
      break;
    case PT_SUBSTRING_INDEX:
      assert (dt == NULL);
      dt = parser_copy_tree_list (parser, arg1->data_type);
      break;
    case PT_VERSION:
      assert (dt == NULL);
      dt = pt_make_prim_data_type (parser, PT_TYPE_VARCHAR);
      /* Set a large enough precision so that CUBRID is able to handle versions like 'xxx.xxx.xxx.xxxx'. */
      dt->info.data_type.precision = 16;
      break;
    case PT_SYS_GUID:
      assert (dt == NULL);
      dt = pt_make_prim_data_type (parser, PT_TYPE_VARCHAR);
      /* Set a large enough precision so that CUBRID is able to handle GUID like 'B5B2D2FA9633460F820589FFDBD8C309'. */
      dt->info.data_type.precision = 32;
      break;
    case PT_UUID:
      assert (dt == NULL);
      dt = pt_make_prim_data_type (parser, PT_TYPE_VARBIT);
      /* UUID returns 16 bytes = 128 bits */
      dt->info.data_type.precision = 128;
      break;
    case PT_CHR:
      assert (dt != NULL);
      dt->info.data_type.precision = TP_FLOATING_PRECISION_VALUE;
      if (arg2 != NULL)
	{
	  assert (arg2->node_type == PT_VALUE);
	  assert (arg2->type_enum == PT_TYPE_INTEGER);
	  dt->info.data_type.units = arg2->info.value.data_value.i;
	  dt->info.data_type.collation_id = LANG_GET_BINARY_COLLATION (dt->info.data_type.units);
	  do_detect_collation = false;
	}
      break;

    case PT_MD5:
      assert (dt != NULL);
      dt->info.data_type.precision = 32;
      break;

    case PT_AES_ENCRYPT:
    case PT_AES_DECRYPT:
    case PT_SHA_TWO:
      assert (dt != NULL);
      dt->info.data_type.precision = TP_FLOATING_PRECISION_VALUE;
      dt->info.data_type.dec_precision = 0;
      dt->info.data_type.units = 0;
      break;

    case PT_SHA_ONE:
      assert (dt != NULL);
      dt->info.data_type.precision = 40;
      break;

    case PT_UUID_FORMAT:
      assert (dt != NULL);
      dt->info.data_type.precision = 36;
      break;

    case PT_TO_BASE64:
    case PT_FROM_BASE64:
      assert (dt != NULL);
      dt->info.data_type.precision = DB_MAX_VARCHAR_PRECISION;
      break;

    case PT_LAST_INSERT_ID:
      assert (dt == NULL);
      /* last insert id returns NUMERIC (40, 0) */
      dt = pt_make_prim_data_type (parser, PT_TYPE_NUMERIC);
      dt->info.data_type.precision = DB_MAX_NUMERIC_PRECISION;
      dt->info.data_type.dec_precision = 0;
      break;

    case PT_BIN:
      assert (dt == NULL);
      dt = pt_make_prim_data_type (parser, node->type_enum);
      if (dt == NULL)
	{
	  break;
	}
      /* bin returns the binary representation of a BIGINT */
      dt->info.data_type.precision = (sizeof (DB_BIGINT) * 8);
      do_detect_collation = false;
      break;

    case PT_ADDTIME:
      if (node->type_enum == PT_TYPE_VARCHAR)
	{
	  assert (dt == NULL);
	  dt = pt_make_prim_data_type (parser, node->type_enum);
	  if (dt == NULL)
	    {
	      break;
	    }
	  /* holds at most a DATETIME type */
	  dt->info.data_type.precision = TP_FLOATING_PRECISION_VALUE;
	}
      break;

    case PT_CONV:
      if (PT_IS_STRING_TYPE (node->type_enum))
	{
	  assert (dt == NULL);
	  dt = pt_make_prim_data_type (parser, node->type_enum);
	  dt->info.data_type.precision = TP_FLOATING_PRECISION_VALUE;
	}
      do_detect_collation = false;
      break;

    case PT_CHARSET:
    case PT_COLLATION:
    case PT_FORMAT:
    case PT_TYPEOF:
    case PT_HEX:
      do_detect_collation = false;
      [[fallthrough]];
    case PT_TRIM:
    case PT_LTRIM:
    case PT_RTRIM:
    case PT_MID:
    case PT_REPLACE:
    case PT_TRANSLATE:
    case PT_TIME_FORMAT:
    case PT_LPAD:
    case PT_RPAD:
    case PT_SUBSTRING:
    case PT_COERCIBILITY:
    case PT_INDEX_PREFIX:
    case PT_COLLECTION_TO_STRING:
      assert (dt == NULL);
      dt = pt_make_prim_data_type (parser, node->type_enum);
      dt->info.data_type.precision = TP_FLOATING_PRECISION_VALUE;
      break;

    case PT_FUNCTION_HOLDER:
      if (node->info.function.function_type == F_ELT || node->info.function.function_type == F_INSERT_SUBSTRING
	  || node->info.function.function_type == F_JSON_OBJECT || node->info.function.function_type == F_JSON_ARRAY
	  || node->info.function.function_type == F_JSON_INSERT || node->info.function.function_type == F_JSON_REMOVE
	  || node->info.function.function_type == F_JSON_MERGE
	  || node->info.function.function_type == F_JSON_MERGE_PATCH
	  || node->info.function.function_type == F_JSON_ARRAY_APPEND
	  || node->info.function.function_type == F_JSON_ARRAY_INSERT
	  || node->info.function.function_type == F_JSON_CONTAINS_PATH
	  || node->info.function.function_type == F_JSON_EXTRACT
	  || node->info.function.function_type == F_JSON_GET_ALL_PATHS
	  || node->info.function.function_type == F_JSON_REPLACE || node->info.function.function_type == F_JSON_SET
	  || node->info.function.function_type == F_JSON_SEARCH || node->info.function.function_type == F_JSON_KEYS)
	{
	  assert (dt == NULL);
	  dt = pt_make_prim_data_type (parser, node->type_enum);
	  dt->info.data_type.precision = TP_FLOATING_PRECISION_VALUE;
	}
      break;

    case PT_SUBDATE:
    case PT_ADDDATE:
    case PT_DATE_SUB:
    case PT_DATE_ADD:
    case PT_DATEF:
      if (PT_IS_STRING_TYPE (node->type_enum))
	{
	  assert (dt == NULL);
	  dt = pt_make_prim_data_type (parser, node->type_enum);
	  dt->info.data_type.precision = 32;
	}
      break;

    case PT_FROM_UNIXTIME:
    case PT_DATE_FORMAT:
      if (PT_IS_STRING_TYPE (node->type_enum))
	{
	  assert (dt == NULL);
	  dt = pt_make_prim_data_type (parser, node->type_enum);
	  dt->info.data_type.precision = TP_FLOATING_PRECISION_VALUE;
	}
      break;

    case PT_LOWER:
    case PT_UPPER:
    case PT_REVERSE:
    case PT_LEFT:
    case PT_RIGHT:
      assert (dt == NULL);
      if (PT_IS_HOSTVAR (arg1))
	{
	  /* we resolved the node type to a variable char type (VARCHAR) but we have to set an unknown
	   * precision here */
	  dt = pt_make_prim_data_type (parser, node->type_enum);
	  dt->info.data_type.precision = TP_FLOATING_PRECISION_VALUE;
	}
      else
	{
	  dt = parser_copy_tree_list (parser, arg1->data_type);
	}
      break;

    case PT_TO_NUMBER:
      {
	/* the TO_NUMBER() function processes NUMERIC values, so it is always handled as FLOAT NUMERIC. */
	dt = pt_make_prim_data_type_fortonum (parser);
	break;
      }

    case PT_EXEC_STATS:
      assert (dt == NULL);
      dt = pt_make_prim_data_type (parser, PT_TYPE_BIGINT);
      break;

    case PT_TZ_OFFSET:
      assert (dt == NULL);
      dt = pt_make_prim_data_type (parser, node->type_enum);
      dt->info.data_type.precision = TP_FLOATING_PRECISION_VALUE;
      dt->info.data_type.units = (int) LANG_SYS_CODESET;
      dt->info.data_type.collation_id = LANG_SYS_COLLATION;
      break;

    case PT_TRACE_STATS:
      assert (dt == NULL);
      dt = pt_make_prim_data_type (parser, PT_TYPE_VARCHAR);
      do_detect_collation = false;
      break;

    case PT_CRC32:
    case PT_DISK_SIZE:
      assert (dt == NULL);
      dt = pt_make_prim_data_type (parser, PT_TYPE_INTEGER);
      break;

    case PT_DEFAULTF:
      dt = parser_copy_tree_list (parser, arg1->data_type);
      break;

    case PT_NEXT_VALUE:
    case PT_CURRENT_VALUE:
    case PT_CURRENT_VALUE_BY_OID:
      /* serial value is fixed NUMERIC(38,0); do not promote to float numeric */
      dt->info.data_type.precision = DB_MAX_FIXED_NUMERIC_PRECISION;
      dt->info.data_type.dec_precision = DB_DEFAULT_NUMERIC_SCALE;
      break;

    default:
      break;
    }

  if (dt)
    {
      /* in any case the precision can't be greater than the max precision for the result. */
      switch (common_type)
	{
	case PT_TYPE_CHAR:
	  /* this setting refers to db_value_domain_init function
	     and see also CBRD-24828 and CBRD-24734 for setting precision to DB_DEFAULT_PRECISION
	   */
	  dt->info.data_type.precision = ((dt->info.data_type.precision > DB_MAX_CHAR_PRECISION)
					  ? DB_DEFAULT_PRECISION : dt->info.data_type.precision);
	  break;

	case PT_TYPE_VARCHAR:
	  dt->info.data_type.precision = ((dt->info.data_type.precision > DB_MAX_VARCHAR_PRECISION)
					  ? DB_MAX_VARCHAR_PRECISION : dt->info.data_type.precision);
	  break;

	case PT_TYPE_BIT:
	  dt->info.data_type.precision = ((dt->info.data_type.precision > DB_MAX_BIT_PRECISION)
					  ? DB_MAX_BIT_PRECISION : dt->info.data_type.precision);
	  break;

	case PT_TYPE_VARBIT:
	  dt->info.data_type.precision = ((dt->info.data_type.precision > DB_MAX_VARBIT_PRECISION)
					  ? DB_MAX_VARBIT_PRECISION : dt->info.data_type.precision);
	  break;

	case PT_TYPE_NUMERIC:
	  if (op != PT_NEXT_VALUE && op != PT_CURRENT_VALUE && op != PT_CURRENT_VALUE_BY_OID)
	    {
	      dt->info.data_type.precision = DB_DEFAULT_NUMERIC_PRECISION;
	      dt->info.data_type.dec_precision = DB_DEFAULT_NUMERIC_SCALE;
	    }
	  break;

	case PT_TYPE_ENUMERATION:
	  if (arg1 != NULL && arg1->type_enum == PT_TYPE_ENUMERATION)
	    {
	      dt = parser_copy_tree_list (parser, arg1->data_type);
	    }
	  else if (arg2 != NULL && arg2->type_enum == PT_TYPE_ENUMERATION)
	    {
	      dt = parser_copy_tree_list (parser, arg2->data_type);
	    }
	  break;

	default:
	  break;
	}

      /* Basic collation inference, add specific code in 'pt_check_expr_collation' */
      if (do_detect_collation && PT_HAS_COLLATION (common_type))
	{
	  if (arg1 != NULL && PT_HAS_COLLATION (arg1->type_enum) && arg1->data_type != NULL
	      && (arg2 == NULL || (arg2 != NULL && !PT_HAS_COLLATION (arg2->type_enum))))
	    {
	      dt->info.data_type.units = arg1->data_type->info.data_type.units;
	      dt->info.data_type.collation_id = arg1->data_type->info.data_type.collation_id;
	    }
	  else if (arg2 != NULL && PT_HAS_COLLATION (arg2->type_enum) && arg2->data_type != NULL
		   && (arg1 == NULL || (arg1 != NULL && !PT_HAS_COLLATION (arg1->type_enum))))
	    {
	      dt->info.data_type.units = arg2->data_type->info.data_type.units;
	      dt->info.data_type.collation_id = arg2->data_type->info.data_type.collation_id;
	    }
	  else
	    {
	      dt->info.data_type.units = (int) LANG_SYS_CODESET;
	      dt->info.data_type.collation_id = LANG_SYS_COLLATION;
	      if ((arg1 == NULL || arg1->type_enum != PT_TYPE_MAYBE)
		  && (arg2 == NULL || arg2->type_enum != PT_TYPE_MAYBE)
		  && (!((PT_NODE_IS_SESSION_VARIABLE (arg1)) && (PT_NODE_IS_SESSION_VARIABLE (arg2)))))
		{
		  /* operator without arguments or with arguments has result with system collation */
		  collation_flag = TP_DOMAIN_COLL_NORMAL;
		}
	    }
	  dt->info.data_type.collation_flag = collation_flag;
	}
      node->data_type = dt;
      node->data_type->type_enum = common_type;
    }

  return NO_ERROR;
}

/*
 * pt_check_and_coerce_to_time () - check if explicit time format and
 * 				    coerce to time
 *   return: NO_ERROR on success, non-zero for ERROR
 *   parser(in):
 *   src(in/out): a pointer to the original PT_VALUE
 */
static int
pt_check_and_coerce_to_time (PARSER_CONTEXT * parser, PT_NODE * src)
{
  DB_VALUE *db_src = NULL;
  const char *cp;
  DB_TYPE dbtype;
  int cp_len;

  db_src = pt_value_to_db (parser, src);
  if (!db_src)
    {
      return ER_TIME_CONVERSION;
    }

  dbtype = DB_VALUE_TYPE (db_src);
  if (dbtype != DB_TYPE_VARCHAR && dbtype != DB_TYPE_CHAR)
    {
      return ER_TIME_CONVERSION;
    }

  if (db_get_string (db_src) == NULL)
    {
      return ER_TIME_CONVERSION;
    }

  cp = db_get_string (db_src);
  cp_len = db_get_string_size (db_src);
  if (db_string_check_explicit_time (cp, cp_len) == false)
    {
      return ER_TIME_CONVERSION;
    }

  return pt_coerce_value (parser, src, src, PT_TYPE_TIME, NULL);
}

/*
 * pt_check_and_coerce_to_date () - check if explicit date format and
 * 				    coerce to date
 *   return: NO_ERROR on success, non-zero for ERROR
 *   parser(in):
 *   src(in/out): node to be checked
 */
static int
pt_check_and_coerce_to_date (PARSER_CONTEXT * parser, PT_NODE * src)
{
  DB_VALUE *db_src = NULL;
  const char *str = NULL;
  int str_len;

  assert (src != NULL);

  if (!PT_IS_CHAR_STRING_TYPE (src->type_enum))
    {
      return ER_DATE_CONVERSION;
    }

  db_src = pt_value_to_db (parser, src);
  if (DB_IS_NULL (db_src))
    {
      return ER_DATE_CONVERSION;
    }

  if (db_get_string (db_src) == NULL)
    {
      return ER_DATE_CONVERSION;
    }

  str = db_get_string (db_src);
  str_len = db_get_string_size (db_src);
  if (!db_string_check_explicit_date (str, str_len))
    {
      return ER_DATE_CONVERSION;
    }
  return pt_coerce_value (parser, src, src, PT_TYPE_DATE, NULL);
}

/*
 * pt_coerce_str_to_time_date_utime_datetime () - try to coerce into
 * 				     a date, time or utime
 *   return: NO_ERROR on success, non-zero for ERROR
 *   parser(in):
 *   src(in/out): a pointer to the original PT_VALUE
 *   result_type(out): the result type of the coerced result
 */
static int
pt_coerce_str_to_time_date_utime_datetime (PARSER_CONTEXT * parser, PT_NODE * src, PT_TYPE_ENUM * result_type)
{
  int result = -1;

  if (src == NULL || !PT_IS_CHAR_STRING_TYPE (src->type_enum) || pt_has_error (parser))
    {
      return result;
    }

  /* try coercing to time */
  if (pt_check_and_coerce_to_time (parser, src) == NO_ERROR)
    {
      *result_type = PT_TYPE_TIME;
      result = NO_ERROR;
    }
  else
    {
      /* get rid of error msg from previous coercion */
      parser_free_tree (parser, parser->error_msgs);
      parser->error_msgs = NULL;

      /* try coercing to date */
      if (pt_check_and_coerce_to_date (parser, src) == NO_ERROR)
	{
	  *result_type = PT_TYPE_DATE;
	  result = NO_ERROR;
	}
      else
	{
	  parser_free_tree (parser, parser->error_msgs);
	  parser->error_msgs = NULL;

	  /* try coercing to utime */
	  if (pt_coerce_value (parser, src, src, PT_TYPE_TIMESTAMP, NULL) == NO_ERROR)
	    {
	      *result_type = PT_TYPE_TIMESTAMP;
	      result = NO_ERROR;
	    }
	  else
	    {
	      parser_free_tree (parser, parser->error_msgs);
	      parser->error_msgs = NULL;

	      /* try coercing to datetime */
	      if (pt_coerce_value (parser, src, src, PT_TYPE_DATETIME, NULL) == NO_ERROR)
		{
		  *result_type = PT_TYPE_DATETIME;
		  result = NO_ERROR;
		}
	    }
	}
    }

  return result;
}


/*
 * pt_coerce_3args () - try to coerce 3 opds into their common_type if any
 *   return: returns 1 on success, 0 otherwise
 *   parser(in): the parser context
 *   arg1(in): 1st operand
 *   arg2(in): 2nd operand
 *   arg3(in): 3rd operand
 */

static int
pt_coerce_3args (PARSER_CONTEXT * parser, PT_NODE * arg1, PT_NODE * arg2, PT_NODE * arg3)
{
  PT_TYPE_ENUM common_type;
  PT_NODE *data_type = NULL;
  int result = 1;

  common_type = pt_common_type (arg1->type_enum, pt_common_type (arg2->type_enum, arg3->type_enum));
  if (common_type == PT_TYPE_NONE)
    {
      return 0;
    }

  /* try to coerce non-identical args into the common type */
  if (PT_IS_NUMERIC_TYPE (common_type) || PT_IS_STRING_TYPE (common_type))
    {
      data_type = NULL;
    }
  else
    {
      if (arg1->type_enum == common_type)
	{
	  data_type = arg1->data_type;
	}
      else if (arg2->type_enum == common_type)
	{
	  data_type = arg2->data_type;
	}
      else if (arg3->type_enum == common_type)
	{
	  data_type = arg3->data_type;
	}
    }

  if (arg1->type_enum != common_type)
    {
      if (PT_IS_COLLECTION_TYPE (common_type))
	{
	  data_type = arg1->data_type;
	}

      result = (result && (pt_coerce_value (parser, arg1, arg1, common_type, data_type) == NO_ERROR));
    }

  if (arg2->type_enum != common_type)
    {
      if (PT_IS_COLLECTION_TYPE (common_type))
	{
	  data_type = arg2->data_type;
	}

      result = (result && (pt_coerce_value (parser, arg2, arg2, common_type, data_type) == NO_ERROR));
    }

  if (arg3->type_enum != common_type)
    {
      if (PT_IS_COLLECTION_TYPE (common_type))
	{
	  data_type = arg3->data_type;
	}

      result = (result && (pt_coerce_value (parser, arg3, arg3, common_type, data_type) == NO_ERROR));
    }

  return result;
}

static int
pt_wrap_logical_arglist_with_integer (PARSER_CONTEXT * parser, PT_NODE * node, PT_NODE * arg_list)
{
  PT_NODE *prev = NULL;
  PT_NODE *arg = NULL;

  /* to avoid "node->next" ambiguities, wrap any logical node within the arg list with a cast to integer. This way, the
   * CNF trees do not mix up with the arg list. */
  for (arg = arg_list; arg != NULL; prev = arg, arg = arg->next)
    {
      if (arg->type_enum == PT_TYPE_LOGICAL)
	{
	  arg = pt_wrap_with_cast_op (parser, arg, PT_TYPE_INTEGER, 0, 0, NULL);
	  if (arg == NULL)
	    {
	      /* the error message is set by pt_wrap_with_cast_op */
	      node->type_enum = PT_TYPE_NONE;
	      return ER_FAILED;
	    }
	  if (prev != NULL)
	    {
	      prev->next = arg;
	    }
	  else
	    {
	      node->info.function.arg_list = arg;
	    }
	}
    }

  return NO_ERROR;
}

/* pt_eval_function_type() - front API of evaluating type of function (PT_FUNCTION). see type_eval_func.cpp
    return: type checked and evaluated PT_FUNCTION node
*/
static PT_NODE *
pt_eval_function_type (PARSER_CONTEXT * parser, PT_NODE * node)
{
  assert (node->node_type == PT_FUNCTION);

  FUNC_CODE fcode = node->info.function.function_type;
  if (pt_is_function_unsupported (fcode))
    {
      assert (false);
      pt_frob_error (parser, node, "ERR unsupported function code: %d", fcode);
    }

  PT_NODE *arg_list = node->info.function.arg_list;
  if (!arg_list && !pt_is_function_no_arg (fcode))
    {
      // Set parser error only if the function is not a generic function.
      if (fcode != PT_GENERIC)
	{
	  PT_ERRORmf (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_FUNCTION_NO_ARGS,
		      pt_short_print (parser, node));
	}
      return node;
    }

  /* to avoid "node->next" ambiguities, wrap any logical node within the arg list with a cast to integer. This way, the
   * CNF trees do not mix up with the arg list. */
  if (pt_wrap_logical_arglist_with_integer (parser, node, arg_list) != NO_ERROR)
    {
      /* the error message is set by pt_wrap_with_cast_op in pt_wrap_logical_arglist_with_integer () */
      return node;
    }

  // assigns to arg_list again, potentially changing the pointer if arg_list was wrapped with PT_CAST node.
  arg_list = node->info.function.arg_list;
  if (pt_list_has_logical_nodes (arg_list))
    {
      pt_cat_error (parser, node, MSGCAT_SET_PARSER_SEMANTIC,
		    MSGCAT_SEMANTIC_FUNC_NOT_DEFINED_ON, fcode_get_lowercase_name (fcode), "boolean");
      return node;
    }

  if (fcode == F_ELT)
    {
      /* CBRD-27583: a bound index picks the branch that types the result: the bind type signature carries it */
      const PT_NODE *index = arg_list;
      if (index->node_type == PT_EXPR && index->info.expr.op == PT_CAST && index->info.expr.arg1 != NULL)
	{
	  index = index->info.expr.arg1;
	}
      if (PT_IS_INPUT_HOSTVAR (index) && index->info.host_var.index < parser->host_var_count
	  && pt_host_var_format_classes (parser) != NULL)
	{
	  int branches = 0;
	  for (const PT_NODE * branch = arg_list->next; branch != NULL; branch = branch->next)
	    {
	      branches++;
	    }
	  parser->host_var_format_classes[index->info.host_var.index] |=
	    PT_HOST_VAR_ELT_POSITION | (branches << PT_HOST_VAR_ELT_BRANCHES_SHIFT);
	}
    }

  if (pt_is_function_new_type_checking (fcode))
    {
      func_type::Node funcNode (parser, node);
      return funcNode.type_checking ();
    }
  else
    {
      // old implementation: for aggregate function types
      node = pt_eval_function_type_aggregate (parser, node);

      /* this path matches no signature, so nothing stamps the node: it takes the volatility its signatures declare,
       * which is none for a code not classified */
      if (node != NULL && node->node_type == PT_FUNCTION)
	{
	  node->info.function.expr_volatility = pt_get_func_volatility (node->info.function.function_type);
	}
      return node;
    }
}

/*
 * pt_eval_method_call_type () -
 *   return: returns a node of the same type.
 *   parser(in): parser global context info for reentrancy
 *   node(in): a parse tree node of type PT_METHOD_CALL.
 */

static PT_NODE *
pt_eval_method_call_type (PARSER_CONTEXT * parser, PT_NODE * node)
{
  PT_NODE *method_name;
  PT_NODE *on_call_target;
  DB_OBJECT *obj = (DB_OBJECT *) 0;
  const char *name = (const char *) 0;
  DB_METHOD *method = (DB_METHOD *) 0;
  DB_DOMAIN *domain;
  DB_TYPE type;

  method_name = node->info.method_call.method_name;
  on_call_target = node->info.method_call.on_call_target;
  if (on_call_target == NULL)
    {
      return node;
    }

  if (method_name->node_type == PT_NAME)
    {
      name = method_name->info.name.original;
    }

  switch (on_call_target->node_type)
    {
    case PT_VALUE:
      obj = on_call_target->info.value.data_value.op;
      if (obj && name)
	{
	  if ((method = (DB_METHOD *) db_get_method (obj, name)) == NULL)
	    {
	      if (er_errid () == ER_OBJ_INVALID_METHOD)
		{
		  er_clear ();
		}

	      method = (DB_METHOD *) db_get_class_method (obj, name);
	    }
	}
      break;

    case PT_NAME:
      if (on_call_target->data_type && on_call_target->data_type->info.data_type.entity)
	{
	  obj = on_call_target->data_type->info.data_type.entity->info.name.db_object;
	}

      if (obj && name)
	{
	  method = (DB_METHOD *) db_get_method (obj, name);
	  if (method == NULL)
	    {
	      if (er_errid () == ER_OBJ_INVALID_METHOD)
		{
		  er_clear ();
		}
	      method = (DB_METHOD *) db_get_class_method (obj, name);
	    }
	}
      break;

    default:
      break;
    }

  if (method)
    {
      domain = db_method_return_domain (method);
      if (domain)
	{
	  type = TP_DOMAIN_TYPE (domain);
	  node->type_enum = pt_db_to_type_enum (type);
	}
    }

  return node;
}

/*
 * pt_sys_clock_available () - whether the statement clock (parser->sys_datetime / sys_epochtime) has been
 *	synchronized with the server.  Every entry that evaluates an expression on the client synchronizes it
 *	first (do_statement, a trigger action, a stored-procedure call), so an
 *	unsynchronized clock is a caller's bug: a debug build stops on it, a release build reports it instead of
 *	computing a time from a NULL value.
 *   return: true if available
 *   parser(in): parser context
 */
static bool
pt_sys_clock_available (PARSER_CONTEXT * parser)
{
  if (DB_IS_NULL (&parser->sys_datetime) || DB_IS_NULL (&parser->sys_epochtime))
    {
      assert (false);
      PT_INTERNAL_ERROR (parser, "statement clock not synchronized");
      return false;
    }
  return true;
}

/*
 * pt_op_reads_statement_clock () - whether an operator, evaluated on the client, reads the statement clock
 *	(parser->sys_datetime / sys_epochtime): the SYS / CURRENT / UTC date-time family, TZ_OFFSET, the
 *	argument-less UNIX_TIMESTAMP () and the time-ordered UUID (7)
 *   return: true if so
 *   op(in): the operator
 *   arg1(in): its first argument node, or NULL
 */
bool
pt_op_reads_statement_clock (PT_OP_TYPE op, const PT_NODE * arg1)
{
  switch (op)
    {
    case PT_SYS_DATE:
    case PT_CURRENT_DATE:
    case PT_UTC_DATE:
    case PT_SYS_TIME:
    case PT_CURRENT_TIME:
    case PT_UTC_TIME:
    case PT_SYS_DATETIME:
    case PT_CURRENT_DATETIME:
    case PT_SYS_TIMESTAMP:
    case PT_CURRENT_TIMESTAMP:
    case PT_UTC_TIMESTAMP:
    case PT_TZ_OFFSET:
      return true;

    case PT_UNIX_TIMESTAMP:
      /* the one-argument form converts its argument through the session timezone instead */
      return arg1 == NULL;

    case PT_UUID:
      /* UUID () and UUID (4) are random; a version that is not an integer literal is only known at evaluation,
       * so the clock is required for it */
      if (arg1 == NULL)
	{
	  return false;
	}
      if (arg1->node_type == PT_VALUE && arg1->type_enum == PT_TYPE_INTEGER)
	{
	  return arg1->info.value.data_value.i == 7;
	}
      return true;

    default:
      return false;
    }
}

/*
 * pt_get_expr_tree_si_requirement () - the statement state an expression tree reads when the client evaluates it
 *   return: the PT_SI_REQUIREMENT bits of the tree, OR-combined
 *   node(in): expression tree (a single value, not a list)
 *
 * A type-checked or restored node carries the requirement of its matched overload; any other operator is judged by
 * its code (pt_op_reads_statement_clock).
 */
int
pt_get_expr_tree_si_requirement (const PT_NODE * node)
{
  const PT_NODE *arg;
  int si = PT_SI_NONE;

  if (node == NULL)
    {
      return PT_SI_NONE;
    }

  switch (node->node_type)
    {
    case PT_EXPR:
      if (node->info.expr.expr_volatility != PT_VOLATILITY_UNSET)
	{
	  si = node->info.expr.expr_si_requirement;
	}
      else if (pt_op_reads_statement_clock (node->info.expr.op, node->info.expr.arg1))
	{
	  si = PT_SI_SYS_DATETIME;
	}
      si |= pt_get_expr_tree_si_requirement (node->info.expr.arg1);
      si |= pt_get_expr_tree_si_requirement (node->info.expr.arg2);
      si |= pt_get_expr_tree_si_requirement (node->info.expr.arg3);
      return si;

    case PT_FUNCTION:
      si = node->info.function.expr_si_requirement;
      for (arg = node->info.function.arg_list; arg != NULL; arg = arg->next)
	{
	  si |= pt_get_expr_tree_si_requirement (arg);
	}
      return si;

    default:
      return PT_SI_NONE;
    }
}

/*
 * pt_op_reads_client_value () - whether XASL generation compiles an operator to a value of the client compiling
 *	the statement: USER () to its host, VERSION () to its build.  The other session values it compiles as
 *	constants (CURRENT_USER, SCHEMA (), DATABASE ()) follow the current user and the database, which the XASL
 *	cache key tells apart already.
 *   return: true if so
 *   op(in): the operator
 */
bool
pt_op_reads_client_value (PT_OP_TYPE op)
{
  return op == PT_USER || op == PT_VERSION;
}

/*
 * pt_reads_client_value_walk () - parser_walk_tree callback of pt_expr_tree_reads_client_value
 */
static PT_NODE *
pt_reads_client_value_walk (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  bool *reads = (bool *) arg;

  if (node->node_type == PT_EXPR && pt_op_reads_client_value (node->info.expr.op))
    {
      *reads = true;
      *continue_walk = PT_STOP_WALK;
    }
  return node;
}

/*
 * pt_fixed_in_statement_pre () - stop at the first node whose value may change while the statement runs
 *   return: node
 *   parser(in):
 *   node(in):
 *   arg(in/out): bool, set when such a node is found
 *   continue_walk(in/out):
 */
static PT_NODE *
pt_fixed_in_statement_pre (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  bool *varies = (bool *) arg;
  PT_OP_TYPE op;

  *continue_walk = PT_CONTINUE_WALK;

  switch (node->node_type)
    {
    case PT_DATA_TYPE:
      /* names in a type are not column references */
      *continue_walk = PT_LIST_WALK;
      break;

    case PT_NAME:
      /* an interpreter parameter behaves like a constant */
      if (node->info.name.meta_class != PT_PARAMETER)
	{
	  *varies = true;
	}
      break;

    case PT_TUPLE_VALUE:
    case PT_METHOD_CALL:
      *varies = true;
      break;

    case PT_SELECT:
    case PT_UNION:
    case PT_DIFFERENCE:
    case PT_INTERSECTION:
      /* a subquery that reads no outer row runs once for the statement, whatever it computes */
      if (PT_IS_CORRELATED_SUBQUERY (node))
	{
	  *varies = true;
	}
      else
	{
	  *continue_walk = PT_LIST_WALK;
	}
      break;

    case PT_FUNCTION:
      /* a value per group or row (GROUPBY_NUM is an aggregate or analytic one), or code the parser cannot see */
      if (pt_is_aggregate_function (parser, node) || pt_is_analytic_function (parser, node)
	  || node->info.function.function_type == PT_GENERIC || node->info.function.function_type == F_GENERIC)
	{
	  *varies = true;
	}
      break;

    case PT_NODE_POINTER:
      if (node->info.pointer.node != NULL)
	{
	  (void) parser_walk_tree (parser, node->info.pointer.node, pt_fixed_in_statement_pre, varies, NULL, NULL);
	  *continue_walk = PT_LIST_WALK;
	}
      break;

    case PT_EXPR:
      op = node->info.expr.op;

      switch (op)
	{
	case PT_RAND:
	case PT_DRAND:
	  /* without a seed it is one value for the statement; with one, a sequence or a value per row */
	  if (node->info.expr.arg1 != NULL)
	    {
	      *varies = true;
	    }
	  break;

	  /* another value, or a side effect, on every evaluation; or a state the statement's own execution changes
	   * (ROW_COUNT () changes only after the statement) */
	case PT_RANDOM:
	case PT_DRANDOM:
	case PT_SYS_GUID:
	case PT_UUID:
	case PT_INCR:
	case PT_DECR:
	case PT_DEFINE_VARIABLE:
	case PT_LAST_INSERT_ID:
	case PT_EXEC_STATS:
	case PT_TRACE_STATS:
	  *varies = true;
	  break;

	case PT_EVALUATE_VARIABLE:
	  /* the value when it is first read, even if the statement also assigns the variable */
	  break;

	default:
	  /* a row number, a value of the hierarchy row, or a serial */
	  if (PT_IS_NUMBERING_AFTER_EXECUTION (op) || PT_REQUIRES_HIERARCHICAL_QUERY (op) || PT_IS_SERIAL (op))
	    {
	      *varies = true;
	    }
	  break;
	}
      break;

    default:
      break;
    }

  if (*varies)
    {
      *continue_walk = PT_STOP_WALK;
    }

  return node;
}

/*
 * pt_expr_tree_reads_client_value () - whether an expression tree contains an operator that compiles to a value
 *	of the client (pt_op_reads_client_value)
 *   return: true if so
 *   parser(in): parser context
 *   tree(in): expression tree
 */
bool
pt_expr_tree_reads_client_value (PARSER_CONTEXT * parser, PT_NODE * tree)
{
  bool reads = false;

  (void) parser_walk_tree (parser, tree, pt_reads_client_value_walk, &reads, NULL, NULL);
  return reads;
}

/*
 * pt_is_fixed_in_statement () - does an expression keep one value while the statement runs?
 *   return: false if it reads the row or may give another value on another evaluation
 *   parser(in):
 *   expr(in):
 *
 * Note: the seed of a seeded RAND, DRAND, RANDOM or DRANDOM call decides here, for the server (the call's third
 *       operand, pt_make_regu_rand ()), for the client evaluator and for the parallel execution check of the
 *       optimizer (qo_check_serial_block_expr ()). The other lists the optimizer and the caches keep answer other
 *       questions (where an expression may be evaluated, whether one evaluation can be reused) and differ from
 *       this one.
 */
bool
pt_is_fixed_in_statement (PARSER_CONTEXT * parser, PT_NODE * expr)
{
  bool varies = false;

  assert (expr != NULL);

  (void) parser_walk_tree (parser, expr, pt_fixed_in_statement_pre, &varies, NULL, NULL);

  return !varies;
}

/*
 * pt_start_rand_execution () - give a statement execution its own sequences of the fixed-seed random calls
 *   return: the execution it interrupts, for pt_end_rand_execution ()
 *   parser(in):
 *
 * Note: a number is never given twice, so no generator seeded in another execution matches it. A statement run inside
 *       another on the same parser leaves the outer one's sequences as they were, as on the server, where each
 *       statement has its own XASL.
 */
UINT64
pt_start_rand_execution (PARSER_CONTEXT * parser)
{
  UINT64 outer = parser->rand_execution;

  parser->rand_execution = ++parser->rand_executions;

  return outer;
}

/*
 * pt_end_rand_execution () - go back to the statement execution pt_start_rand_execution () interrupted
 *   return: none
 *   parser(in):
 *   outer(in): what pt_start_rand_execution () returned
 */
void
pt_end_rand_execution (PARSER_CONTEXT * parser, UINT64 outer)
{
  parser->rand_execution = outer;
}

/*
 * pt_evaluate_seeded_rand () - the value of a seeded RAND, DRAND, RANDOM or DRANDOM call, by the server's rule
 *   return: none
 *   parser(in):
 *   expr(in): the call
 *   seed(in):
 *   is_double(in): true for DRAND and DRANDOM
 *   result(out):
 */
static void
pt_evaluate_seeded_rand (PARSER_CONTEXT * parser, PT_NODE * expr, int seed, bool is_double, DB_VALUE * result)
{
  struct drand48_data local;
  struct drand48_data *buf = &expr->info.expr.rand_buf;
  bool reseeds;

  if (parser->rand_execution == PT_RAND_OUTSIDE_EXECUTION)
    {
      /* a statement of its own that evaluates the call once: the first value, and nothing kept for later */
      reseeds = true;
    }
  else
    {
      /* decide once in each statement execution; a fixed seed seeds the generator the call keeps for the rest of it */
      if (expr->info.expr.rand_execution != parser->rand_execution)
	{
	  expr->info.expr.rand_execution = parser->rand_execution;
	  expr->info.expr.rand_reseeds = !pt_is_fixed_in_statement (parser, expr->info.expr.arg1);
	  if (!expr->info.expr.rand_reseeds)
	    {
	      srand48_r ((long) seed, buf);
	    }
	}
      reseeds = expr->info.expr.rand_reseeds;
    }

  if (reseeds)
    {
      buf = &local;
      srand48_r ((long) seed, buf);
    }

  if (is_double)
    {
      double d;

      drand48_r (buf, &d);
      db_make_double (result, d);
    }
  else
    {
      long int r;

      lrand48_r (buf, &r);
      db_make_int (result, r);
    }
}

/*
 * pt_evaluate_length_as_varchar () - OCTET_LENGTH or BIT_LENGTH of a late-bind argument value that is not a string
 *   return: 1 if evaluated, 0 on error
 *   parser(in): parser context
 *   op(in): PT_OCTET_LENGTH or PT_BIT_LENGTH
 *   arg(in): the argument value (a session or host variable whose node is PT_TYPE_MAYBE)
 *   arg_node(in): the argument node, for the error message
 *   result(out): the length
 *
 *  Note: the server casts such a value (a number, for example) to VARCHAR and measures the string.
 */
static int
pt_evaluate_length_as_varchar (PARSER_CONTEXT * parser, PT_OP_TYPE op, DB_VALUE * arg, PT_NODE * arg_node,
			       DB_VALUE * result)
{
  DB_VALUE str_val;
  int size;

  assert (op == PT_OCTET_LENGTH || op == PT_BIT_LENGTH);

  db_make_null (&str_val);
  if (tp_value_cast (arg, &str_val, tp_domain_resolve_default (DB_TYPE_VARCHAR), false) != DOMAIN_COMPATIBLE)
    {
      PT_ERRORmf2 (parser, arg_node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_CANT_COERCE_TO,
		   pt_short_print (parser, arg_node), pt_show_type_enum (PT_TYPE_VARCHAR));
      pr_clear_value (&str_val);
      return 0;
    }

  size = db_get_string_size (&str_val);
  db_make_int (result, (op == PT_BIT_LENGTH) ? 8 * size : size);
  pr_clear_value (&str_val);
  return 1;
}

/*
 * pt_get_row_count () - the value of ROW_COUNT (): the rows that the statement executed before changed
 *   return: row count of the session, -1 after a statement that changes no rows
 */
int
pt_get_row_count (void)
{
  int row_count = db_get_row_count_cache ();

  if (row_count == DB_ROW_COUNT_NOT_SET)
    {
      /* the client does not know it yet: read it from the server and keep it */
      db_get_row_count (&row_count);
      db_update_row_count_cache (row_count);
    }
  return row_count;
}

/*
 * pt_cast_error () - report a value that could not be cast
 *   return: none
 *   parser(in): handle to the parser context
 *   node(in): the node of the value
 *   type(in): the type of the cast
 */
static void
pt_cast_error (PARSER_CONTEXT * parser, PT_NODE * node, PT_TYPE_ENUM type)
{
  if (er_errid () == ER_OUT_OF_VIRTUAL_MEMORY)
    {
      PT_ERRORc (parser, node, er_msg ());
      return;
    }

  PT_ERRORmf2 (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_CANT_COERCE_TO,
	       pt_short_print (parser, node), pt_show_type_enum (type));
}

/*
 * pt_evaluate_db_value_expr () - apply op to db_value opds & place it in result
 *   return: 1 if evaluation succeeded, 0 otherwise
 *   parser(in): handle to the parser context
 *   expr(in): the expression to be applied
 *   op(in): a PT_OP_TYPE (the desired operation)
 *   arg1(in): 1st db_value operand
 *   arg2(in): 2nd db_value operand
 *   arg3(in): 3rd db_value operand
 *   result(out): a newly set db_value if successful, untouched otherwise
 *   domain(in): domain of result (for arithmetic & set ops)
 *   o1(in): a PT_NODE containing the source line & column position of arg1
 *   o2(in): a PT_NODE containing the source line & column position of arg2
 *   o3(in): a PT_NODE containing the source line & column position of arg3
 *   qualifier(in): trim qualifier or datetime component specifier
 */

int
pt_evaluate_db_value_expr (PARSER_CONTEXT * parser, PT_NODE * expr, PT_OP_TYPE op, DB_VALUE * arg1, DB_VALUE * arg2,
			   DB_VALUE * arg3, DB_VALUE * result, TP_DOMAIN * domain, PT_NODE * o1, PT_NODE * o2,
			   PT_NODE * o3, PT_MISC_TYPE qualifier)
{
  DB_TYPE typ;
  DB_TYPE typ1, typ2;
  PT_TYPE_ENUM rTyp;
  PT_TYPE_ENUM arg1_type;
  int cmp;
  DB_VALUE_COMPARE_RESULT cmp_result;
  DB_VALUE_COMPARE_RESULT cmp_result2;
  DB_VALUE tmp_val;
  int error, i;
  DB_DATA_STATUS truncation;
  TP_DOMAIN_STATUS dom_status;
  PT_NODE *between_ge_lt, *between_ge_lt_arg1, *between_ge_lt_arg2;
  DB_VALUE *width_bucket_arg2 = NULL, *width_bucket_arg3 = NULL;
  PT_NODE *field_index = NULL;

  assert (parser != NULL);
  assert (domain != NULL);

  if (!arg1 || !result)
    {
      return 0;
    }

  typ = TP_DOMAIN_TYPE (domain);
  rTyp = pt_db_to_type_enum (typ);

  /* do not coerce arg1, arg2 for STRCAT */
  if (op == PT_PLUS && PT_IS_STRING_TYPE (rTyp))
    {
      if (prm_get_bool_value (PRM_ID_PLUS_AS_CONCAT))
	{
	  op = PT_STRCAT;
	}
      else
	{
	  /* parameters should already be coerced to other types */
	  assert (false);
	}
    }

  typ1 = (arg1) ? DB_VALUE_TYPE (arg1) : DB_TYPE_NULL;
  typ2 = (arg2) ? DB_VALUE_TYPE (arg2) : DB_TYPE_NULL;
  cmp = 0;
  db_make_null (result);

  if (pt_op_reads_statement_clock (op, o1) && !pt_sys_clock_available (parser))
    {
      return 0;
    }

  switch (op)
    {
    case PT_NOT:
      if (typ1 == DB_TYPE_NULL)
	{
	  db_make_null (result);	/* not NULL = NULL */
	}
      else if (db_get_int (arg1))
	{
	  db_make_int (result, false);	/* not true = false */
	}
      else
	{
	  db_make_int (result, true);	/* not false = true */
	}
      break;

    case PT_PRIOR:
    case PT_QPRIOR:
    case PT_CONNECT_BY_ROOT:
      if (db_value_clone (arg1, result) != NO_ERROR)
	{
	  return 0;
	}
      break;

    case PT_SYS_CONNECT_BY_PATH:
      return 0;

    case PT_BIT_NOT:
      switch (typ1)
	{
	case DB_TYPE_NULL:
	  db_make_null (result);
	  break;

	case DB_TYPE_INTEGER:
	  db_make_bigint (result, ~((DB_BIGINT) db_get_int (arg1)));
	  break;

	case DB_TYPE_BIGINT:
	  db_make_bigint (result, ~db_get_bigint (arg1));
	  break;

	case DB_TYPE_SHORT:
	  db_make_bigint (result, ~((DB_BIGINT) db_get_short (arg1)));
	  break;

	default:
	  return 0;
	}
      break;

    case PT_BIT_AND:
      {
	DB_BIGINT bi[2];
	DB_TYPE dbtype[2];
	DB_VALUE *dbval[2];
	int i;

	dbtype[0] = typ1;
	dbtype[1] = typ2;
	dbval[0] = arg1;
	dbval[1] = arg2;

	for (i = 0; i < 2; i++)
	  {
	    switch (dbtype[i])
	      {
	      case DB_TYPE_NULL:
		db_make_null (result);
		break;

	      case DB_TYPE_INTEGER:
		bi[i] = (DB_BIGINT) db_get_int (dbval[i]);
		break;

	      case DB_TYPE_BIGINT:
		bi[i] = db_get_bigint (dbval[i]);
		break;

	      case DB_TYPE_SHORT:
		bi[i] = (DB_BIGINT) db_get_short (dbval[i]);
		break;

	      default:
		return 0;
	      }
	  }

	if (dbtype[0] != DB_TYPE_NULL && dbtype[1] != DB_TYPE_NULL)
	  {
	    db_make_bigint (result, bi[0] & bi[1]);
	  }
      }
      break;

    case PT_BIT_OR:
      {
	DB_BIGINT bi[2];
	DB_TYPE dbtype[2];
	DB_VALUE *dbval[2];
	int i;

	dbtype[0] = typ1;
	dbtype[1] = typ2;
	dbval[0] = arg1;
	dbval[1] = arg2;

	for (i = 0; i < 2; i++)
	  {
	    switch (dbtype[i])
	      {
	      case DB_TYPE_NULL:
		db_make_null (result);
		break;

	      case DB_TYPE_INTEGER:
		bi[i] = (DB_BIGINT) db_get_int (dbval[i]);
		break;

	      case DB_TYPE_BIGINT:
		bi[i] = db_get_bigint (dbval[i]);
		break;

	      case DB_TYPE_SHORT:
		bi[i] = (DB_BIGINT) db_get_short (dbval[i]);
		break;

	      default:
		return 0;
	      }
	  }

	if (dbtype[0] != DB_TYPE_NULL && dbtype[1] != DB_TYPE_NULL)
	  {
	    db_make_bigint (result, bi[0] | bi[1]);
	  }
      }
      break;

    case PT_BIT_XOR:
      {
	DB_BIGINT bi[2];
	DB_TYPE dbtype[2];
	DB_VALUE *dbval[2];
	int i;

	dbtype[0] = typ1;
	dbtype[1] = typ2;
	dbval[0] = arg1;
	dbval[1] = arg2;

	for (i = 0; i < 2; i++)
	  {
	    switch (dbtype[i])
	      {
	      case DB_TYPE_NULL:
		db_make_null (result);
		break;

	      case DB_TYPE_INTEGER:
		bi[i] = (DB_BIGINT) db_get_int (dbval[i]);
		break;

	      case DB_TYPE_BIGINT:
		bi[i] = db_get_bigint (dbval[i]);
		break;

	      case DB_TYPE_SHORT:
		bi[i] = (DB_BIGINT) db_get_short (dbval[i]);
		break;

	      default:
		return 0;
	      }
	  }

	if (dbtype[0] != DB_TYPE_NULL && dbtype[1] != DB_TYPE_NULL)
	  {
	    db_make_bigint (result, bi[0] ^ bi[1]);
	  }
      }
      break;

    case PT_BITSHIFT_LEFT:
    case PT_BITSHIFT_RIGHT:
      {
	DB_BIGINT bi[2];
	DB_TYPE dbtype[2];
	DB_VALUE *dbval[2];
	int i;

	dbtype[0] = typ1;
	dbtype[1] = typ2;
	dbval[0] = arg1;
	dbval[1] = arg2;

	for (i = 0; i < 2; i++)
	  {
	    switch (dbtype[i])
	      {
	      case DB_TYPE_NULL:
		db_make_null (result);
		break;

	      case DB_TYPE_INTEGER:
		bi[i] = (DB_BIGINT) db_get_int (dbval[i]);
		break;

	      case DB_TYPE_BIGINT:
		bi[i] = db_get_bigint (dbval[i]);
		break;

	      case DB_TYPE_SHORT:
		bi[i] = (DB_BIGINT) db_get_short (dbval[i]);
		break;

	      default:
		return 0;
	      }
	  }

	if (dbtype[0] != DB_TYPE_NULL && dbtype[1] != DB_TYPE_NULL)
	  {
	    if (bi[1] < (int) (sizeof (DB_BIGINT) * 8) && bi[1] >= 0)
	      {
		if (op == PT_BITSHIFT_LEFT)
		  {
		    db_make_bigint (result, ((UINT64) bi[0]) << ((UINT64) bi[1]));
		  }
		else
		  {
		    db_make_bigint (result, ((UINT64) bi[0]) >> ((UINT64) bi[1]));
		  }
	      }
	    else
	      {
		db_make_bigint (result, 0);
	      }
	  }
      }
      break;

    case PT_DIV:
    case PT_MOD:
      {
	DB_BIGINT bi[2];
	DB_TYPE dbtype[2];
	DB_VALUE *dbval[2];
	int i;

	dbtype[0] = typ1;
	dbtype[1] = typ2;
	dbval[0] = arg1;
	dbval[1] = arg2;

	for (i = 0; i < 2; i++)
	  {
	    switch (dbtype[i])
	      {
	      case DB_TYPE_NULL:
		db_make_null (result);
		break;

	      case DB_TYPE_INTEGER:
		bi[i] = (DB_BIGINT) db_get_int (dbval[i]);
		break;

	      case DB_TYPE_BIGINT:
		bi[i] = db_get_bigint (dbval[i]);
		break;

	      case DB_TYPE_SHORT:
		bi[i] = (DB_BIGINT) db_get_short (dbval[i]);
		break;

	      default:
		return 0;
	      }
	  }

	if (dbtype[0] != DB_TYPE_NULL && dbtype[1] != DB_TYPE_NULL)
	  {
	    if (bi[1] != 0)
	      {
		if (op == PT_DIV)
		  {
		    if (typ1 == DB_TYPE_INTEGER)
		      {
			if (OR_CHECK_INT_DIV_OVERFLOW (bi[0], bi[1]))
			  {
			    goto overflow;
			  }
			db_make_int (result, (INT32) (bi[0] / bi[1]));
		      }
		    else if (typ1 == DB_TYPE_BIGINT)
		      {
			if (OR_CHECK_BIGINT_DIV_OVERFLOW (bi[0], bi[1]))
			  {
			    goto overflow;
			  }
			db_make_bigint (result, bi[0] / bi[1]);
		      }
		    else
		      {
			if (OR_CHECK_SHORT_DIV_OVERFLOW (bi[0], bi[1]))
			  {
			    goto overflow;
			  }
			db_make_short (result, (INT16) (bi[0] / bi[1]));
		      }
		  }
		else if (OR_CHECK_BIGINT_DIV_OVERFLOW (bi[0], bi[1]))
		  {
		    /* MIN % -1 is 0; computing it would trap on the machine divide instruction */
		    if (typ1 == DB_TYPE_INTEGER)
		      {
			db_make_int (result, 0);
		      }
		    else if (typ1 == DB_TYPE_BIGINT)
		      {
			db_make_bigint (result, 0);
		      }
		    else
		      {
			db_make_short (result, 0);
		      }
		  }
		else
		  {
		    if (typ1 == DB_TYPE_INTEGER)
		      {
			db_make_int (result, (INT32) (bi[0] % bi[1]));
		      }
		    else if (typ1 == DB_TYPE_BIGINT)
		      {
			db_make_bigint (result, bi[0] % bi[1]);
		      }
		    else
		      {
			db_make_short (result, (INT16) (bi[0] % bi[1]));
		      }
		  }
	      }
	    else
	      {
		PT_ERRORm (parser, o2, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_ZERO_DIVIDE);
		return 0;
	      }
	  }
      }
      break;

    case PT_IF:
      {				/* Obs: when this case occurs both args are the same type */
	if (DB_IS_NULL (arg1))
	  {
	    if (db_value_clone (arg3, result) != NO_ERROR)
	      {
		return 0;
	      }
	  }
	else
	  {
	    if (db_get_int (arg1))
	      {
		if (db_value_clone (arg2, result) != NO_ERROR)
		  {
		    return 0;
		  }
	      }
	    else
	      {
		if (db_value_clone (arg3, result) != NO_ERROR)
		  {
		    return 0;
		  }
	      }
	  }
      }
      break;

    case PT_IFNULL:
    case PT_COALESCE:
    case PT_NVL:
      {
	DB_VALUE *src;
	TP_DOMAIN *target_domain = NULL;
	PT_NODE *target_node;

	if (typ == DB_TYPE_VARIABLE)
	  {
	    TP_DOMAIN *arg1_domain, *arg2_domain;
	    TP_DOMAIN tmp_arg1_domain, tmp_arg2_domain;

	    arg1_domain = tp_domain_resolve_value (arg1, &tmp_arg1_domain);
	    arg2_domain = tp_domain_resolve_value (arg2, &tmp_arg2_domain);
	    if (arg1_domain == NULL || arg2_domain == NULL)
	      {
		PT_ERRORc (parser, (arg1_domain == NULL) ? o1 : o2, er_msg ());
		return 0;
	      }

	    target_domain = tp_infer_common_domain (arg1_domain, arg2_domain);
	    if (target_domain == NULL)
	      {
		PT_ERRORc (parser, o1, er_msg ());
		return 0;
	      }
	  }
	else
	  {
	    target_domain = domain;
	  }

	if (typ1 == DB_TYPE_NULL)
	  {
	    src = arg2;
	    target_node = o2;
	  }
	else
	  {
	    src = arg1;
	    target_node = o1;
	  }

	if (tp_value_cast (src, result, target_domain, false) != DOMAIN_COMPATIBLE)
	  {
	    rTyp = pt_db_to_type_enum (target_domain->type->id);
	    pt_cast_error (parser, target_node, rTyp);

	    return 0;
	  }
      }
      return 1;

    case PT_NVL2:
      {
	DB_VALUE *src;
	PT_NODE *target_node;
	TP_DOMAIN *target_domain = NULL;
	TP_DOMAIN *tmp_domain = NULL;

	if (typ == DB_TYPE_VARIABLE)
	  {
	    TP_DOMAIN *arg1_domain, *arg2_domain, *arg3_domain;
	    TP_DOMAIN tmp_arg1_domain, tmp_arg2_domain, tmp_arg3_domain;

	    arg1_domain = tp_domain_resolve_value (arg1, &tmp_arg1_domain);
	    arg2_domain = tp_domain_resolve_value (arg2, &tmp_arg2_domain);
	    arg3_domain = tp_domain_resolve_value (arg3, &tmp_arg3_domain);
	    if (arg1_domain == NULL || arg2_domain == NULL || arg3_domain == NULL)
	      {
		PT_ERRORc (parser, (arg1_domain == NULL) ? o1 : (arg2_domain == NULL) ? o2 : o3, er_msg ());
		return 0;
	      }

	    tmp_domain = tp_infer_common_domain (arg1_domain, arg2_domain);
	    target_domain = tmp_domain != NULL ? tp_infer_common_domain (tmp_domain, arg3_domain) : NULL;
	    if (target_domain == NULL)
	      {
		PT_ERRORc (parser, o1, er_msg ());
		return 0;
	      }
	  }
	else
	  {
	    target_domain = domain;
	  }

	if (typ1 == DB_TYPE_NULL)
	  {
	    src = arg3;
	    target_node = o3;
	  }
	else
	  {
	    src = arg2;
	    target_node = o2;
	  }

	if (tp_value_cast (src, result, target_domain, false) != DOMAIN_COMPATIBLE)
	  {
	    rTyp = pt_db_to_type_enum (target_domain->type->id);
	    pt_cast_error (parser, target_node, rTyp);
	    return 0;
	  }
      }
      return 1;

    case PT_ISNULL:
      if (DB_IS_NULL (arg1))
	{
	  db_make_int (result, true);
	}
      else
	{
	  db_make_int (result, false);
	}
      break;

    case PT_UNARY_MINUS:
      switch (typ1)
	{
	case DB_TYPE_NULL:
	  db_make_null (result);	/* -NA = NA, -NULL = NULL */
	  break;

	case DB_TYPE_INTEGER:
	  if (db_get_int (arg1) == DB_INT32_MIN)
	    {
	      goto overflow;
	    }
	  else
	    {
	      db_make_int (result, -db_get_int (arg1));
	    }
	  break;

	case DB_TYPE_BIGINT:
	  if (db_get_bigint (arg1) == DB_BIGINT_MIN)
	    {
	      goto overflow;
	    }
	  else
	    {
	      db_make_bigint (result, -db_get_bigint (arg1));
	    }
	  break;

	case DB_TYPE_SHORT:
	  if (db_get_short (arg1) == DB_INT16_MIN)
	    {
	      goto overflow;
	    }
	  else
	    {
	      db_make_short (result, -db_get_short (arg1));
	    }
	  break;

	case DB_TYPE_FLOAT:
	  db_make_float (result, -db_get_float (arg1));
	  break;

	case DB_TYPE_DOUBLE:
	  db_make_double (result, -db_get_double (arg1));
	  break;

	case DB_TYPE_NUMERIC:
	  {
	    int precision = 0, scale = 0, digits = 0;
	    bool is_float_numeric = false;
	    db_get_numeric_precision_and_scale (arg1, &precision, &scale, &digits, &is_float_numeric);

	    bool is_value_negative = !arg1->domain.numeric_info.is_value_negative;
	    if (is_value_negative && numeric_db_value_is_zero (arg1))
	      {
		/* Prevent -0; zero is always treated as positive. */
		is_value_negative = false;
	      }

	    db_make_numeric (result, db_get_numeric (arg1), precision, scale, DB_NUMERIC_BUF_SIZE, is_value_negative,
			     digits, is_float_numeric);
	  }
	  break;

	case DB_TYPE_MONETARY:
	  db_make_monetary (result, DB_CURRENCY_DEFAULT, -db_get_monetary (arg1)->amount);
	  break;

	case DB_TYPE_CHAR:
	case DB_TYPE_VARCHAR:
	  domain = tp_domain_resolve_default (DB_TYPE_DOUBLE);
	  db_make_null (&tmp_val);
	  /* force explicit cast ; scenario : INSERT INTO t VALUE(-?) , USING '10', column is INTEGER */
	  if (tp_value_cast (arg1, &tmp_val, domain, false) != DOMAIN_COMPATIBLE)
	    {
	      if (prm_get_bool_value (PRM_ID_RETURN_NULL_ON_FUNCTION_ERRORS) == false)
		{
		  PT_ERRORmf2 (parser, o1, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_CANT_COERCE_TO,
			       parser_print_tree (parser, o1), pt_show_type_enum (PT_TYPE_DOUBLE));
		  return 0;
		}
	      else
		{
		  db_make_null (result);
		  er_clear ();
		  return 1;
		}
	    }
	  else
	    {
	      pr_clear_value (arg1);
	      *arg1 = tmp_val;
	      db_make_double (result, -db_get_double (arg1));
	    }
	  break;

	default:
	  return 0;		/* an unhandled type is a failure */
	}
      break;

    case PT_IS_NULL:
      if (typ1 == DB_TYPE_NULL)
	{
	  db_make_int (result, true);
	}
      else
	{
	  db_make_int (result, false);
	}
      break;

    case PT_IS_NOT_NULL:
      if (typ1 == DB_TYPE_NULL)
	{
	  db_make_int (result, false);
	}
      else
	{
	  db_make_int (result, true);
	}
      break;

    case PT_IS:
    case PT_IS_NOT:
      {
	int _true, _false;

	_true = (op == PT_IS) ? 1 : 0;
	_false = 1 - _true;

	if (DB_IS_NULL (arg1))
	  {
	    if (DB_IS_NULL (arg2))
	      {
		db_make_int (result, _true);
	      }
	    else
	      {
		db_make_int (result, _false);
	      }
	  }
	else
	  {
	    if (DB_IS_NULL (arg2))
	      {
		db_make_int (result, _false);
	      }
	    else
	      {
		if (db_get_int (arg1) == db_get_int (arg2))
		  {
		    db_make_int (result, _true);
		  }
		else
		  {
		    db_make_int (result, _false);
		  }
	      }
	  }
      }
      break;

    case PT_TYPEOF:
      if (db_typeof_dbval (result, arg1) != NO_ERROR)
	{
	  db_make_null (result);
	}
      break;
    case PT_CONCAT_WS:
      if (DB_VALUE_TYPE (arg3) == DB_TYPE_NULL)
	{
	  db_make_null (result);
	  break;
	}
      [[fallthrough]];
    case PT_CONCAT:
      if (typ1 == DB_TYPE_NULL || (typ2 == DB_TYPE_NULL && o2))
	{
	  bool check_empty_string;
	  check_empty_string = (prm_get_bool_value (PRM_ID_ORACLE_STYLE_EMPTY_STRING)) ? true : false;

	  if (!check_empty_string || !PT_IS_STRING_TYPE (rTyp))
	    {
	      if (op != PT_CONCAT_WS)
		{
		  db_make_null (result);
		  break;
		}
	    }
	}

      /* screen out cases we don't evaluate */
      if (!PT_IS_STRING_TYPE (rTyp))
	{
	  return 0;
	}

      switch (typ)
	{
	case DB_TYPE_CHAR:
	case DB_TYPE_VARCHAR:
	case DB_TYPE_BIT:
	case DB_TYPE_VARBIT:
	  if (o2)
	    {
	      if (op == PT_CONCAT_WS)
		{
		  if (typ1 == DB_TYPE_NULL)
		    {
		      if (db_value_clone (arg2, result) != NO_ERROR)
			{
			  return 0;
			}
		    }
		  else if (typ2 == DB_TYPE_NULL)
		    {
		      if (db_value_clone (arg1, result) != NO_ERROR)
			{
			  return 0;
			}
		    }
		  else
		    {
		      if (db_string_concatenate (arg1, arg3, &tmp_val, &truncation) < 0 || truncation != DATA_STATUS_OK)
			{
			  PT_ERRORc (parser, o1, er_msg ());
			  return 0;
			}
		      if (db_string_concatenate (&tmp_val, arg2, result, &truncation) < 0
			  || truncation != DATA_STATUS_OK)
			{
			  PT_ERRORc (parser, o1, er_msg ());
			  return 0;
			}
		    }
		}
	      else
		{
		  if (db_string_concatenate (arg1, arg2, result, &truncation) < 0 || truncation != DATA_STATUS_OK)
		    {
		      PT_ERRORc (parser, o1, er_msg ());
		      return 0;
		    }
		}
	    }
	  else
	    {
	      if (db_value_clone (arg1, result) != NO_ERROR)
		{
		  return 0;
		}
	    }
	  break;

	default:
	  return 0;
	}

      break;

    case PT_FIELD:
      if (o1->node_type != PT_VALUE || (o2 && o2->node_type != PT_VALUE) || o3->node_type != PT_VALUE)
	{
	  return 0;
	}

      if (DB_IS_NULL (arg3))
	{
	  db_make_int (result, 0);
	  break;
	}

      /* the index node hangs on the search value of the expression; a host variable that pt_fold_const_expr () replaced
       * by its value is a new node without it */
      field_index = o3->next;
      if (field_index == NULL && expr->info.expr.arg3 != NULL)
	{
	  field_index = expr->info.expr.arg3->next;
	}

      if (field_index != NULL && field_index->info.value.data_value.i == 1)
	{
	  if (tp_value_compare (arg3, arg1, 1, 0) == DB_EQ)
	    {
	      db_make_int (result, 1);
	    }
	  else if (tp_value_compare (arg3, arg2, 1, 0) == DB_EQ)
	    {
	      db_make_int (result, 2);
	    }
	  else
	    {
	      db_make_int (result, 0);
	    }
	}
      else
	{
	  i = db_get_int (arg1);
	  if (i > 0)
	    {
	      db_make_int (result, i);
	    }
	  else
	    {
	      if (tp_value_compare (arg3, arg2, 1, 0) == DB_EQ)
		{
		  if (field_index != NULL)
		    {
		      db_make_int (result, field_index->info.value.data_value.i);
		    }
		}
	      else
		{
		  db_make_int (result, 0);
		}
	    }
	}
      break;

    case PT_LEFT:
      if (!DB_IS_NULL (arg1) && !DB_IS_NULL (arg2))
	{
	  DB_VALUE tmp_val2;
	  if (tp_value_coerce (arg2, &tmp_val2, &tp_Integer_domain) != DOMAIN_COMPATIBLE)
	    {
	      PT_ERRORmf2 (parser, o1, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_CANT_COERCE_TO,
			   parser_print_tree (parser, o2), pt_show_type_enum (PT_TYPE_INTEGER));
	      return 0;
	    }

	  db_make_int (&tmp_val, 0);
	  error = db_string_substring (SUBSTRING, arg1, &tmp_val, &tmp_val2, result);
	  if (error < 0)
	    {
	      PT_ERRORc (parser, o1, er_msg ());
	      return 0;
	    }
	  else
	    {
	      return 1;
	    }
	}
      else
	{
	  db_make_null (result);
	  return 1;
	}

    case PT_RIGHT:
      if (!DB_IS_NULL (arg1) && !DB_IS_NULL (arg2))
	{
	  DB_VALUE tmp_val2;

	  if (QSTR_IS_BIT (typ1))
	    {
	      if (db_string_bit_length (arg1, &tmp_val) != NO_ERROR)
		{
		  PT_ERRORc (parser, o1, er_msg ());
		  return 0;
		}
	    }
	  else
	    {
	      if (db_string_char_length (arg1, &tmp_val) != NO_ERROR)
		{
		  PT_ERRORc (parser, o1, er_msg ());
		  return 0;
		}
	    }
	  if (DB_IS_NULL (&tmp_val))
	    {
	      PT_ERRORc (parser, o1, er_msg ());
	      return 0;
	    }

	  if (tp_value_coerce (arg2, &tmp_val2, &tp_Integer_domain) != DOMAIN_COMPATIBLE)
	    {
	      PT_ERRORmf2 (parser, o1, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_CANT_COERCE_TO,
			   parser_print_tree (parser, o2), pt_show_type_enum (PT_TYPE_INTEGER));
	      return 0;
	    }

	  /* If len, defined as second argument, is negative value, RIGHT function returns the entire string. It's same
	   * behavior with LEFT and SUBSTRING. */
	  if (db_get_int (&tmp_val2) < 0)
	    {
	      db_make_int (&tmp_val, 0);
	    }
	  else
	    {
	      db_make_int (&tmp_val, db_get_int (&tmp_val) - db_get_int (&tmp_val2) + 1);
	    }
	  error = db_string_substring (SUBSTRING, arg1, &tmp_val, &tmp_val2, result);
	  if (error < 0)
	    {
	      PT_ERRORc (parser, o1, er_msg ());
	      return 0;
	    }
	  else
	    {
	      return 1;
	    }
	}
      else
	{
	  db_make_null (result);
	  return 1;
	}

    case PT_REPEAT:
      {
	if (!DB_IS_NULL (arg1) && !DB_IS_NULL (arg2))
	  {
	    error = db_string_repeat (arg1, arg2, result);
	    if (error < 0)
	      {
		PT_ERRORc (parser, o1, er_msg ());
		return 0;
	      }
	    else
	      {
		return 1;
	      }
	  }
	else
	  {
	    db_make_null (result);
	    return 1;
	  }
      }
      /* break is not needed because of return(s) */
    case PT_SPACE:
      {
	if (DB_IS_NULL (arg1))
	  {
	    db_make_null (result);
	    return 1;
	  }
	else
	  {
	    error = db_string_space (arg1, result);
	    if (error < 0)
	      {
		PT_ERRORc (parser, o1, er_msg ());
		return 0;
	      }
	    else
	      {
		return 1;
	      }
	  }
      }
      break;

    case PT_LOCATE:
      if (DB_IS_NULL (arg1) || DB_IS_NULL (arg2) || (o3 && DB_IS_NULL (arg3)))
	{
	  db_make_null (result);
	}
      else
	{
	  if (!o3)
	    {
	      if (db_string_position (arg1, arg2, result) != NO_ERROR)
		{
		  PT_ERRORc (parser, o1, er_msg ());
		  return 0;
		}
	    }
	  else
	    {
	      DB_VALUE tmp_len, tmp_arg3;
	      int tmp = db_get_int (arg3);
	      if (tmp < 1)
		{
		  db_make_int (&tmp_arg3, 1);
		}
	      else
		{
		  db_make_int (&tmp_arg3, tmp);
		}

	      if (db_string_char_length (arg2, &tmp_len) != NO_ERROR)
		{
		  PT_ERRORc (parser, o2, er_msg ());
		  return 0;
		}
	      if (DB_IS_NULL (&tmp_len))
		{
		  PT_ERRORc (parser, o2, er_msg ());
		  return 0;
		}

	      db_make_int (&tmp_len, db_get_int (&tmp_len) - db_get_int (&tmp_arg3) + 1);

	      if (db_string_substring (SUBSTRING, arg2, &tmp_arg3, &tmp_len, &tmp_val) != NO_ERROR)
		{
		  PT_ERRORc (parser, o2, er_msg ());
		  return 0;
		}

	      if (db_string_position (arg1, &tmp_val, result) != NO_ERROR)
		{
		  PT_ERRORc (parser, o1, er_msg ());
		  return 0;
		}
	      if (db_get_int (result) > 0)
		{
		  db_make_int (result, db_get_int (result) + db_get_int (&tmp_arg3) - 1);
		}
	    }
	}
      break;

    case PT_MID:
      if (DB_IS_NULL (arg1) || DB_IS_NULL (arg2) || DB_IS_NULL (arg3))
	{
	  db_make_null (result);
	}
      else
	{
	  DB_VALUE tmp_len, tmp_arg2, tmp_arg3;
	  int pos, len;

	  pos = db_get_int (arg2);
	  len = db_get_int (arg3);

	  if (pos < 0)
	    {
	      if (QSTR_IS_BIT (typ1))
		{
		  if (db_string_bit_length (arg1, &tmp_len) != NO_ERROR)
		    {
		      PT_ERRORc (parser, o1, er_msg ());
		      return 0;
		    }
		}
	      else
		{
		  if (db_string_char_length (arg1, &tmp_len) != NO_ERROR)
		    {
		      PT_ERRORc (parser, o1, er_msg ());
		      return 0;
		    }
		}
	      if (DB_IS_NULL (&tmp_len))
		{
		  PT_ERRORc (parser, o1, er_msg ());
		  return 0;
		}
	      pos = pos + db_get_int (&tmp_len) + 1;
	    }

	  if (pos < 1)
	    {
	      db_make_int (&tmp_arg2, 1);
	    }
	  else
	    {
	      db_make_int (&tmp_arg2, pos);
	    }

	  if (len < 1)
	    {
	      db_make_int (&tmp_arg3, 0);
	    }
	  else
	    {
	      db_make_int (&tmp_arg3, len);
	    }

	  error = db_string_substring (SUBSTRING, arg1, &tmp_arg2, &tmp_arg3, result);
	  if (error < 0)
	    {
	      PT_ERRORc (parser, o1, er_msg ());
	      return 0;
	    }
	  else
	    {
	      return 1;
	    }
	}
      break;

    case PT_STRCMP:
      if (DB_IS_NULL (arg1) || DB_IS_NULL (arg2))
	{
	  db_make_null (result);
	}
      else
	{
	  if (db_string_compare (arg1, arg2, result) != NO_ERROR)
	    {
	      PT_ERRORc (parser, o1, er_msg ());
	      return 0;
	    }

	  cmp = db_get_int (result);
	  if (cmp < 0)
	    {
	      cmp = -1;
	    }
	  else if (cmp > 0)
	    {
	      cmp = 1;
	    }
	  db_make_int (result, cmp);
	}
      break;

    case PT_REVERSE:
      if (DB_IS_NULL (arg1))
	{
	  db_make_null (result);
	}
      else
	{
	  if (db_string_reverse (arg1, result) != NO_ERROR)
	    {
	      PT_ERRORc (parser, o1, er_msg ());
	      return 0;
	    }
	}
      break;

    case PT_DISK_SIZE:
      if (DB_IS_NULL (arg1))
	{
	  db_make_int (result, 0);
	}
      else
	{
	  db_make_int (result, pr_data_writeval_disk_size (arg1));
	  /* call pr_data_writeval_disk_size function to return the size on disk */
	  pr_clear_compressed_string (arg1);
	}
      break;

    case PT_BIT_COUNT:
      if (db_bit_count_dbval (result, arg1) != NO_ERROR)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      break;

    case PT_EXISTS:
      if (TP_IS_SET_TYPE (typ1))
	{
	  if (db_set_size (db_get_set (arg1)) > 0)
	    {
	      db_make_int (result, true);
	    }
	  else
	    {
	      db_make_int (result, false);
	    }
	}
      else
	{
	  if (o1->node_type == PT_VALUE && o1->info.value.is_false_where)
	    {
	      db_make_int (result, false);
	    }
	  else
	    {
	      db_make_int (result, true);
	    }
	}
      break;

    case PT_AND:
      if ((typ1 == DB_TYPE_NULL && typ2 == DB_TYPE_NULL) || (typ1 == DB_TYPE_NULL && db_get_int (arg2))
	  || (typ2 == DB_TYPE_NULL && db_get_int (arg1)))
	{
	  db_make_null (result);
	}
      else if (typ1 != DB_TYPE_NULL && db_get_int (arg1) && typ2 != DB_TYPE_NULL && db_get_int (arg2))
	{
	  db_make_int (result, true);
	}
      else
	{
	  db_make_int (result, false);
	}
      break;

    case PT_OR:
      if ((typ1 == DB_TYPE_NULL && typ2 == DB_TYPE_NULL) || (typ1 == DB_TYPE_NULL && !db_get_int (arg2))
	  || (typ2 == DB_TYPE_NULL && !db_get_int (arg1)))
	{
	  db_make_null (result);
	}
      else if (typ1 != DB_TYPE_NULL && !db_get_int (arg1) && typ2 != DB_TYPE_NULL && !db_get_int (arg2))
	{
	  db_make_int (result, false);
	}
      else
	{
	  db_make_int (result, true);
	}
      break;

    case PT_XOR:
      if (typ1 == DB_TYPE_NULL || typ2 == DB_TYPE_NULL)
	{
	  db_make_null (result);
	}
      else if ((!db_get_int (arg1) && !db_get_int (arg2)) || (db_get_int (arg1) && db_get_int (arg2)))
	{
	  db_make_int (result, false);
	}
      else
	{
	  db_make_int (result, true);
	}
      break;

    case PT_PLUS:
    case PT_MINUS:
    case PT_TIMES:
    case PT_DIVIDE:
      if (typ == DB_TYPE_VARIABLE && pt_is_op_hv_late_bind (op))
	{
	  rTyp = pt_common_type (pt_db_to_type_enum (typ1), pt_db_to_type_enum (typ2));
	  /* TODO: override common type for plus, minus this should be done in a more generic code : but,
	   * pt_common_type_op is expected to return TYPE_NONE in this case */
	  if (PT_IS_CHAR_STRING_TYPE (rTyp) && (op != PT_PLUS || prm_get_bool_value (PRM_ID_PLUS_AS_CONCAT) == false))
	    {
	      rTyp = PT_TYPE_DOUBLE;
	    }
	  typ = pt_type_enum_to_db (rTyp);
	  domain = tp_domain_resolve_default (typ);
	}

      if (typ1 == DB_TYPE_NULL || typ2 == DB_TYPE_NULL)
	{
	  bool check_empty_string;

	  check_empty_string = ((prm_get_bool_value (PRM_ID_ORACLE_STYLE_EMPTY_STRING)) ? true : false);
	  if (!check_empty_string || op != PT_PLUS || !PT_IS_STRING_TYPE (rTyp))
	    {
	      db_make_null (result);	/* NULL arith_op any = NULL */
	      break;
	    }
	}

      /* screen out cases we don't evaluate */
      if (!PT_IS_NUMERIC_TYPE (rTyp) && !PT_IS_STRING_TYPE (rTyp) && rTyp != PT_TYPE_SET && rTyp != PT_TYPE_MULTISET
	  && rTyp != PT_TYPE_SEQUENCE && !PT_IS_DATE_TIME_TYPE (rTyp))
	{
	  return 0;
	}

      /* don't coerce dates and times */
      if (!TP_IS_DATE_OR_TIME_TYPE (typ)
	  && !((typ == DB_TYPE_INTEGER || typ == DB_TYPE_BIGINT) && (TP_IS_DATE_OR_TIME_TYPE (typ1) && typ1 == typ2)))
	{
	  /* coerce operands to data type of result */
	  if (typ1 != typ)
	    {
	      db_make_null (&tmp_val);
	      /* force explicit cast ; scenario : INSERT INTO t VALUE(''1''+?) , USING 10, column is INTEGER */
	      if (tp_value_cast (arg1, &tmp_val, domain, false) != DOMAIN_COMPATIBLE)
		{
		  PT_ERRORmf2 (parser, o1, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_CANT_COERCE_TO,
			       parser_print_tree (parser, o1), pt_show_type_enum (rTyp));

		  return 0;
		}
	      else
		{
		  pr_clear_value (arg1);
		  *arg1 = tmp_val;
		  /* the cases below pick the operand reader by typ1 */
		  typ1 = typ;
		}
	    }

	  if (typ2 != typ)
	    {
	      db_make_null (&tmp_val);
	      /* force explicit cast ; scenario: INSERT INTO t VALUE(? + ''1'') , USING 10, column is INTEGER */
	      if (tp_value_cast (arg2, &tmp_val, domain, false) != DOMAIN_COMPATIBLE)
		{
		  PT_ERRORmf2 (parser, o2, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_CANT_COERCE_TO,
			       parser_print_tree (parser, o2), pt_show_type_enum (rTyp));

		  return 0;
		}
	      else
		{
		  pr_clear_value (arg2);
		  *arg2 = tmp_val;
		  typ2 = typ;
		}
	    }
	}

      switch (op)
	{
	case PT_PLUS:
	  switch (typ)
	    {
	    case DB_TYPE_SET:
	    case DB_TYPE_MULTISET:
	    case DB_TYPE_SEQUENCE:
	      if (!pt_union_sets (parser, domain, arg1, arg2, result, o2))
		{
		  return 0;	/* set union failed */
		}
	      break;

	    case DB_TYPE_CHAR:
	    case DB_TYPE_VARCHAR:
	    case DB_TYPE_BIT:
	    case DB_TYPE_VARBIT:
	      if (db_string_concatenate (arg1, arg2, result, &truncation) < 0 || truncation != DATA_STATUS_OK)
		{
		  PT_ERRORc (parser, o1, er_msg ());
		  return 0;
		}
	      break;

	    case DB_TYPE_INTEGER:
	      {
		int i1, i2, itmp;

		i1 = db_get_int (arg1);
		i2 = db_get_int (arg2);
		if (OR_ADD_OVERFLOW (i1, i2, &itmp))
		  goto overflow;
		else
		  db_make_int (result, itmp);
		break;
	      }

	    case DB_TYPE_BIGINT:
	      {
		DB_BIGINT bi1, bi2, bitmp;

		bi1 = db_get_bigint (arg1);
		bi2 = db_get_bigint (arg2);
		if (OR_ADD_OVERFLOW (bi1, bi2, &bitmp))
		  goto overflow;
		else
		  db_make_bigint (result, bitmp);
		break;
	      }

	    case DB_TYPE_SHORT:
	      {
		short s1, s2, stmp;

		s1 = db_get_short (arg1);
		s2 = db_get_short (arg2);
		if (OR_ADD_OVERFLOW (s1, s2, &stmp))
		  goto overflow;
		else
		  db_make_short (result, stmp);
		break;
	      }

	    case DB_TYPE_FLOAT:
	      {
		float ftmp;

		ftmp = db_get_float (arg1) + db_get_float (arg2);
		if (OR_CHECK_FLOAT_OVERFLOW (ftmp))
		  goto overflow;
		else
		  db_make_float (result, ftmp);
		break;
	      }

	    case DB_TYPE_DOUBLE:
	      {
		double dtmp;

		dtmp = db_get_double (arg1) + db_get_double (arg2);
		if (OR_CHECK_DOUBLE_OVERFLOW (dtmp))
		  {
		    goto overflow;
		  }
		else
		  {
		    db_make_double (result, dtmp);
		  }
		break;
	      }

	    case DB_TYPE_NUMERIC:
	      if (float_numeric_db_value_add (arg1, arg2, result) != NO_ERROR)
		{
		  PT_ERRORc (parser, o1, er_msg ());
		  return 0;
		}

	      dom_status = tp_value_coerce (result, result, domain);
	      if (dom_status != DOMAIN_COMPATIBLE)
		{
		  (void) tp_domain_status_er_set (dom_status, ARG_FILE_LINE, result, domain);
		  return 0;
		}
	      break;

	    case DB_TYPE_MONETARY:
	      {
		double dtmp;

		dtmp = (db_get_monetary (arg1)->amount + db_get_monetary (arg2)->amount);
		if (OR_CHECK_DOUBLE_OVERFLOW (dtmp))
		  {
		    goto overflow;
		  }
		else
		  {
		    db_make_monetary (result, DB_CURRENCY_DEFAULT, dtmp);
		  }
		break;
	      }

	    case DB_TYPE_TIME:
	      {
		DB_TIME time, result_time;
		int hour, minute, second;
		DB_BIGINT itmp;
		DB_VALUE *other;

		if (DB_VALUE_TYPE (arg1) == DB_TYPE_TIME)
		  {
		    time = *db_get_time (arg1);
		    other = arg2;
		  }
		else
		  {
		    time = *db_get_time (arg2);
		    other = arg1;
		  }

		switch (DB_VALUE_TYPE (other))
		  {
		  case DB_TYPE_INTEGER:
		    itmp = db_get_int (other);	/* SECONDS_OF_ONE_DAY */
		    break;
		  case DB_TYPE_SMALLINT:
		    itmp = db_get_short (other);	/* SECONDS_OF_ONE_DAY */
		    break;
		  case DB_TYPE_BIGINT:
		    itmp = db_get_bigint (other);	/* SECONDS_OF_ONE_DAY */
		    break;
		  default:
		    return 0;
		  }
		if (itmp < 0)
		  {
		    DB_TIME uother = (DB_TIME) ((-itmp) % 86400);
		    if (time < uother)
		      {
			time += 86400;
		      }
		    result_time = time - uother;
		  }
		else
		  {
		    result_time = (itmp + time) % 86400;
		  }
		db_time_decode (&result_time, &hour, &minute, &second);
		db_make_time (result, hour, minute, second);
	      }
	      break;

	    case DB_TYPE_TIMESTAMP:
	    case DB_TYPE_TIMESTAMPLTZ:
	      {
		DB_UTIME *utime, result_utime;
		DB_BIGINT utime_sum;
		DB_VALUE *other;
		DB_BIGINT bi;

		if (DB_VALUE_TYPE (arg1) == DB_TYPE_TIMESTAMP || DB_VALUE_TYPE (arg1) == DB_TYPE_TIMESTAMPLTZ)
		  {
		    utime = db_get_timestamp (arg1);
		    other = arg2;
		  }
		else
		  {
		    utime = db_get_timestamp (arg2);
		    other = arg1;
		  }

		if (*utime == 0)
		  {
		    /* operation with zero date returns null */
		    db_make_null (result);
		    if (!prm_get_bool_value (PRM_ID_RETURN_NULL_ON_FUNCTION_ERRORS))
		      {
			er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_ATTEMPT_TO_USE_ZERODATE, 0);
			goto error_zerodate;
		      }
		    break;
		  }

		switch (DB_VALUE_TYPE (other))
		  {
		  case DB_TYPE_INTEGER:
		    bi = db_get_int (other);
		    break;
		  case DB_TYPE_SMALLINT:
		    bi = db_get_short (other);
		    break;
		  case DB_TYPE_BIGINT:
		    bi = db_get_bigint (other);
		    break;
		  default:
		    return 0;
		  }

		if (bi < 0)
		  {
		    if (bi == DB_BIGINT_MIN)
		      {
			if (*utime == 0)
			  {
			    goto overflow;
			  }
			else
			  {
			    bi++;
			    (*utime)--;
			  }
		      }
		    if (OR_CHECK_UNS_SUB_UNDERFLOW (*utime, -bi, (*utime) + bi))
		      {
			goto overflow;
		      }
		    result_utime = (DB_UTIME) ((*utime) + bi);
		  }
		else
		  {
		    DB_BIGINT utime_sum;

		    /* The sum was formed with a plain + and then inspected with
		     * OR_CHECK_UNS_ADD_OVERFLOW, an unsigned wraparound test. bi is a DB_BIGINT,
		     * so the addition is signed, and forming it is itself the overflow: undefined
		     * behaviour the compiler may assume away, taking the test with it. The builtin
		     * decides before the sum exists. */
		    if (OR_ADD_OVERFLOW ((DB_BIGINT) * utime, bi, &utime_sum) || INT_MAX < utime_sum)
		      {
			goto overflow;
		      }
		    result_utime = (DB_UTIME) utime_sum;
		  }

		if (typ == DB_TYPE_TIMESTAMPLTZ)
		  {
		    db_make_timestampltz (result, result_utime);
		  }
		else
		  {
		    db_make_timestamp (result, result_utime);
		  }
	      }
	      break;

	    case DB_TYPE_TIMESTAMPTZ:
	      {
		DB_TIMESTAMPTZ *ts_tz_p, ts_tz_res, ts_tz_fixed;
		DB_UTIME utime, result_utime;
		DB_VALUE *other;
		DB_BIGINT bi;

		if (DB_VALUE_TYPE (arg1) == DB_TYPE_TIMESTAMPTZ)
		  {
		    ts_tz_p = db_get_timestamptz (arg1);
		    other = arg2;
		  }
		else
		  {
		    ts_tz_p = db_get_timestamptz (arg2);
		    other = arg1;
		  }

		utime = ts_tz_p->timestamp;

		if (utime == 0)
		  {
		    /* operation with zero date returns null */
		    db_make_null (result);
		    if (!prm_get_bool_value (PRM_ID_RETURN_NULL_ON_FUNCTION_ERRORS))
		      {
			er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_ATTEMPT_TO_USE_ZERODATE, 0);
			goto error_zerodate;
		      }
		    break;
		  }

		switch (DB_VALUE_TYPE (other))
		  {
		  case DB_TYPE_INTEGER:
		    bi = db_get_int (other);
		    break;
		  case DB_TYPE_SMALLINT:
		    bi = db_get_short (other);
		    break;
		  case DB_TYPE_BIGINT:
		    bi = db_get_bigint (other);
		    break;
		  default:
		    return 0;
		  }

		if (bi < 0)
		  {
		    if (bi == DB_BIGINT_MIN)
		      {
			if (utime == 0)
			  {
			    goto overflow;
			  }
			else
			  {
			    bi++;
			    utime--;
			  }
		      }
		    if (OR_CHECK_UNS_SUB_UNDERFLOW (utime, -bi, utime + bi))
		      {
			goto overflow;
		      }
		    result_utime = (DB_UTIME) (utime + bi);
		  }
		else
		  {
		    DB_BIGINT utime_sum;

		    /* The sum was formed with a plain + and then inspected with
		     * OR_CHECK_UNS_ADD_OVERFLOW, an unsigned wraparound test. bi is a DB_BIGINT,
		     * so the addition is signed, and forming it is itself the overflow: undefined
		     * behaviour the compiler may assume away, taking the test with it. The builtin
		     * decides before the sum exists. */
		    if (OR_ADD_OVERFLOW ((DB_BIGINT) utime, bi, &utime_sum) || INT_MAX < utime_sum)
		      {
			goto overflow;
		      }
		    result_utime = (DB_UTIME) utime_sum;
		  }

		ts_tz_res.timestamp = result_utime;
		ts_tz_res.tz_id = ts_tz_p->tz_id;

		if (tz_timestamptz_fix_zone (&ts_tz_res, &ts_tz_fixed) != NO_ERROR)
		  {
		    return 0;
		  }

		db_make_timestamptz (result, &ts_tz_fixed);
	      }
	      break;

	    case DB_TYPE_DATETIME:
	    case DB_TYPE_DATETIMELTZ:
	      {
		DB_DATETIME *datetime, result_datetime;
		DB_BIGINT bi1, bi2, result_bi, tmp_bi;
		DB_VALUE *other;

		if (DB_VALUE_TYPE (arg1) == DB_TYPE_DATETIME || DB_VALUE_TYPE (arg1) == DB_TYPE_DATETIMELTZ)
		  {
		    datetime = db_get_datetime (arg1);
		    other = arg2;
		  }
		else
		  {
		    datetime = db_get_datetime (arg2);
		    other = arg1;
		  }

		if (datetime->date == 0 && datetime->time == 0)
		  {
		    /* operation with zero date returns null */
		    db_make_null (result);
		    if (!prm_get_bool_value (PRM_ID_RETURN_NULL_ON_FUNCTION_ERRORS))
		      {
			er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_ATTEMPT_TO_USE_ZERODATE, 0);
			goto error_zerodate;
		      }
		    break;
		  }

		switch (DB_VALUE_TYPE (other))
		  {
		  case DB_TYPE_SMALLINT:
		    bi2 = (DB_BIGINT) db_get_short (other);
		    break;
		  case DB_TYPE_INTEGER:
		    bi2 = (DB_BIGINT) db_get_int (other);
		    break;
		  default:
		    bi2 = (DB_BIGINT) db_get_bigint (other);
		    break;
		  }

		bi1 = ((DB_BIGINT) datetime->date) * MILLISECONDS_OF_ONE_DAY + datetime->time;

		/* bi1 is a millisecond count and is never negative, so a negative bi2 cannot
		 * make the sum wrap. The code this replaced still ran a check on that branch,
		 * but with bi1 >= 0 > bi2 it reduced to "the sum came out negative", which the
		 * tmp_bi < DB_DATE_MIN test below rejects anyway. Only a positive bi2 can
		 * actually overflow, and that is what the builtin reports. */
		if (OR_ADD_OVERFLOW (bi1, bi2, &result_bi))
		  {
		    goto overflow;
		  }

		tmp_bi = (DB_BIGINT) (result_bi / MILLISECONDS_OF_ONE_DAY);
		if (OR_CHECK_INT_OVERFLOW (tmp_bi) || tmp_bi > DB_DATE_MAX || tmp_bi < DB_DATE_MIN)
		  {
		    goto overflow;
		  }
		result_datetime.date = (int) tmp_bi;
		result_datetime.time = (int) (result_bi % MILLISECONDS_OF_ONE_DAY);

		if (typ == DB_TYPE_DATETIME)
		  {
		    db_make_datetime (result, &result_datetime);
		  }
		else
		  {
		    db_make_datetimeltz (result, &result_datetime);
		  }
	      }
	      break;

	    case DB_TYPE_DATETIMETZ:
	      {
		DB_DATETIMETZ *dt_tz_p, dt_tz_res, dt_tz_fixed;
		DB_DATETIME datetime;
		DB_BIGINT bi1, bi2, result_bi, tmp_bi;
		DB_VALUE *other;

		if (DB_VALUE_TYPE (arg1) == DB_TYPE_DATETIMETZ)
		  {
		    dt_tz_p = db_get_datetimetz (arg1);
		    other = arg2;
		  }
		else
		  {
		    dt_tz_p = db_get_datetimetz (arg2);
		    other = arg1;
		  }

		datetime = dt_tz_p->datetime;

		if (datetime.date == 0 && datetime.time == 0)
		  {
		    /* operation with zero date returns null */
		    db_make_null (result);
		    if (!prm_get_bool_value (PRM_ID_RETURN_NULL_ON_FUNCTION_ERRORS))
		      {
			er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_ATTEMPT_TO_USE_ZERODATE, 0);
			goto error_zerodate;
		      }
		    break;
		  }

		switch (DB_VALUE_TYPE (other))
		  {
		  case DB_TYPE_SMALLINT:
		    bi2 = (DB_BIGINT) db_get_short (other);
		    break;
		  case DB_TYPE_INTEGER:
		    bi2 = (DB_BIGINT) db_get_int (other);
		    break;
		  default:
		    bi2 = (DB_BIGINT) db_get_bigint (other);
		    break;
		  }

		bi1 = ((DB_BIGINT) datetime.date) * MILLISECONDS_OF_ONE_DAY + datetime.time;

		/* bi1 is a millisecond count and is never negative, so a negative bi2 cannot
		 * make the sum wrap. The code this replaced still ran a check on that branch,
		 * but with bi1 >= 0 > bi2 it reduced to "the sum came out negative", which the
		 * tmp_bi < DB_DATE_MIN test below rejects anyway. Only a positive bi2 can
		 * actually overflow, and that is what the builtin reports. */
		if (OR_ADD_OVERFLOW (bi1, bi2, &result_bi))
		  {
		    goto overflow;
		  }

		tmp_bi = (DB_BIGINT) (result_bi / MILLISECONDS_OF_ONE_DAY);
		if (OR_CHECK_INT_OVERFLOW (tmp_bi) || tmp_bi > DB_DATE_MAX || tmp_bi < DB_DATE_MIN)
		  {
		    goto overflow;
		  }
		dt_tz_res.datetime.date = (int) tmp_bi;
		dt_tz_res.datetime.time = (int) (result_bi % MILLISECONDS_OF_ONE_DAY);
		dt_tz_res.tz_id = dt_tz_p->tz_id;

		if (tz_datetimetz_fix_zone (&dt_tz_res, &dt_tz_fixed) != NO_ERROR)
		  {
		    return 0;
		  }

		db_make_datetimetz (result, &dt_tz_fixed);
	      }
	      break;

	    case DB_TYPE_DATE:
	      {
		DB_DATE *date, result_date;
		DB_VALUE *other;
		DB_BIGINT bi;

		if (DB_VALUE_TYPE (arg1) == DB_TYPE_DATE)
		  {
		    date = db_get_date (arg1);
		    other = arg2;
		  }
		else
		  {
		    date = db_get_date (arg2);
		    other = arg1;
		  }

		if (*date == 0)
		  {
		    /* operation with zero date returns null */
		    db_make_null (result);
		    if (!prm_get_bool_value (PRM_ID_RETURN_NULL_ON_FUNCTION_ERRORS))
		      {
			er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_ATTEMPT_TO_USE_ZERODATE, 0);
			goto error_zerodate;
		      }
		    break;
		  }

		switch (DB_VALUE_TYPE (other))
		  {
		  case DB_TYPE_INTEGER:
		    bi = db_get_int (other);
		    break;
		  case DB_TYPE_SMALLINT:
		    bi = db_get_short (other);
		    break;
		  case DB_TYPE_BIGINT:
		    bi = db_get_bigint (other);
		    break;
		  default:
		    return 0;
		  }
		if (bi < 0)
		  {
		    if (bi == DB_BIGINT_MIN)
		      {
			if (*date == 0)
			  {
			    goto overflow;
			  }
			bi++;
			(*date)--;
		      }
		    if (OR_CHECK_UNS_SUB_UNDERFLOW (*date, -bi, (*date) + bi) || (*date) + bi < DB_DATE_MIN)
		      {
			goto overflow;
		      }
		    result_date = (DB_DATE) ((*date) + bi);
		  }
		else
		  {
		    DB_BIGINT date_sum;

		    /* The sum was formed with a plain + and then inspected with
		     * OR_CHECK_UNS_ADD_OVERFLOW, an unsigned wraparound test. bi is a DB_BIGINT,
		     * so the addition is signed, and forming it is itself the overflow: undefined
		     * behaviour the compiler may assume away, taking the test with it. The builtin
		     * decides before the sum exists. */
		    if (OR_ADD_OVERFLOW ((DB_BIGINT) * date, bi, &date_sum) || date_sum > DB_DATE_MAX)
		      {
			goto overflow;
		      }
		    result_date = (DB_DATE) date_sum;
		  }

		db_value_put_encoded_date (result, &result_date);
	      }
	      break;
	    default:
	      return 0;
	    }
	  break;

	case PT_MINUS:
	  switch (typ)
	    {
	    case DB_TYPE_SET:
	    case DB_TYPE_MULTISET:
	      if (!pt_difference_sets (parser, domain, arg1, arg2, result, o2))
		{
		  return 0;	/* set union failed */
		}
	      break;

	    case DB_TYPE_INTEGER:
	      {
		int i1, i2, itmp;

		i1 = db_get_int (arg1);
		i2 = db_get_int (arg2);
		if (OR_SUB_OVERFLOW (i1, i2, &itmp))
		  goto overflow;
		else
		  db_make_int (result, itmp);
		break;
	      }

	    case DB_TYPE_BIGINT:
	      {
		DB_BIGINT bi1, bi2, result_bi;

		bi1 = bi2 = 0;
		if (typ1 != typ2)
		  {
		    assert (false);

		    db_make_null (result);
		    break;
		  }

		if (typ1 == DB_TYPE_DATETIME || typ1 == DB_TYPE_DATETIMELTZ)
		  {
		    DB_DATETIME *dt1, *dt2;

		    dt1 = db_get_datetime (arg1);
		    dt2 = db_get_datetime (arg2);

		    bi1 = (((DB_BIGINT) dt1->date) * MILLISECONDS_OF_ONE_DAY + dt1->time);
		    bi2 = (((DB_BIGINT) dt2->date) * MILLISECONDS_OF_ONE_DAY + dt2->time);
		  }
		else if (typ1 == DB_TYPE_DATETIMETZ)
		  {
		    DB_DATETIMETZ *dt_tz1, *dt_tz2;

		    dt_tz1 = db_get_datetimetz (arg1);
		    dt_tz2 = db_get_datetimetz (arg2);

		    bi1 = (((DB_BIGINT) dt_tz1->datetime.date) * MILLISECONDS_OF_ONE_DAY + dt_tz1->datetime.time);
		    bi2 = (((DB_BIGINT) dt_tz2->datetime.date) * MILLISECONDS_OF_ONE_DAY + dt_tz2->datetime.time);
		  }
		else if (typ1 == DB_TYPE_DATE)
		  {
		    DB_DATE *d1, *d2;

		    d1 = db_get_date (arg1);
		    d2 = db_get_date (arg2);

		    bi1 = (DB_BIGINT) (*d1);
		    bi2 = (DB_BIGINT) (*d2);
		  }
		else if (typ1 == DB_TYPE_TIME)
		  {
		    DB_TIME *t1, *t2;

		    t1 = db_get_time (arg1);
		    t2 = db_get_time (arg2);

		    bi1 = (DB_BIGINT) (*t1);
		    bi2 = (DB_BIGINT) (*t2);
		  }
		else if (typ1 == DB_TYPE_TIMESTAMP || typ1 == DB_TYPE_TIMESTAMPLTZ)
		  {
		    DB_TIMESTAMP *ts1, *ts2;

		    ts1 = db_get_timestamp (arg1);
		    ts2 = db_get_timestamp (arg2);

		    bi1 = (DB_BIGINT) (*ts1);
		    bi2 = (DB_BIGINT) (*ts2);
		  }
		else if (typ1 == DB_TYPE_TIMESTAMPTZ)
		  {
		    DB_TIMESTAMPTZ *ts_tz1, *ts_tz2;

		    ts_tz1 = db_get_timestamptz (arg1);
		    ts_tz2 = db_get_timestamptz (arg2);

		    bi1 = (DB_BIGINT) (ts_tz1->timestamp);
		    bi2 = (DB_BIGINT) (ts_tz2->timestamp);
		  }
		else if (typ1 == DB_TYPE_BIGINT)
		  {
		    bi1 = db_get_bigint (arg1);
		    bi2 = db_get_bigint (arg2);
		  }
		else
		  {
		    assert (false);

		    db_make_null (result);
		    break;
		  }

		if ((TP_IS_DATE_TYPE (typ1) && bi1 == 0) || (TP_IS_DATE_TYPE (typ2) && bi2 == 0))
		  {
		    /* operation with zero date returns null */
		    db_make_null (result);
		    if (!prm_get_bool_value (PRM_ID_RETURN_NULL_ON_FUNCTION_ERRORS))
		      {
			er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_ATTEMPT_TO_USE_ZERODATE, 0);
			goto error_zerodate;
		      }
		    break;
		  }

		if (OR_SUB_OVERFLOW (bi1, bi2, &result_bi))
		  {
		    goto overflow;
		  }
		else
		  {
		    db_make_bigint (result, result_bi);
		  }
		break;
	      }

	    case DB_TYPE_SHORT:
	      {
		short s1, s2, stmp;

		s1 = db_get_short (arg1);
		s2 = db_get_short (arg2);
		if (OR_SUB_OVERFLOW (s1, s2, &stmp))
		  goto overflow;
		else
		  db_make_short (result, stmp);
		break;
	      }

	    case DB_TYPE_FLOAT:
	      {
		float ftmp;

		ftmp = db_get_float (arg1) - db_get_float (arg2);
		if (OR_CHECK_FLOAT_OVERFLOW (ftmp))
		  goto overflow;
		else
		  db_make_float (result, ftmp);
		break;
	      }

	    case DB_TYPE_DOUBLE:
	      {
		double dtmp;

		dtmp = db_get_double (arg1) - db_get_double (arg2);
		if (OR_CHECK_DOUBLE_OVERFLOW (dtmp))
		  {
		    goto overflow;
		  }
		else
		  {
		    db_make_double (result, dtmp);
		  }
		break;
	      }

	    case DB_TYPE_NUMERIC:
	      if (float_numeric_db_value_sub (arg1, arg2, result) != NO_ERROR)
		{
		  PT_ERRORc (parser, o1, er_msg ());
		  return 0;
		}

	      dom_status = tp_value_coerce (result, result, domain);
	      if (dom_status != DOMAIN_COMPATIBLE)
		{
		  (void) tp_domain_status_er_set (dom_status, ARG_FILE_LINE, result, domain);
		  return 0;
		}
	      break;

	    case DB_TYPE_MONETARY:
	      {
		double dtmp;

		dtmp = db_get_monetary (arg1)->amount - db_get_monetary (arg2)->amount;
		if (OR_CHECK_DOUBLE_OVERFLOW (dtmp))
		  {
		    goto overflow;
		  }
		else
		  {
		    db_make_monetary (result, DB_CURRENCY_DEFAULT, dtmp);
		  }
		break;
	      }

	    case DB_TYPE_TIME:
	      {
		DB_TIME time, result_time;
		int hour, minute, second;
		DB_BIGINT bi = 0, ubi = 0;

		switch (DB_VALUE_TYPE (arg2))
		  {
		  case DB_TYPE_SHORT:
		    bi = db_get_short (arg2);
		    break;
		  case DB_TYPE_INTEGER:
		    bi = db_get_int (arg2);
		    break;
		  case DB_TYPE_BIGINT:
		    bi = db_get_bigint (arg2);
		    break;
		  default:
		    assert (false);
		    break;
		  }
		ubi = (bi < 0) ? -bi : bi;

		assert (typ == DB_VALUE_TYPE (arg1));

		time = *db_get_time (arg1);

		if (time < (DB_TIME) (ubi % 86400))
		  {
		    time += 86400;
		  }
		result_time = time - (bi % 86400);

		db_time_decode (&result_time, &hour, &minute, &second);
		db_make_time (result, hour, minute, second);
	      }
	      break;

	    case DB_TYPE_TIMESTAMP:
	    case DB_TYPE_TIMESTAMPLTZ:
	    case DB_TYPE_TIMESTAMPTZ:
	      {
		DB_UTIME utime, result_utime;
		DB_TIMESTAMPTZ ts_tz, ts_tz_fixed;
		DB_BIGINT bi = 0;

		switch (DB_VALUE_TYPE (arg2))
		  {
		  case DB_TYPE_SHORT:
		    bi = db_get_short (arg2);
		    break;
		  case DB_TYPE_INTEGER:
		    bi = db_get_int (arg2);
		    break;
		  case DB_TYPE_BIGINT:
		    bi = db_get_bigint (arg2);
		    break;
		  default:
		    assert (false);
		    break;
		  }

		assert (typ == DB_VALUE_TYPE (arg1));
		if (typ == DB_TYPE_TIMESTAMPTZ)
		  {
		    ts_tz = *db_get_timestamptz (arg1);
		    utime = ts_tz.timestamp;
		  }
		else
		  {
		    utime = *db_get_timestamp (arg1);
		  }

		if (utime == 0)
		  {
		    /* operation with zero date returns null */
		    db_make_null (result);
		    if (!prm_get_bool_value (PRM_ID_RETURN_NULL_ON_FUNCTION_ERRORS))
		      {
			er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_ATTEMPT_TO_USE_ZERODATE, 0);
			goto error_zerodate;
		      }
		    break;
		  }

		if (bi < 0)
		  {
		    /* we're adding */
		    DB_BIGINT utime_sum;

		    /* The sum was formed with a plain + and then inspected with
		     * OR_CHECK_UNS_ADD_OVERFLOW, an unsigned wraparound test. bi is a DB_BIGINT,
		     * so the addition is signed, and forming it is itself the overflow: undefined
		     * behaviour the compiler may assume away, taking the test with it. The builtin
		     * decides before the sum exists. */
		    /* bi may be DB_BIGINT_MIN here, which made the -bi in the old test undefined
		     * on its own. OR_SUB_OVERFLOW needs neither the negation nor the sum. */
		    if (OR_SUB_OVERFLOW ((DB_BIGINT) utime, bi, &utime_sum) || INT_MAX < utime_sum)
		      {
			goto overflow;
		      }
		    result_utime = (DB_UTIME) utime_sum;
		  }
		else
		  {
		    result_utime = (DB_UTIME) (utime - bi);
		    if (OR_CHECK_UNS_SUB_UNDERFLOW (utime, bi, result_utime))
		      {
			PT_ERRORm (parser, o2, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_TIME_UNDERFLOW);
			return 0;
		      }
		  }
		if (typ == DB_TYPE_TIMESTAMPTZ)
		  {
		    ts_tz.timestamp = result_utime;
		    if (tz_timestamptz_fix_zone (&ts_tz, &ts_tz_fixed) != NO_ERROR)
		      {
			return 0;
		      }
		    db_make_timestamptz (result, &ts_tz_fixed);
		  }
		else if (typ == DB_TYPE_TIMESTAMPLTZ)
		  {
		    db_make_timestampltz (result, result_utime);
		  }
		else
		  {
		    db_make_timestamp (result, result_utime);
		  }
	      }
	      break;

	    case DB_TYPE_DATETIME:
	    case DB_TYPE_DATETIMELTZ:
	    case DB_TYPE_DATETIMETZ:
	      {
		DB_DATETIME datetime, result_datetime;
		DB_DATETIMETZ dt_tz, dt_tz_fixed;
		DB_BIGINT bi = 0;

		switch (DB_VALUE_TYPE (arg2))
		  {
		  case DB_TYPE_SHORT:
		    bi = db_get_short (arg2);
		    break;
		  case DB_TYPE_INTEGER:
		    bi = db_get_int (arg2);
		    break;
		  case DB_TYPE_BIGINT:
		    bi = db_get_bigint (arg2);
		    break;
		  default:
		    assert (false);
		    break;
		  }

		if (typ == DB_TYPE_DATETIMETZ)
		  {
		    dt_tz = *db_get_datetimetz (arg1);
		    datetime = dt_tz.datetime;
		  }
		else
		  {
		    datetime = *db_get_datetime (arg1);
		  }

		if (datetime.date == 0 && datetime.time == 0)
		  {
		    /* operation with zero date returns null */
		    db_make_null (result);
		    if (!prm_get_bool_value (PRM_ID_RETURN_NULL_ON_FUNCTION_ERRORS))
		      {
			er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_ATTEMPT_TO_USE_ZERODATE, 0);
			goto error_zerodate;
		      }
		    break;
		  }

		error = db_subtract_int_from_datetime (&datetime, bi, &result_datetime);
		if (error != NO_ERROR)
		  {
		    PT_ERRORm (parser, o2, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_DATE_UNDERFLOW);
		    return 0;
		  }

		if (typ == DB_TYPE_DATETIMETZ)
		  {
		    dt_tz.datetime = result_datetime;
		    if (tz_datetimetz_fix_zone (&dt_tz, &dt_tz_fixed) != NO_ERROR)
		      {
			return 0;
		      }
		    db_make_datetimetz (result, &dt_tz_fixed);
		  }
		else if (typ == DB_TYPE_DATETIMELTZ)
		  {
		    db_make_datetimeltz (result, &result_datetime);
		  }
		else
		  {
		    db_make_datetime (result, &result_datetime);
		  }
	      }
	      break;

	    case DB_TYPE_DATE:
	      {
		DB_DATE *date, result_date;
		int month, day, year;
		DB_BIGINT bi = 0;

		switch (DB_VALUE_TYPE (arg2))
		  {
		  case DB_TYPE_SHORT:
		    bi = db_get_short (arg2);
		    break;
		  case DB_TYPE_INTEGER:
		    bi = db_get_int (arg2);
		    break;
		  case DB_TYPE_BIGINT:
		    bi = db_get_bigint (arg2);
		    break;
		  default:
		    assert (false);
		    break;
		  }
		date = db_get_date (arg1);

		if (*date == 0)
		  {
		    /* operation with zero date returns null */
		    db_make_null (result);
		    if (!prm_get_bool_value (PRM_ID_RETURN_NULL_ON_FUNCTION_ERRORS))
		      {
			er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_ATTEMPT_TO_USE_ZERODATE, 0);
			goto error_zerodate;
		      }
		    break;
		  }

		if (bi < 0)
		  {
		    /* we're adding */
		    DB_BIGINT date_sum;

		    /* The sum was formed with a plain + and then inspected with
		     * OR_CHECK_UNS_ADD_OVERFLOW, an unsigned wraparound test. bi is a DB_BIGINT,
		     * so the addition is signed, and forming it is itself the overflow: undefined
		     * behaviour the compiler may assume away, taking the test with it. The builtin
		     * decides before the sum exists. */
		    /* bi may be DB_BIGINT_MIN here, which made the -bi in the old test undefined
		     * on its own. OR_SUB_OVERFLOW needs neither the negation nor the sum. */
		    if (OR_SUB_OVERFLOW ((DB_BIGINT) * date, bi, &date_sum) || date_sum > DB_DATE_MAX)
		      {
			goto overflow;
		      }
		    result_date = (DB_DATE) date_sum;
		  }
		else
		  {
		    result_date = *date - (DB_DATE) bi;
		    if (OR_CHECK_UNS_SUB_UNDERFLOW (*date, bi, result_date) || result_date < DB_DATE_MIN)
		      {
			PT_ERRORm (parser, o2, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_DATE_UNDERFLOW);
			return 0;
		      }
		  }
		db_date_decode (&result_date, &month, &day, &year);
		db_make_date (result, month, day, year);
	      }
	      break;

	    default:
	      return 0;
	    }
	  break;

	case PT_TIMES:
	  switch (typ)
	    {
	    case DB_TYPE_SET:
	    case DB_TYPE_MULTISET:
	    case DB_TYPE_SEQUENCE:
	      if (!pt_product_sets (parser, domain, arg1, arg2, result, o2))
		{
		  return 0;	/* set union failed */
		}
	      break;

	    case DB_TYPE_INTEGER:
	      {
		int i1 = db_get_int (arg1);
		int i2 = db_get_int (arg2);
		int itmp;

		if (OR_MULT_OVERFLOW (i1, i2, &itmp))
		  {
		    goto overflow;
		  }
		else
		  {
		    db_make_int (result, itmp);
		  }
		break;
	      }

	    case DB_TYPE_BIGINT:
	      {
		DB_BIGINT bi1 = db_get_bigint (arg1);
		DB_BIGINT bi2 = db_get_bigint (arg2);
		DB_BIGINT bitmp;

		if (OR_MULT_OVERFLOW (bi1, bi2, &bitmp))
		  {
		    goto overflow;
		  }
		else
		  {
		    db_make_bigint (result, bitmp);
		  }
		break;
	      }

	    case DB_TYPE_SHORT:
	      {
		short s1 = db_get_short (arg1);
		short s2 = db_get_short (arg2);
		short stmp;

		if (OR_MULT_OVERFLOW (s1, s2, &stmp))
		  {
		    goto overflow;
		  }
		else
		  {
		    db_make_short (result, stmp);
		  }
		break;
	      }

	    case DB_TYPE_FLOAT:
	      {
		float ftmp;

		ftmp = db_get_float (arg1) * db_get_float (arg2);
		if (OR_CHECK_FLOAT_OVERFLOW (ftmp))
		  {
		    goto overflow;
		  }
		else
		  {
		    db_make_float (result, ftmp);
		  }
		break;
	      }

	    case DB_TYPE_DOUBLE:
	      {
		double dtmp;

		dtmp = db_get_double (arg1) * db_get_double (arg2);
		if (OR_CHECK_DOUBLE_OVERFLOW (dtmp))
		  {
		    goto overflow;
		  }
		else
		  {
		    db_make_double (result, dtmp);
		  }
		break;
	      }

	    case DB_TYPE_NUMERIC:
	      error = float_numeric_db_value_mul (arg1, arg2, result);
	      if (error == ER_IT_DATA_OVERFLOW)
		{
		  goto overflow;
		}
	      else if (error != NO_ERROR)
		{
		  PT_ERRORc (parser, o1, er_msg ());
		  return 0;
		}

	      dom_status = tp_value_coerce (result, result, domain);
	      if (dom_status != DOMAIN_COMPATIBLE)
		{
		  (void) tp_domain_status_er_set (dom_status, ARG_FILE_LINE, result, domain);
		  return 0;
		}
	      break;

	    case DB_TYPE_MONETARY:
	      {
		double dtmp;

		dtmp = db_get_monetary (arg1)->amount * db_get_monetary (arg2)->amount;
		if (OR_CHECK_DOUBLE_OVERFLOW (dtmp))
		  {
		    goto overflow;
		  }
		else
		  {
		    db_make_monetary (result, DB_CURRENCY_DEFAULT, dtmp);
		  }
		break;
	      }
	      break;

	    default:
	      return 0;
	    }
	  break;

	case PT_DIVIDE:
	  switch (typ)
	    {
	    case DB_TYPE_SHORT:
	      if (db_get_short (arg2) != 0)
		{
		  if (OR_CHECK_SHORT_DIV_OVERFLOW (db_get_short (arg1), db_get_short (arg2)))
		    {
		      goto overflow;
		    }
		  db_make_short (result, db_get_short (arg1) / db_get_short (arg2));
		  return 1;
		}
	      break;

	    case DB_TYPE_INTEGER:
	      if (db_get_int (arg2) != 0)
		{
		  if (OR_CHECK_INT_DIV_OVERFLOW (db_get_int (arg1), db_get_int (arg2)))
		    {
		      goto overflow;
		    }
		  db_make_int (result, (db_get_int (arg1) / db_get_int (arg2)));
		  return 1;
		}
	      break;
	    case DB_TYPE_BIGINT:
	      if (db_get_bigint (arg2) != 0)
		{
		  if (OR_CHECK_BIGINT_DIV_OVERFLOW (db_get_bigint (arg1), db_get_bigint (arg2)))
		    {
		      goto overflow;
		    }
		  db_make_bigint (result, (db_get_bigint (arg1) / db_get_bigint (arg2)));
		  return 1;
		}
	      break;
	    case DB_TYPE_FLOAT:
	      if (fabs (db_get_float (arg2)) > FLT_EPSILON)
		{
		  float ftmp;

		  ftmp = db_get_float (arg1) / db_get_float (arg2);
		  if (OR_CHECK_FLOAT_OVERFLOW (ftmp))
		    {
		      goto overflow;
		    }
		  else
		    {
		      db_make_float (result, ftmp);
		      return 1;
		    }
		}
	      break;

	    case DB_TYPE_DOUBLE:
	      if (fabs (db_get_double (arg2)) > DBL_EPSILON)
		{
		  double dtmp;

		  dtmp = db_get_double (arg1) / db_get_double (arg2);
		  if (OR_CHECK_DOUBLE_OVERFLOW (dtmp))
		    {
		      goto overflow;
		    }
		  else
		    {
		      db_make_double (result, dtmp);
		      return 1;	/* success */
		    }
		}
	      break;

	    case DB_TYPE_NUMERIC:
	      if (!numeric_db_value_is_zero (arg2))
		{
		  error = float_numeric_db_value_div (arg1, arg2, result);
		  if (error == ER_IT_DATA_OVERFLOW)
		    {
		      goto overflow;
		    }
		  else if (error != NO_ERROR)
		    {
		      PT_ERRORc (parser, o1, er_msg ());
		      return 0;
		    }

		  dom_status = tp_value_coerce (result, result, domain);
		  if (dom_status != DOMAIN_COMPATIBLE)
		    {
		      (void) tp_domain_status_er_set (dom_status, ARG_FILE_LINE, result, domain);
		      return 0;
		    }

		  return 1;
		}
	      break;

	    case DB_TYPE_MONETARY:
	      if (fabs (db_get_monetary (arg2)->amount) > DBL_EPSILON)
		{
		  double dtmp;

		  dtmp = db_get_monetary (arg1)->amount / db_get_monetary (arg2)->amount;
		  if (OR_CHECK_DOUBLE_OVERFLOW (dtmp))
		    {
		      goto overflow;
		    }
		  else
		    {
		      db_make_monetary (result, DB_CURRENCY_DEFAULT, dtmp);
		      return 1;	/* success */
		    }
		}
	      break;

	    default:
	      return 0;
	    }

	  PT_ERRORm (parser, o2, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_ZERO_DIVIDE);
	  return 0;

	default:
	  return 0;
	}
      break;

    case PT_STRCAT:
      if (typ1 == DB_TYPE_NULL || typ2 == DB_TYPE_NULL)
	{
	  bool check_empty_string;

	  check_empty_string = ((prm_get_bool_value (PRM_ID_ORACLE_STYLE_EMPTY_STRING)) ? true : false);

	  if (!check_empty_string || !PT_IS_STRING_TYPE (rTyp))
	    {
	      db_make_null (result);	/* NULL arith_op any = NULL */
	      break;
	    }
	}

      /* screen out cases we don't evaluate */
      if (!PT_IS_STRING_TYPE (rTyp))
	{
	  return 0;
	}

      switch (typ)
	{
	case DB_TYPE_CHAR:
	case DB_TYPE_VARCHAR:
	case DB_TYPE_BIT:
	case DB_TYPE_VARBIT:
	  if (db_string_concatenate (arg1, arg2, result, &truncation) < 0 || truncation != DATA_STATUS_OK)
	    {
	      PT_ERRORc (parser, o1, er_msg ());
	      return 0;
	    }
	  break;

	default:
	  return 0;
	}
      break;

    case PT_MODULUS:
      error = db_mod_dbval (result, arg1, arg2);
      if (error != NO_ERROR)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      break;

    case PT_PI:
      db_make_double (result, 3.14159265358979323846264338);
      break;

    case PT_RAND:
      /* rand() and drand() should always generate the same value during a statement. To support it, we add lrand and
       * drand member to PARSER_CONTEXT. */
      if (DB_IS_NULL (arg1))
	{
	  db_make_int (result, parser->lrand);
	}
      else
	{
	  pt_evaluate_seeded_rand (parser, expr, db_get_int (arg1), false, result);
	}
      break;

    case PT_DRAND:
      if (DB_IS_NULL (arg1))
	{
	  db_make_double (result, parser->drand);
	}
      else
	{
	  pt_evaluate_seeded_rand (parser, expr, db_get_int (arg1), true, result);
	}
      break;

    case PT_RANDOM:
      /* Generate seed internally if there is no seed given as argument. rand() on select list gets a random value by
       * fetch_peek_arith(). But, if rand() is specified on VALUES clause of insert statement, it gets a random value
       * by the following codes. In this case, DB_VALUE(arg1) of NULL type is passed. */
      if (DB_IS_NULL (arg1))
	{
	  struct timeval t;
	  gettimeofday (&t, NULL);
	  srand48 ((long) (t.tv_usec + lrand48 ()));
	  db_make_int (result, lrand48 ());
	}
      else
	{
	  pt_evaluate_seeded_rand (parser, expr, db_get_int (arg1), false, result);
	}
      break;

    case PT_DRANDOM:
      if (DB_IS_NULL (arg1))
	{
	  struct timeval t;
	  gettimeofday (&t, NULL);
	  srand48 ((long) (t.tv_usec + lrand48 ()));
	  db_make_double (result, drand48 ());
	}
      else
	{
	  pt_evaluate_seeded_rand (parser, expr, db_get_int (arg1), true, result);
	}
      break;

    case PT_FLOOR:
      error = db_floor_dbval (result, arg1);
      if (error != NO_ERROR)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      break;

    case PT_CEIL:
      error = db_ceil_dbval (result, arg1);
      if (error != NO_ERROR)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      break;

    case PT_SIGN:
      error = db_sign_dbval (result, arg1);
      if (error != NO_ERROR)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      break;

    case PT_ABS:
      error = db_abs_dbval (result, arg1);
      if (error != NO_ERROR)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      break;
    case PT_POWER:
      error = db_power_dbval (result, arg1, arg2);
      if (error != NO_ERROR)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      break;

    case PT_ROUND:
      error = db_round_dbval (result, arg1, arg2);
      if (error != NO_ERROR)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      break;

    case PT_LOG:
      error = db_log_dbval (result, arg1, arg2);
      if (error != NO_ERROR)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      break;

    case PT_EXP:
      error = db_exp_dbval (result, arg1);
      if (error != NO_ERROR)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      break;

    case PT_SQRT:
      error = db_sqrt_dbval (result, arg1);
      if (error != NO_ERROR)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      break;

    case PT_SIN:
      error = db_sin_dbval (result, arg1);
      if (error != NO_ERROR)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      break;

    case PT_COS:
      error = db_cos_dbval (result, arg1);
      if (error != NO_ERROR)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      break;

    case PT_TAN:
      error = db_tan_dbval (result, arg1);
      if (error != NO_ERROR)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      break;

    case PT_COT:
      error = db_cot_dbval (result, arg1);
      if (error != NO_ERROR)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      break;

    case PT_ACOS:
      error = db_acos_dbval (result, arg1);
      if (error != NO_ERROR)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      break;

    case PT_ASIN:
      error = db_asin_dbval (result, arg1);
      if (error != NO_ERROR)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      break;

    case PT_ATAN:
      error = db_atan_dbval (result, arg1);
      if (error != NO_ERROR)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      break;

    case PT_ATAN2:
      error = db_atan2_dbval (result, arg1, arg2);
      if (error != NO_ERROR)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      break;

    case PT_DEGREES:
      error = db_degrees_dbval (result, arg1);
      if (error != NO_ERROR)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      break;

    case PT_DATEF:
      error = db_date_dbval (result, arg1, NULL);
      if (error != NO_ERROR)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      break;

    case PT_TIMEF:
      error = db_time_dbval (result, arg1, NULL);
      if (error != NO_ERROR)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      break;

    case PT_RADIANS:
      error = db_radians_dbval (result, arg1);
      if (error != NO_ERROR)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      break;

    case PT_LN:
      error = db_log_generic_dbval (result, arg1, -1 /* e convention */ );
      if (error != NO_ERROR)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      break;

    case PT_LOG2:
      error = db_log_generic_dbval (result, arg1, 2);
      if (error != NO_ERROR)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      break;

    case PT_LOG10:
      error = db_log_generic_dbval (result, arg1, 10);
      if (error != NO_ERROR)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      break;

    case PT_TRUNC:
      error = db_trunc_dbval (result, arg1, arg2);
      if (error != NO_ERROR)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      break;

    case PT_CHR:
      error = db_string_chr (result, arg1, arg2);
      if (error != NO_ERROR)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      break;

    case PT_INSTR:
      error = db_string_instr (arg1, arg2, arg3, result);
      if (error < 0)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      else
	{
	  return 1;
	}

    case PT_LEAST:
    case PT_GREATEST:
      {
	TP_DOMAIN *target_domain = domain;
	bool implicit_coercion = true;

	if (typ == DB_TYPE_VARIABLE)
	  {
	    /* LEAST and GREATEST are late-bind operators: with a session or host variable argument, type checking
	     * leaves the result type to the values. As the server does (fetch_op_least (), fetch_op_greatest ()),
	     * compare the values as they are, then cast the one picked to the common domain of the two values
	     * (domain_resolve_common_value ()), a number to a string included. */
	    TP_DOMAIN *arg1_domain, *arg2_domain;
	    TP_DOMAIN tmp_arg1_domain, tmp_arg2_domain;

	    arg1_domain = tp_domain_resolve_value (arg1, &tmp_arg1_domain);
	    arg2_domain = tp_domain_resolve_value (arg2, &tmp_arg2_domain);
	    if (arg1_domain == NULL || arg2_domain == NULL)
	      {
		PT_ERRORc (parser, (arg1_domain == NULL) ? o1 : o2, er_msg ());
		return 0;
	      }

	    target_domain = tp_infer_common_domain (arg1_domain, arg2_domain);
	    if (target_domain == NULL)
	      {
		PT_ERRORc (parser, o1, er_msg ());
		return 0;
	      }
	    rTyp = pt_db_to_type_enum (TP_DOMAIN_TYPE (target_domain));
	    implicit_coercion = false;
	  }

	error = db_least_or_greatest (arg1, arg2, result, op == PT_LEAST);
	if (error != NO_ERROR)
	  {
	    ASSERT_ERROR ();
	    PT_ERRORc (parser, o1, er_msg ());
	    return 0;
	  }

	if (tp_value_cast (result, result, target_domain, implicit_coercion) != DOMAIN_COMPATIBLE)
	  {
	    pt_cast_error (parser, o2, rTyp);
	    return 0;
	  }
      }
      return 1;

    case PT_POSITION:
      error = db_string_position (arg1, arg2, result);
      if (error < 0)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      else
	{
	  return 1;
	}

    case PT_FINDINSET:
      error = db_find_string_in_in_set (arg1, arg2, result);
      if (error < 0)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      else
	{
	  return 1;
	}

    case PT_SUBSTRING:
      if (DB_IS_NULL (arg1) || DB_IS_NULL (arg2) || (o3 && DB_IS_NULL (arg3)))
	{
	  db_make_null (result);
	  return 1;
	}

      if (prm_get_integer_value (PRM_ID_COMPAT_MODE) == COMPAT_MYSQL)
	{
	  DB_VALUE tmp_len, tmp_arg2, tmp_arg3;
	  int pos, len;

	  pos = db_get_int (arg2);
	  if (pos < 0)
	    {
	      if (QSTR_IS_BIT (typ1))
		{
		  if (db_string_bit_length (arg1, &tmp_len) != NO_ERROR)
		    {
		      PT_ERRORc (parser, o1, er_msg ());
		      return 0;
		    }
		}
	      else
		{
		  if (db_string_char_length (arg1, &tmp_len) != NO_ERROR)
		    {
		      PT_ERRORc (parser, o1, er_msg ());
		      return 0;
		    }
		}
	      if (DB_IS_NULL (&tmp_len))
		{
		  PT_ERRORc (parser, o1, er_msg ());
		  return 0;
		}
	      pos = pos + db_get_int (&tmp_len) + 1;
	    }

	  if (pos < 1)
	    {
	      db_make_int (&tmp_arg2, 1);
	    }
	  else
	    {
	      db_make_int (&tmp_arg2, pos);
	    }

	  if (o3)
	    {
	      len = db_get_int (arg3);
	      if (len < 1)
		{
		  db_make_int (&tmp_arg3, 0);
		}
	      else
		{
		  db_make_int (&tmp_arg3, len);
		}
	    }
	  else
	    {
	      db_make_null (&tmp_arg3);
	    }

	  error = db_string_substring (pt_misc_to_qp_misc_operand (qualifier), arg1, &tmp_arg2, &tmp_arg3, result);
	  if (error < 0)
	    {
	      PT_ERRORc (parser, o1, er_msg ());
	      return 0;
	    }
	  else
	    {
	      return 1;
	    }
	}
      else
	{
	  error = db_string_substring (pt_misc_to_qp_misc_operand (qualifier), arg1, arg2, arg3, result);
	  if (error < 0)
	    {
	      PT_ERRORc (parser, o1, er_msg ());
	      return 0;
	    }
	  else
	    {
	      return 1;
	    }
	}

    case PT_OCTET_LENGTH:
      /* a late-bind operator: with a session or host variable argument, the argument node is PT_TYPE_MAYBE, so take
       * the type of the argument value; the server measures a value that is not a string as VARCHAR */
      arg1_type = o1->type_enum;
      if (arg1_type == PT_TYPE_MAYBE)
	{
	  arg1_type = (typ1 == DB_TYPE_NULL) ? PT_TYPE_NULL : pt_db_to_type_enum (typ1);
	  if (arg1_type != PT_TYPE_NULL && !PT_IS_STRING_TYPE (arg1_type))
	    {
	      return pt_evaluate_length_as_varchar (parser, op, arg1, o1, result);
	    }
	}
      if (arg1_type == PT_TYPE_NA || arg1_type == PT_TYPE_NULL)
	{
	  db_make_null (result);
	  return 1;
	}

      if (!PT_IS_STRING_TYPE (arg1_type))
	{
	  if (arg1_type == PT_TYPE_BFILE)
	    {
	      DB_VALUE tval;

	      db_make_null (&tval);
	      dom_status = tp_value_cast (arg1, &tval, &tp_VarBit_domain, false);
	      if (dom_status != DOMAIN_COMPATIBLE)
		{
		  PT_ERRORmf2 (parser, o1, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_CANT_COERCE_TO,
			       pt_short_print (parser, o1), pt_show_type_enum (rTyp));
		  db_value_clear (&tval);
		  return 0;
		}
	      db_make_int (result, db_get_string_size (&tval));
	      db_value_clear (&tval);
	      return 1;
	    }

	  return 0;
	}

      db_make_int (result, db_get_string_size (arg1));
      return 1;

    case PT_BIT_LENGTH:
      arg1_type = o1->type_enum;
      if (arg1_type == PT_TYPE_MAYBE)
	{
	  arg1_type = (typ1 == DB_TYPE_NULL) ? PT_TYPE_NULL : pt_db_to_type_enum (typ1);
	  if (arg1_type != PT_TYPE_NULL && !PT_IS_STRING_TYPE (arg1_type))
	    {
	      return pt_evaluate_length_as_varchar (parser, op, arg1, o1, result);
	    }
	}
      if (arg1_type == PT_TYPE_NA || arg1_type == PT_TYPE_NULL)
	{
	  db_make_null (result);
	  return 1;
	}

      if (!PT_IS_STRING_TYPE (arg1_type))
	{
	  if (arg1_type == PT_TYPE_BFILE)
	    {
	      DB_VALUE tval;
	      int len = 0;

	      db_make_null (&tval);
	      dom_status = tp_value_cast (arg1, &tval, &tp_VarBit_domain, false);
	      if (dom_status != DOMAIN_COMPATIBLE)
		{
		  PT_ERRORmf2 (parser, o1, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_CANT_COERCE_TO,
			       pt_short_print (parser, o1), pt_show_type_enum (rTyp));
		  db_value_clear (&tval);
		  return 0;
		}

	      db_get_bit (&tval, &len);
	      db_make_int (result, len);
	      db_value_clear (&tval);
	      return 1;
	    }

	  return 0;
	}

      if (PT_IS_CHAR_STRING_TYPE (arg1_type))
	{
	  db_make_int (result, 8 * db_get_string_size (arg1));
	}
      else
	{
	  int len = 0;

	  /* must be a bit gadget */
	  (void) db_get_bit (arg1, &len);
	  db_make_int (result, len);
	}
      return 1;

    case PT_CHAR_LENGTH:
      if (o1->type_enum == PT_TYPE_NA || o1->type_enum == PT_TYPE_NULL)
	{
	  db_make_null (result);
	  return 1;
	}
      else if (!PT_IS_CHAR_STRING_TYPE (o1->type_enum))
	{
	  return 0;
	}
      db_make_int (result, db_get_string_length (arg1));
      return 1;

    case PT_LOWER:
      error = db_string_lower (arg1, result);
      if (error < 0)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      else
	{
	  return 1;
	}

    case PT_UPPER:
      error = db_string_upper (arg1, result);
      if (error < 0)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      else
	{
	  return 1;
	}

    case PT_HEX:
      error = db_hex (arg1, result, DB_TYPE_NULL, NULL);
      if (error < 0)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      else
	{
	  return 1;
	}

    case PT_ASCII:
      error = db_ascii (arg1, result, DB_TYPE_NULL, NULL);
      if (error < 0)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      else
	{
	  return 1;
	}

    case PT_CONV:
      error = db_conv (arg1, arg2, arg3, result);
      if (error < 0)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      else
	{
	  return 1;
	}

    case PT_BIN:
      error = db_bigint_to_binary_string (arg1, result);
      if (error != NO_ERROR)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      else
	{
	  return 1;
	}

    case PT_TRIM:
      error = db_string_trim (pt_misc_to_qp_misc_operand (qualifier), arg2, arg1, result);
      if (error < 0)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      else
	{
	  return 1;
	}

    case PT_LIKE_LOWER_BOUND:
    case PT_LIKE_UPPER_BOUND:
      error = db_like_bound (arg1, arg2, result, (op == PT_LIKE_LOWER_BOUND));
      if (error < 0)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      else
	{
	  return 1;
	}

    case PT_LTRIM:
      error = db_string_trim (LEADING, arg2, arg1, result);
      if (error < 0)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      else
	{
	  return 1;
	}

    case PT_RTRIM:
      error = db_string_trim (TRAILING, arg2, arg1, result);
      if (error < 0)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      else
	{
	  return 1;
	}

    case PT_FROM_UNIXTIME:
      error = db_from_unixtime (arg1, arg2, arg3, result, domain);
      if (error < 0)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      else
	{
	  return 1;
	}

    case PT_SUBSTRING_INDEX:
      error = db_string_substring_index (arg1, arg2, arg3, result);
      if (error < 0)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      break;

    case PT_MD5:
      error = db_string_md5 (arg1, result);
      if (error < 0)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      else
	{
	  return 1;
	}

    case PT_UUID_FORMAT:
      error = db_uuid_format (arg1, result);
      if (error < 0)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      else
	{
	  return 1;
	}

    case PT_SHA_ONE:
      error = db_string_sha_one (arg1, result);
      if (error < 0)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      else
	{
	  return 1;
	}

    case PT_AES_ENCRYPT:
      error = db_string_aes_encrypt (arg1, arg2, result);
      if (error < 0)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      else
	{
	  return 1;
	}

    case PT_AES_DECRYPT:
      error = db_string_aes_decrypt (arg1, arg2, result);
      if (error < 0)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      else
	{
	  return 1;
	}

    case PT_SHA_TWO:
      error = db_string_sha_two (arg1, arg2, result);
      if (error < 0)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      else
	{
	  return 1;
	}

    case PT_TO_BASE64:
      error = db_string_to_base64 (arg1, result);
      if (error < 0)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      else
	{
	  return 1;
	}

    case PT_FROM_BASE64:
      error = db_string_from_base64 (arg1, result);
      if (error < 0)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      else
	{
	  return 1;
	}

    case PT_LPAD:
      error = db_string_pad (LEADING, arg1, arg2, arg3, result);
      if (error < 0)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      else
	{
	  return 1;
	}

    case PT_RPAD:
      error = db_string_pad (TRAILING, arg1, arg2, arg3, result);
      if (error < 0)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      else
	{
	  return 1;
	}

    case PT_REPLACE:
      error = db_string_replace (arg1, arg2, arg3, result);
      if (error < 0)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      else
	{
	  return 1;
	}

    case PT_TRANSLATE:
      error = db_string_translate (arg1, arg2, arg3, result);
      if (error < 0)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      else
	{
	  return 1;
	}

    case PT_ADD_MONTHS:
      error = db_add_months (arg1, arg2, result);
      if (error < 0)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      else
	{
	  return 1;
	}

    case PT_LAST_DAY:
      error = db_last_day (arg1, result);
      if (error < 0)
	{
	  PT_ERRORc (parser, expr, er_msg ());
	  return 0;
	}
      else
	{
	  return 1;
	}

    case PT_UNIX_TIMESTAMP:
      error = db_unix_timestamp (arg1, result);
      if (error < 0)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      else
	{
	  return 1;
	}

    case PT_STR_TO_DATE:
      error = db_str_to_date (arg1, arg2, arg3, result, NULL);
      if (error < 0)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      else
	{
	  return 1;
	}

    case PT_TIME_FORMAT:
      error = db_time_format (arg1, arg2, arg3, result, domain);
      if (error < 0)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      else
	{
	  return 1;
	}

    case PT_TIMESTAMP:
      if (typ1 == DB_TYPE_NULL)
	{
	  db_make_null (result);
	  return 1;
	}

      error = db_timestamp (arg1, arg2, result);
      if (error < 0)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      else
	{
	  return 1;
	}

    case PT_YEARF:
    case PT_MONTHF:
    case PT_DAYF:
      error = db_get_date_item (arg1, op, result);
      if (error < 0)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      else
	{
	  return 1;
	}

    case PT_DAYOFMONTH:
      /* day of month is handled like PT_DAYF */
      error = db_get_date_item (arg1, PT_DAYF, result);
      if (error < 0)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      else
	{
	  return 1;
	}

    case PT_HOURF:
    case PT_MINUTEF:
    case PT_SECONDF:
      error = db_get_time_item (arg1, op, result);
      if (error < 0)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      else
	{
	  return 1;
	}

    case PT_QUARTERF:
      {
	error = db_get_date_quarter (arg1, result);
	if (error < 0)
	  {
	    PT_ERRORc (parser, o1, er_msg ());
	    return 0;
	  }
	else
	  {
	    return 1;
	  }
      }

    case PT_WEEKDAY:
    case PT_DAYOFWEEK:
      {
	error = db_get_date_weekday (arg1, op, result);
	if (error < 0)
	  {
	    PT_ERRORc (parser, o1, er_msg ());
	    return 0;
	  }
	else
	  {
	    return 1;
	  }
      }

    case PT_DAYOFYEAR:
      {
	error = db_get_date_dayofyear (arg1, result);
	if (error < 0)
	  {
	    PT_ERRORc (parser, o1, er_msg ());
	    return 0;
	  }
	else
	  {
	    return 1;
	  }
      }

    case PT_TODAYS:
      {
	error = db_get_date_totaldays (arg1, result);
	if (error < 0)
	  {
	    PT_ERRORc (parser, o1, er_msg ());
	    return 0;
	  }
	else
	  {
	    return 1;
	  }
      }

    case PT_FROMDAYS:
      {
	error = db_get_date_from_days (arg1, result);
	if (error < 0)
	  {
	    PT_ERRORc (parser, o1, er_msg ());
	    return 0;
	  }
	else
	  {
	    return 1;
	  }
      }

    case PT_TIMETOSEC:
      {
	error = db_convert_time_to_sec (arg1, result);
	if (error < 0)
	  {
	    PT_ERRORc (parser, o1, er_msg ());
	    return 0;
	  }
	else
	  {
	    return 1;
	  }
      }

    case PT_SECTOTIME:
      {
	error = db_convert_sec_to_time (arg1, result);
	if (error < 0)
	  {
	    PT_ERRORc (parser, o1, er_msg ());
	    return 0;
	  }
	else
	  {
	    return 1;
	  }
      }

    case PT_MAKEDATE:
      {
	error = db_add_days_to_year (arg1, arg2, result);
	if (error < 0)
	  {
	    PT_ERRORc (parser, o1, er_msg ());
	    return 0;
	  }
	else
	  {
	    return 1;
	  }
      }

    case PT_MAKETIME:
      {
	error = db_convert_to_time (arg1, arg2, arg3, result);
	if (error < 0)
	  {
	    PT_ERRORc (parser, o1, er_msg ());
	    return 0;
	  }
	else
	  {
	    return 1;
	  }
      }

    case PT_ADDTIME:
      {
	error = db_add_time (arg1, arg2, result, NULL);
	if (error < 0)
	  {
	    PT_ERRORc (parser, o1, er_msg ());
	    return 0;
	  }
	else
	  {
	    return 1;
	  }
      }

    case PT_WEEKF:
      {
	error = db_get_date_week (arg1, arg2, result);
	if (error < 0)
	  {
	    PT_ERRORc (parser, o1, er_msg ());
	    return 0;
	  }
	else
	  {
	    return 1;
	  }
      }

    case PT_SCHEMA:
      {
	/* the schema is the current user, as in XASL generation */
	char *username = db_get_user_name ();

	db_make_null (result);
	if (username == NULL)
	  {
	    assert (er_errid () != NO_ERROR);
	    PT_ERRORc (parser, o1, er_msg ());
	    return 0;
	  }

	error = db_make_string_copy (result, username);
	db_string_free (username);
	if (error < 0)
	  {
	    PT_ERRORc (parser, o1, er_msg ());
	    return 0;
	  }
	else
	  {
	    return 1;
	  }
      }

    case PT_DATABASE:
      db_make_null (result);
      error = db_make_string (&tmp_val, db_get_database_name ());
      if (error < 0)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}

      error = db_value_clone (&tmp_val, result);
      if (error < 0)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      else
	{
	  return 1;
	}

    case PT_VERSION:
      {
	db_make_null (result);
	error = db_make_string (&tmp_val, db_get_database_version ());
	if (error < 0)
	  {
	    PT_ERRORc (parser, o1, er_msg ());
	    return 0;
	  }

	error = db_value_clone (&tmp_val, result);
	if (error < 0)
	  {
	    PT_ERRORc (parser, o1, er_msg ());
	    return 0;
	  }
	else
	  {
	    return 1;
	  }
      }

    case PT_MONTHS_BETWEEN:
      error = db_months_between (arg1, arg2, result);
      if (error < 0)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      else
	{
	  return 1;
	}

    case PT_FORMAT:
      error = db_format (arg1, arg2, arg3, result, NULL);
      if (error < 0)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      else
	{
	  return 1;
	}

    case PT_DATE_FORMAT:
      error = db_date_format (arg1, arg2, arg3, result, domain);
      if (error < 0)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      else
	{
	  return 1;
	}

    case PT_ADDDATE:
      error = db_date_add_interval_days (result, arg1, arg2);
      if (error < 0)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      else
	{
	  return 1;
	}

    case PT_DATEDIFF:
      error = db_date_diff (arg1, arg2, result);
      if (error < 0)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      else
	{
	  return 1;
	}
      break;

    case PT_TIMEDIFF:
      error = db_time_diff (arg1, arg2, result);
      if (error < 0)
	{
	  PT_ERRORc (parser, expr, er_msg ());
	  return 0;
	}
      else
	{
	  return 1;
	}
      break;

    case PT_SUBDATE:
      error = db_date_sub_interval_days (result, arg1, arg2);
      if (error < 0)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      else
	{
	  return 1;
	}

    case PT_DATE_ADD:
      error = db_date_add_interval_expr (result, arg1, arg2, o3->info.value.data_value.i);
      if (error < 0)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      else
	{
	  return 1;
	}

    case PT_DATE_SUB:
      error = db_date_sub_interval_expr (result, arg1, arg2, o3->info.value.data_value.i);
      if (error < 0)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      else
	{
	  return 1;
	}

    case PT_SYS_DATE:
      {
	DB_DATETIME *tmp_datetime;

	db_value_domain_init (result, DB_TYPE_DATE, DB_DEFAULT_PRECISION, DB_DEFAULT_SCALE);

	tmp_datetime = db_get_datetime (&parser->sys_datetime);

	db_value_put_encoded_date (result, &tmp_datetime->date);

	return 1;
      }

    case PT_UTC_DATE:
      {
	DB_DATE date;
	DB_TIMESTAMP *timestamp;
	int year, month, day, hour, minute, second;

	timestamp = db_get_timestamp (&parser->sys_epochtime);
	tz_timestamp_decode_no_leap_sec (*timestamp, &year, &month, &day, &hour, &minute, &second);
	date = julian_encode (month + 1, day, year);
	db_value_put_encoded_date (result, &date);
	return 1;
      }

    case PT_CURRENT_DATE:
      {
	TZ_REGION system_tz_region, session_tz_region;
	DB_DATETIME *tmp_datetime, dest_dt;
	int err_status = 0;

	db_value_domain_init (result, DB_TYPE_DATE, DB_DEFAULT_PRECISION, DB_DEFAULT_SCALE);
	tz_get_system_tz_region (&system_tz_region);
	tz_get_session_tz_region (&session_tz_region);
	/* convert into a local; the statement clock must stay in the system time zone for later readers */
	tmp_datetime = db_get_datetime (&parser->sys_datetime);
	err_status =
	  tz_conv_tz_datetime_w_region (tmp_datetime, &system_tz_region, &session_tz_region, &dest_dt, NULL, NULL);
	if (err_status != NO_ERROR)
	  {
	    return err_status;
	  }
	db_value_put_encoded_date (result, &dest_dt.date);

	return 1;
      }

    case PT_UTC_TIME:
      {
	DB_TIME db_time;
	DB_TIMESTAMP *tmp_datetime;

	tmp_datetime = db_get_timestamp (&parser->sys_epochtime);
	db_time = (DB_TIME) (*tmp_datetime % SECONDS_OF_ONE_DAY);
	db_value_put_encoded_time (result, &db_time);
	return 1;
      }

    case PT_SYS_TIME:
      {
	DB_DATETIME *tmp_datetime;
	DB_TIME tmp_time;

	db_value_domain_init (result, DB_TYPE_TIME, DB_DEFAULT_PRECISION, DB_DEFAULT_SCALE);

	tmp_datetime = db_get_datetime (&parser->sys_datetime);
	tmp_time = tmp_datetime->time / 1000;

	db_value_put_encoded_time (result, &tmp_time);

	return 1;
      }

    case PT_CURRENT_TIME:
      {
	DB_DATETIME *tmp_datetime;
	DB_TIME cur_time, tmp_time;
	const char *t_source, *t_dest;
	int err_status = 0, len_source, len_dest;

	db_value_domain_init (result, DB_TYPE_TIME, DB_DEFAULT_PRECISION, DB_DEFAULT_SCALE);
	t_source = tz_get_system_timezone ();
	t_dest = tz_get_session_local_timezone ();
	len_source = (int) strlen (t_source);
	len_dest = (int) strlen (t_dest);
	tmp_datetime = db_get_datetime (&parser->sys_datetime);
	tmp_time = tmp_datetime->time / 1000;

	err_status = tz_conv_tz_time_w_zone_name (&tmp_time, t_source, len_source, t_dest, len_dest, &cur_time);
	if (err_status != NO_ERROR)
	  {
	    return err_status;
	  }
	db_value_put_encoded_time (result, &cur_time);

	return 1;
      }

    case PT_SYS_TIMESTAMP:
      {
	DB_DATETIME *tmp_datetime;
	DB_DATE tmp_date = 0;
	DB_TIME tmp_time = 0;
	DB_TIMESTAMP tmp_timestamp;

	db_value_domain_init (result, DB_TYPE_TIMESTAMP, DB_DEFAULT_PRECISION, DB_DEFAULT_SCALE);

	tmp_datetime = db_get_datetime (&parser->sys_datetime);
	tmp_date = tmp_datetime->date;
	tmp_time = tmp_datetime->time / 1000;

	(void) db_timestamp_encode_ses (&tmp_date, &tmp_time, &tmp_timestamp, NULL);
	db_make_timestamp (result, tmp_timestamp);

	return 1;
      }

    case PT_CURRENT_TIMESTAMP:
      {
	DB_DATETIME *tmp_datetime;
	DB_DATE tmp_date = 0;
	DB_TIME tmp_time = 0;
	DB_TIMESTAMP tmp_timestamp;

	db_value_domain_init (result, DB_TYPE_TIMESTAMP, DB_DEFAULT_PRECISION, DB_DEFAULT_SCALE);

	tmp_datetime = db_get_datetime (&parser->sys_datetime);
	tmp_date = tmp_datetime->date;
	tmp_time = tmp_datetime->time / 1000;

	(void) db_timestamp_encode_sys (&tmp_date, &tmp_time, &tmp_timestamp, NULL);
	db_make_timestamp (result, tmp_timestamp);

	return 1;
      }

    case PT_SYS_DATETIME:
      {
	DB_DATETIME *tmp_datetime;

	db_value_domain_init (result, DB_TYPE_DATETIME, DB_DEFAULT_PRECISION, DB_DEFAULT_SCALE);
	tmp_datetime = db_get_datetime (&parser->sys_datetime);

	db_make_datetime (result, tmp_datetime);

	return 1;
      }

    case PT_CURRENT_DATETIME:
      {
	TZ_REGION system_tz_region, session_tz_region;
	DB_DATETIME *tmp_datetime, dest_dt;
	int err_status;

	db_value_domain_init (result, DB_TYPE_DATETIME, DB_DEFAULT_PRECISION, DB_DEFAULT_SCALE);
	tmp_datetime = db_get_datetime (&parser->sys_datetime);
	tz_get_system_tz_region (&system_tz_region);
	tz_get_session_tz_region (&session_tz_region);
	err_status =
	  tz_conv_tz_datetime_w_region (tmp_datetime, &system_tz_region, &session_tz_region, &dest_dt, NULL, NULL);
	if (err_status != NO_ERROR)
	  {
	    return err_status;
	  }

	db_make_datetime (result, &dest_dt);

	return 1;
      }

    case PT_CURRENT_USER:
      {
	const char *username = au_get_current_user_name ();

	error = db_make_string_copy (result, username);
	db_string_free ((char *) username);
	if (error < 0)
	  {
	    PT_ERRORc (parser, o1, er_msg ());
	    return 0;
	  }
	else
	  {
	    return 1;
	  }
      }

    case PT_USER:
      {
	char *user = NULL;

	user = db_get_user_and_host_name ();
	db_make_null (result);

	error = db_make_string (&tmp_val, user);
	if (error < 0)
	  {
	    PT_ERRORc (parser, o1, er_msg ());
	    db_private_free (NULL, user);
	    return 0;
	  }
	tmp_val.need_clear = true;

	error = pr_clone_value (&tmp_val, result);
	if (error < 0)
	  {
	    PT_ERRORc (parser, o1, er_msg ());
	    return 0;
	  }
	else
	  {
	    return 1;
	  }
      }

    case PT_ROW_COUNT:
      db_make_int (result, pt_get_row_count ());
      return 1;

    case PT_LAST_INSERT_ID:
      if (csession_get_last_insert_id (&tmp_val, !obt_Last_insert_id_generated) != NO_ERROR)
	{
	  return 0;
	}
      else
	{
	  db_value_clone (&tmp_val, result);
	  return 1;
	}

    case PT_LOCAL_TRANSACTION_ID:
      db_value_clone (&parser->local_transaction_id, result);
      return 1;

    case PT_TO_CHAR:
      /* TO_CHAR is late bound, so over a session variable or a host variable it has no data type and gets the
       * variable domain. Use the VARCHAR domain the server gives it in pt_to_regu_variable, which keeps the collation
       * of a string argument. */
      if (TP_DOMAIN_TYPE (domain) == DB_TYPE_VARIABLE)
	{
	  PT_NODE *to_char_type = pt_make_prim_data_type (parser, PT_TYPE_VARCHAR);

	  if (to_char_type == NULL)
	    {
	      return 0;
	    }
	  to_char_type->info.data_type.collation_flag = TP_DOMAIN_COLL_LEAVE;
	  domain = tp_domain_cache (pt_data_type_to_db_domain (parser, to_char_type, NULL));
	  parser_free_tree (parser, to_char_type);
	  if (domain == NULL)
	    {
	      PT_INTERNAL_ERROR (parser, "make the domain of TO_CHAR");
	      return 0;
	    }
	}
      error = db_to_char (arg1, arg2, arg3, result, domain);
      if (error < 0)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      else
	{
	  return 1;
	}

    case PT_BIT_TO_BFILE:
      error = db_bit_to_bfile (arg1, result);
      if (error < 0)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      else
	{
	  return 1;
	}

    case PT_CHAR_TO_BFILE:
      error = db_char_to_bfile (arg1, result);
      if (error < 0)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      else
	{
	  return 1;
	}

    case PT_BFILE_FROM_FILE:
      error = db_bfile_from_file (arg1, result);
      if (error < 0)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      else
	{
	  return 1;
	}

    case PT_BFILE_TO_BIT:
      error = db_bfile_to_bit (arg1, arg2, result);
      if (error < 0)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      else
	{
	  return 1;
	}

    case PT_BFILE_LENGTH:
      error = db_bfile_length (arg1, result);
      if (error < 0)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      else
	{
	  return 1;
	}

    case PT_CHAR_TO_CFILE:
      error = db_char_to_cfile (arg1, result);
      if (error < 0)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      else
	{
	  return 1;
	}

    case PT_CFILE_FROM_FILE:
      error = db_cfile_from_file (arg1, result);
      if (error < 0)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      else
	{
	  return 1;
	}

    case PT_CFILE_TO_CHAR:
      error = db_cfile_to_char (arg1, arg2, result);
      if (error < 0)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      else
	{
	  return 1;
	}

    case PT_CFILE_LENGTH:
      error = db_cfile_length (arg1, result);
      if (error < 0)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      else
	{
	  return 1;
	}

    case PT_BIT_TO_BLOB:
      error = db_bit_to_blob (arg1, result);
      if (error < 0)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      else
	{
	  return 1;
	}

    case PT_CHAR_TO_BLOB:
      error = db_char_to_blob (arg1, result);
      if (error < 0)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      else
	{
	  return 1;
	}

    case PT_BLOB_FROM_FILE:
      if (expr->info.expr.is_lob_direct_target)
	{
	  error = db_blob_from_file_pending (arg1, result);
	}
      else
	{
	  error = db_blob_from_file (arg1, result);
	}
      if (error < 0)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      else
	{
	  return 1;
	}

    case PT_BLOB_TO_BIT:
      error = db_blob_to_bit (arg1, arg2, result);
      if (error < 0)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      else
	{
	  return 1;
	}

    case PT_BLOB_LENGTH:
      error = db_blob_length (arg1, result);
      if (error < 0)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      else
	{
	  return 1;
	}

    case PT_CHAR_TO_CLOB:
      error = db_char_to_clob (arg1, result);
      if (error < 0)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      else
	{
	  return 1;
	}

    case PT_CLOB_FROM_FILE:
      if (expr->info.expr.is_lob_direct_target)
	{
	  error = db_clob_from_file_pending (arg1, result);
	}
      else
	{
	  error = db_clob_from_file (arg1, result);
	}
      if (error < 0)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      else
	{
	  return 1;
	}

    case PT_CLOB_TO_CHAR:
      error = db_clob_to_char (arg1, arg2, result);
      if (error < 0)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      else
	{
	  return 1;
	}

    case PT_BFILE_TO_BLOB:
      if (expr->info.expr.is_lob_direct_target)
	{
	  error = db_bfile_to_blob_pending (arg1, result);
	}
      else
	{
	  error = db_bfile_to_blob (arg1, result);
	}
      if (error < 0)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      else
	{
	  return 1;
	}

    case PT_BLOB_TO_BFILE:
      error = db_blob_to_bfile (arg1, result);
      if (error < 0)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      else
	{
	  return 1;
	}

    case PT_CFILE_TO_CLOB:
      if (expr->info.expr.is_lob_direct_target)
	{
	  error = db_cfile_to_clob_pending (arg1, result);
	}
      else
	{
	  error = db_cfile_to_clob (arg1, result);
	}
      if (error < 0)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      else
	{
	  return 1;
	}

    case PT_CLOB_TO_CFILE:
      error = db_clob_to_cfile (arg1, result);
      if (error < 0)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      else
	{
	  return 1;
	}

    case PT_CLOB_LENGTH:
      error = db_clob_length (arg1, result);
      if (error < 0)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      else
	{
	  return 1;
	}

    case PT_TO_DATE:
      error = db_to_date (arg1, arg2, arg3, result);
      if (error < 0)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      else
	{
	  return 1;
	}

    case PT_TO_TIME:
      error = db_to_time (arg1, arg2, arg3, DB_TYPE_TIME, result);
      if (error < 0)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      else
	{
	  return 1;
	}

    case PT_TO_TIMESTAMP:
      error = db_to_timestamp (arg1, arg2, arg3, DB_TYPE_TIMESTAMP, result);
      if (error < 0)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      else
	{
	  return 1;
	}

    case PT_TO_DATETIME:
      error = db_to_datetime (arg1, arg2, arg3, DB_TYPE_DATETIME, result);
      if (error < 0)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      else
	{
	  return 1;
	}

    case PT_TO_NUMBER:
      error = db_to_number (arg1, arg2, arg3, result);
      if (error < 0)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      else
	{
	  return 1;
	}

    case PT_EVALUATE_VARIABLE:
      {
	int err = 0;
	assert (DB_VALUE_DOMAIN_TYPE (arg1) == DB_TYPE_CHAR);
	err = db_get_variable (arg1, result);
	if (err != NO_ERROR)
	  {
	    PT_ERRORc (parser, o1, er_msg ());
	    return 0;
	  }
	return 1;
      }

    case PT_CAST:
      if (TP_DOMAIN_TYPE (domain) == DB_TYPE_VARIABLE)
	{
	  return 0;
	}
      if (PT_IS_EXPR_NODE (expr) && PT_EXPR_INFO_IS_FLAGED (expr, PT_EXPR_INFO_CAST_WRAP | PT_EXPR_INFO_CAST_NOFAIL))
	{
	  dom_status = tp_value_cast (arg1, result, domain, false);
	}
      else
	{
	  /* a CAST the user wrote truncates a longer string, as the server's T_CAST does */
	  dom_status = tp_value_cast_force (arg1, result, domain, false);
	}
      if (dom_status != DOMAIN_COMPATIBLE)
	{
	  assert (expr->node_type == PT_EXPR);
	  if (PT_EXPR_INFO_IS_FLAGED (expr, PT_EXPR_INFO_CAST_NOFAIL))
	    {
	      db_make_null (result);
	      return 1;
	    }
	  if (er_errid () != NO_ERROR)
	    {
	      PT_ERRORc (parser, o1, er_msg ());
	    }
	  PT_ERRORmf2 (parser, o1, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_CANT_COERCE_TO,
		       pt_short_print (parser, o1), pt_show_type_enum (rTyp));
	  return 0;
	}
      else
	{
	  return 1;
	}

    case PT_CASE:
    case PT_DECODE:
      /* If arg3 = NULL, then arg2 = NULL and arg1 != NULL.  For this case, we've already finished checking
       * case_search_condition. */
      if (arg3 && (DB_VALUE_TYPE (arg3) == DB_TYPE_INTEGER && db_get_int (arg3) != 0))
	{
	  if (tp_value_coerce (arg1, result, domain) != DOMAIN_COMPATIBLE)
	    {
	      pt_cast_error (parser, o1, rTyp);
	      return 0;
	    }
	}
      else
	{
	  if (tp_value_coerce (arg2, result, domain) != DOMAIN_COMPATIBLE)
	    {
	      pt_cast_error (parser, o2, rTyp);
	      return 0;
	    }
	}
      break;

    case PT_NULLIF:
      if (tp_value_compare (arg1, arg2, 1, 0) == DB_EQ)
	{
	  db_make_null (result);
	}
      else
	{
	  if (pr_clone_value ((DB_VALUE *) arg1, result) != NO_ERROR)
	    {
	      PT_ERRORc (parser, o1, er_msg ());
	      return 0;
	    }
	}
      return 1;

    case PT_EXTRACT:
      if (typ1 == DB_TYPE_NULL)
	{
	  db_make_null (result);
	}
      else
	{
	  MISC_OPERAND q_qualifier;
	  TP_DOMAIN *domain_p;

	  q_qualifier = pt_misc_to_qp_misc_operand (qualifier);
	  domain_p = tp_domain_resolve_default (DB_TYPE_INTEGER);

	  if (q_qualifier == (MISC_OPERAND) 0)
	    {
	      return 0;
	    }

	  if (db_string_extract_dbval (q_qualifier, arg1, result, domain_p) != NO_ERROR)
	    {
	      return 0;
	    }
	}			/* else */
      break;

    case PT_EQ:
    case PT_NE:
    case PT_GE:
    case PT_GT:
    case PT_LT:
    case PT_LE:

    case PT_SETEQ:
    case PT_SETNEQ:
    case PT_SUPERSETEQ:
    case PT_SUPERSET:
    case PT_SUBSETEQ:
    case PT_SUBSET:

    case PT_NULLSAFE_EQ:

    case PT_IS_IN:
    case PT_IS_NOT_IN:
    case PT_EQ_SOME:
    case PT_NE_SOME:
    case PT_GT_SOME:
    case PT_GE_SOME:
    case PT_LT_SOME:
    case PT_LE_SOME:
    case PT_EQ_ALL:
    case PT_NE_ALL:
    case PT_GT_ALL:
    case PT_GE_ALL:
    case PT_LT_ALL:
    case PT_LE_ALL:
    case PT_LIKE:
    case PT_NOT_LIKE:
    case PT_RLIKE:
    case PT_NOT_RLIKE:
    case PT_RLIKE_BINARY:
    case PT_NOT_RLIKE_BINARY:
    case PT_BETWEEN:
    case PT_NOT_BETWEEN:
    case PT_RANGE:

      if (op != PT_BETWEEN && op != PT_NOT_BETWEEN && op != PT_RANGE && op != PT_IS_NOT_IN
	  && (op != PT_EQ || qualifier != PT_EQ_TORDER))
	{
	  if ((typ1 == DB_TYPE_NULL || typ2 == DB_TYPE_NULL) && op != PT_NULLSAFE_EQ)
	    {
	      db_make_null (result);	/* NULL comp_op any = NULL */
	      break;
	    }
	}

      switch (op)
	{
	case PT_EQ:
	  if (qualifier == PT_EQ_TORDER)
	    {
	      cmp_result = tp_value_compare (arg1, arg2, 1, 1);
	      cmp = (cmp_result == DB_UNK) ? -1 : (cmp_result == DB_EQ) ? 1 : 0;
	      break;
	    }

	  [[fallthrough]];
	case PT_SETEQ:
	  cmp_result = (DB_VALUE_COMPARE_RESULT) db_value_compare (arg1, arg2);
	  cmp = (cmp_result == DB_UNK) ? -1 : (cmp_result == DB_EQ) ? 1 : 0;
	  break;

	case PT_NE:
	case PT_SETNEQ:
	  cmp_result = (DB_VALUE_COMPARE_RESULT) db_value_compare (arg1, arg2);
	  cmp = (cmp_result == DB_UNK) ? -1 : (cmp_result != DB_EQ) ? 1 : 0;
	  break;

	case PT_NULLSAFE_EQ:
	  /* an operand that is not a value is NULL here (arg is a dummy NULL), which is right only for a typed NULL */
	  if ((o1 && o1->node_type != PT_VALUE && !pt_is_null_or_cast_of_null (o1))
	      || (o2 && o2->node_type != PT_VALUE && !pt_is_null_or_cast_of_null (o2)))
	    {
	      return 0;
	    }
	  if (arg1 == NULL || arg1->domain.general_info.is_null)
	    {
	      if (arg2 == NULL || arg2->domain.general_info.is_null)
		{
		  cmp_result = DB_EQ;
		}
	      else
		{
		  cmp_result = DB_NE;
		}
	    }
	  else
	    {
	      if (arg2 == NULL || arg2->domain.general_info.is_null)
		{
		  cmp_result = DB_NE;
		}
	      else
		{
		  cmp_result = (DB_VALUE_COMPARE_RESULT) db_value_compare (arg1, arg2);
		}
	    }
	  cmp = (cmp_result == DB_EQ) ? 1 : 0;
	  break;

	case PT_SUPERSETEQ:
	  cmp_result = (DB_VALUE_COMPARE_RESULT) db_set_compare (arg1, arg2);
	  cmp = (cmp_result == DB_UNK) ? -1 : (cmp_result == DB_EQ || cmp_result == DB_SUPERSET) ? 1 : 0;
	  break;

	case PT_SUPERSET:
	  cmp_result = (DB_VALUE_COMPARE_RESULT) db_set_compare (arg1, arg2);
	  cmp = (cmp_result == DB_UNK) ? -1 : (cmp_result == DB_SUPERSET) ? 1 : 0;
	  break;

	case PT_SUBSET:
	  cmp_result = (DB_VALUE_COMPARE_RESULT) db_set_compare (arg1, arg2);
	  cmp = (cmp_result == DB_UNK) ? -1 : (cmp_result == DB_SUBSET) ? 1 : 0;
	  break;

	case PT_SUBSETEQ:
	  cmp_result = (DB_VALUE_COMPARE_RESULT) db_set_compare (arg1, arg2);
	  cmp = (cmp_result == DB_UNK) ? -1 : (cmp_result == DB_EQ || cmp_result == DB_SUBSET) ? 1 : 0;
	  break;

	case PT_GE:
	  cmp_result = (DB_VALUE_COMPARE_RESULT) db_value_compare (arg1, arg2);
	  cmp = (cmp_result == DB_UNK) ? -1 : (cmp_result == DB_EQ || cmp_result == DB_GT) ? 1 : 0;
	  break;

	case PT_GT:
	  cmp_result = (DB_VALUE_COMPARE_RESULT) db_value_compare (arg1, arg2);
	  cmp = (cmp_result == DB_UNK) ? -1 : (cmp_result == DB_GT) ? 1 : 0;
	  break;

	case PT_LE:
	  cmp_result = (DB_VALUE_COMPARE_RESULT) db_value_compare (arg1, arg2);
	  cmp = (cmp_result == DB_UNK) ? -1 : (cmp_result == DB_EQ || cmp_result == DB_LT) ? 1 : 0;
	  break;

	case PT_LT:
	  cmp_result = (DB_VALUE_COMPARE_RESULT) db_value_compare (arg1, arg2);
	  cmp = (cmp_result == DB_UNK) ? -1 : (cmp_result == DB_LT) ? 1 : 0;
	  break;

	case PT_EQ_SOME:
	case PT_IS_IN:
	  cmp = set_issome (arg1, db_get_set (arg2), PT_EQ_SOME, 1);
	  break;

	case PT_NE_SOME:
	case PT_GE_SOME:
	case PT_GT_SOME:
	case PT_LT_SOME:
	case PT_LE_SOME:
	  cmp = set_issome (arg1, db_get_set (arg2), op, 1);
	  break;

	case PT_EQ_ALL:
	  cmp = set_issome (arg1, db_get_set (arg2), PT_NE_SOME, 1);
	  if (cmp == 1)
	    cmp = 0;
	  else if (cmp == 0)
	    cmp = 1;
	  break;

	case PT_IS_NOT_IN:
	  if (o2->node_type == PT_VALUE && o2->info.value.is_false_where)
	    {
	      cmp = 1;
	      break;
	    }
	  [[fallthrough]];
	case PT_NE_ALL:
	  cmp = set_issome (arg1, db_get_set (arg2), PT_EQ_SOME, 1);
	  if (cmp == 1)
	    cmp = 0;
	  else if (cmp == 0)
	    cmp = 1;
	  break;

	case PT_GE_ALL:
	  cmp = set_issome (arg1, db_get_set (arg2), PT_LT_SOME, 1);
	  if (cmp == 1)
	    cmp = 0;
	  else if (cmp == 0)
	    cmp = 1;
	  break;

	case PT_GT_ALL:
	  cmp = set_issome (arg1, db_get_set (arg2), PT_LE_SOME, 1);
	  if (cmp == 1)
	    cmp = 0;
	  else if (cmp == 0)
	    cmp = 1;
	  break;

	case PT_LT_ALL:
	  cmp = set_issome (arg1, db_get_set (arg2), PT_GE_SOME, 1);
	  if (cmp == 1)
	    cmp = 0;
	  else if (cmp == 0)
	    cmp = 1;
	  break;

	case PT_LE_ALL:
	  cmp = set_issome (arg1, db_get_set (arg2), PT_GT_SOME, 1);
	  if (cmp == 1)
	    cmp = 0;
	  else if (cmp == 0)
	    cmp = 1;
	  break;

	case PT_LIKE:
	case PT_NOT_LIKE:
	  {
	    DB_VALUE *esc_char = arg3;
	    DB_VALUE slash_char;
	    char const *slash_str = "\\";

	    /* with no ESCAPE clause the backslash escapes only under require_like_escape_character, as when the term is
	     * evaluated (pt_to_pred_expr_local_with_arg ()); no_backslash_escapes concerns string literals only */
	    if (prm_get_bool_value (PRM_ID_REQUIRE_LIKE_ESCAPE_CHARACTER) && DB_IS_NULL (esc_char))
	      {
		INTL_CODESET arg1_cs = DB_IS_NULL (arg1) ? LANG_SYS_CODESET : db_get_string_codeset (arg1);
		int arg1_coll = DB_IS_NULL (arg1) ? LANG_SYS_COLLATION : db_get_string_collation (arg1);
		/* when compat_mode=mysql, the slash '\\' is an escape character for LIKE pattern, unless user
		 * explicitly specifies otherwise. */
		esc_char = &slash_char;
		db_make_char (esc_char, 1, slash_str, 1, arg1_cs, arg1_coll);

		esc_char->need_clear = false;
	      }

	    if (db_string_like (arg1, arg2, esc_char, &cmp))
	      {
		/* db_string_like() also checks argument types */
		return 0;
	      }
	    cmp = ((op == PT_LIKE && cmp == V_TRUE) || (op == PT_NOT_LIKE && cmp == V_FALSE)) ? 1 : 0;
	  }
	  break;

	case PT_RLIKE:
	case PT_NOT_RLIKE:
	case PT_RLIKE_BINARY:
	case PT_NOT_RLIKE_BINARY:
	  {
	    int err = db_string_rlike (arg1, arg2, arg3, NULL, &cmp);

	    switch (err)
	      {
	      case NO_ERROR:
		break;
	      case ER_REGEX_COMPILE_ERROR:
	      case ER_REGEX_EXEC_ERROR:
		PT_ERRORc (parser, o1, er_msg ());
		[[fallthrough]];
	      default:
		return 0;
	      }

	    /* negate result if using NOT syntax of operator */
	    if (op == PT_NOT_RLIKE || op == PT_NOT_RLIKE_BINARY)
	      {
		switch (cmp)
		  {
		  case V_TRUE:
		    cmp = V_FALSE;
		    break;

		  case V_FALSE:
		    cmp = V_TRUE;
		    break;

		  default:
		    break;
		  }
	      }
	  }
	  break;

	case PT_BETWEEN:
	  /* special handling for PT_BETWEEN and PT_NOT_BETWEEN */
	  cmp_result = (DB_VALUE_COMPARE_RESULT) db_value_compare (arg2, arg1);
	  cmp_result2 = (DB_VALUE_COMPARE_RESULT) db_value_compare (arg1, arg3);
	  if (((cmp_result == DB_UNK) && (cmp_result2 == DB_UNK))
	      || ((cmp_result == DB_UNK) && ((cmp_result2 == DB_LT) || (cmp_result2 == DB_EQ)))
	      || ((cmp_result2 == DB_UNK) && ((cmp_result == DB_LT) || (cmp_result == DB_EQ))))
	    {
	      cmp = -1;
	    }
	  else if (((cmp_result != DB_UNK) && (!((cmp_result == DB_LT) || (cmp_result == DB_EQ))))
		   || ((cmp_result2 != DB_UNK) && (!((cmp_result2 == DB_LT) || (cmp_result2 == DB_EQ)))))
	    {
	      cmp = 0;
	    }
	  else
	    {
	      cmp = 1;
	    }
	  break;

	case PT_NOT_BETWEEN:
	  /* special handling for PT_BETWEEN and PT_NOT_BETWEEN */
	  cmp_result = (DB_VALUE_COMPARE_RESULT) db_value_compare (arg2, arg1);
	  cmp_result2 = (DB_VALUE_COMPARE_RESULT) db_value_compare (arg1, arg3);
	  if (((cmp_result == DB_UNK) && (cmp_result2 == DB_UNK))
	      || ((cmp_result == DB_UNK) && ((cmp_result2 == DB_LT) || (cmp_result2 == DB_EQ)))
	      || ((cmp_result2 == DB_UNK) && ((cmp_result == DB_LT) || (cmp_result == DB_EQ))))
	    {
	      cmp = -1;
	    }
	  else if (((cmp_result != DB_UNK) && (!((cmp_result == DB_LT) || (cmp_result == DB_EQ))))
		   || ((cmp_result2 != DB_UNK) && (!((cmp_result2 == DB_LT) || (cmp_result2 == DB_EQ)))))
	    {
	      cmp = 1;
	    }
	  else
	    {
	      cmp = 0;
	    }
	  break;

	case PT_RANGE:
	  break;

	default:
	  return 0;
	}

      if (cmp == 1)
	db_make_int (result, 1);
      else if (cmp == 0)
	db_make_int (result, 0);
      else
	db_make_null (result);
      break;

    case PT_SYS_GUID:
      error = db_uuidv4 (result);
      if (error != NO_ERROR)
	{
	  PT_ERRORc (parser, expr, er_msg ());
	  return 0;
	}
      return 1;

    case PT_UUID:
      {
	int version = 4;
	UINT64 epoch_ms = 0;
	UUID_STATE uuid_state;

	if (o1 != NULL)
	  {
	    if (DB_VALUE_TYPE (arg1) == DB_TYPE_NULL)
	      {
		/* NULL version argument is not allowed; UUID() with no argument has no arg1 node */
		PT_ERRORm (parser, expr, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_UUID_INVALID_ARG);
		return 0;
	      }
	    version = db_get_int (arg1);
	  }

	if (version == 0 || version == 4)
	  {
	    error = db_uuid_bin (UUID_V4, NULL, 0, result);
	  }
	else if (version == 7)
	  {
	    uuid_state.last_ms = &parser->uuidv7_last_ms;
	    uuid_state.seq = &parser->uuidv7_seq;
	    epoch_ms = ((UINT64) (*db_get_timestamp (&parser->sys_epochtime)) * 1000ULL)
	      + (UINT64) (db_get_datetime (&parser->sys_datetime)->time % 1000);
	    error = db_uuid_bin (UUID_V7, &uuid_state, epoch_ms, result);
	  }
	else
	  {
	    error = db_uuid_bin (UUID_UNSUPPORTED, NULL, 0, result);
	  }

	if (error != NO_ERROR)
	  {
	    PT_ERRORc (parser, expr, er_msg ());
	    return 0;
	  }
      }
      return 1;

    case PT_INDEX_CARDINALITY:
    case PT_ESTIMATED_TABLE_ROWS:
    case PT_ESTIMATED_AVG_ROW_LENGTH:
    case PT_ESTIMATED_DATA_LENGTH:
    case PT_ESTIMATED_DATA_FREE:
    case PT_CLASS_LAST_ANALYZED_BY_OID:
    case PT_CLASS_STATS_STRATEGY_BY_OID:
    case PT_CURRENT_VALUE_BY_OID:
    case PT_SENSITIVITY_LABEL_GRADE_LEVEL:
      /* constant folding for this expression is never performed : is always resolved on server */
      return 0;
    case PT_LIST_DBS:
    case PT_ASSIGN:
    case PT_LIKE_ESCAPE:
    case PT_BETWEEN_AND:
    case PT_BETWEEN_GE_LE:
    case PT_BETWEEN_GE_LT:
    case PT_BETWEEN_GT_LE:
    case PT_BETWEEN_GT_LT:
    case PT_BETWEEN_EQ_NA:
    case PT_BETWEEN_INF_LE:
    case PT_BETWEEN_INF_LT:
    case PT_BETWEEN_GE_INF:
    case PT_BETWEEN_GT_INF:
      /* these don't need to be handled */
      return 0;

    case PT_TO_ENUMERATION_VALUE:
      {
	TP_DOMAIN *enum_domain = NULL;

	assert (expr->info.expr.arg1 != NULL);
	assert (expr->data_type != NULL);

	enum_domain = pt_data_type_to_db_domain (parser, expr->data_type, NULL);
	if (enum_domain == NULL)
	  {
	    return 0;
	  }

	enum_domain = tp_domain_cache (enum_domain);

	error = db_value_to_enumeration_value (arg1, result, enum_domain, DB_TYPE_NULL, NULL);
	if (error < 0)
	  {
	    PT_ERRORc (parser, o1, er_msg ());
	    return 0;
	  }
	else
	  {
	    /* a NULL operand (a NULL bound to a host variable, or a NULL in an IN list or a set) converts to NULL, which
	     * is no enumeration value: fold it to NULL, as the server gives NULL for it as well */
	    if (DB_VALUE_TYPE (result) == DB_TYPE_ENUMERATION && db_get_enum_short (result) == DB_ENUM_OVERFLOW_VAL)
	      {
		/* To avoid coercing result to enumeration type later on, we consider that this expression cannot be
		 * folded */
		return 0;
	      }
	    else
	      {
		return 1;
	      }
	  }
      }
      break;

    case PT_INET_ATON:
      error = db_inet_aton (result, arg1);
      if (error != NO_ERROR)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      break;

    case PT_INET_NTOA:
      error = db_inet_ntoa (result, arg1);
      if (error != NO_ERROR)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      break;

    case PT_COERCIBILITY:
      /* this expression should always be folded to constant */
      assert (false);
      break;

    case PT_CHARSET:
    case PT_COLLATION:
      error = db_get_cs_coll_info (result, arg1, (op == PT_CHARSET) ? 0 : 1);
      if (error != NO_ERROR)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      break;

    case PT_WIDTH_BUCKET:
      between_ge_lt = o2->info.expr.arg2;
      assert (between_ge_lt != NULL && between_ge_lt->node_type == PT_EXPR
	      && between_ge_lt->info.expr.op == PT_BETWEEN_GE_LT);

      between_ge_lt_arg1 = between_ge_lt->info.expr.arg1;
      assert (between_ge_lt_arg1 != NULL && between_ge_lt_arg1->node_type == PT_VALUE);

      between_ge_lt_arg2 = between_ge_lt->info.expr.arg2;
      assert (between_ge_lt_arg2 != NULL && between_ge_lt_arg2->node_type == PT_VALUE);

      width_bucket_arg2 = pt_value_to_db (parser, between_ge_lt_arg1);
      if (width_bucket_arg2 == NULL)
	{
	  /* error is set in pt_value_to_db */
	  return 0;
	}
      width_bucket_arg3 = pt_value_to_db (parser, between_ge_lt_arg2);
      if (width_bucket_arg3 == NULL)
	{
	  return 0;
	}

      /* get all the parameters */
      error = db_width_bucket (result, arg1, width_bucket_arg2, width_bucket_arg3, arg3);
      if (error != NO_ERROR)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      break;

    case PT_INDEX_PREFIX:
      error = db_string_index_prefix (arg1, arg2, arg3, result);
      if (error < 0)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}

      break;

    case PT_SLEEP:
      error = db_sleep (result, arg1);
      if (error < 0)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      break;

    case PT_NEW_TIME:
      error = db_new_time (arg1, arg2, arg3, result);
      if (error < 0)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      break;

    case PT_FROM_TZ:
      error = db_from_tz (arg1, arg2, result);
      if (error < 0)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      break;

    case PT_TZ_OFFSET:
      {
	DB_VALUE timezone;
	int timezone_milis;
	DB_DATETIME *tmp_datetime, utc_datetime;

	tmp_datetime = db_get_datetime (&parser->sys_datetime);
	db_sys_timezone (&timezone);
	timezone_milis = db_get_int (&timezone) * 60000;
	db_add_int_to_datetime (tmp_datetime, timezone_milis, &utc_datetime);

	if (DB_IS_NULL (arg1))
	  {
	    db_make_null (result);
	  }
	else
	  {
	    if (db_tz_offset (arg1, result, &utc_datetime) != NO_ERROR)
	      {
		PT_ERRORc (parser, o1, er_msg ());
		return 0;
	      }
	  }
      }
      break;

    case PT_TO_DATETIME_TZ:
      error = db_to_datetime (arg1, arg2, arg3, DB_TYPE_DATETIMETZ, result);
      if (error < 0)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      else
	{
	  return 1;
	}
      break;

    case PT_CONV_TZ:
      error = db_conv_tz (arg1, result);
      if (error < 0)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      else
	{
	  return 1;
	}
      break;

    case PT_TO_TIMESTAMP_TZ:
      error = db_to_timestamp (arg1, arg2, arg3, DB_TYPE_TIMESTAMPTZ, result);
      if (error < 0)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      else
	{
	  return 1;
	}
      break;

    case PT_UTC_TIMESTAMP:
      {
	DB_TIME time;
	DB_DATE date;
	DB_TIMESTAMP *tmp_timestamp, timestamp;
	int year, month, day, hour, minute, second;

	tmp_timestamp = db_get_timestamp (&parser->sys_epochtime);
	tz_timestamp_decode_no_leap_sec (*tmp_timestamp, &year, &month, &day, &hour, &minute, &second);
	date = julian_encode (month + 1, day, year);
	db_time_encode (&time, hour, minute, second);
	db_timestamp_encode_ses (&date, &time, &timestamp, NULL);
	db_make_timestamp (result, timestamp);
	return 1;
      }

    case PT_CRC32:
      error = db_crc32_dbval (result, arg1);
      if (error < 0)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      else
	{
	  return 1;
	}

    case PT_SCHEMA_DEF:
      error = db_get_schema_def_dbval (result, arg1);
      if (error < 0)
	{
	  const char *table_name = NULL;
	  if (error != ER_QSTR_INVALID_DATA_TYPE)
	    {
	      table_name = db_get_string (arg1);
	      assert (table_name != NULL);

	      if (error == ER_OBJ_NOT_A_CLASS)
		{
		  PT_ERRORmf2 (parser, o1, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_IS_NOT_A, table_name,
			       pt_show_misc_type (PT_CLASS));
		  return 0;
		}
	      else if (error == ER_AU_SELECT_FAILURE)
		{
		  PT_ERRORmf2 (parser, o1, MSGCAT_SET_PARSER_RUNTIME, MSGCAT_RUNTIME_IS_NOT_AUTHORIZED_ON, "select",
			       table_name);
		  return 0;
		}
	    }

	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      else
	{
	  return 1;
	}

    case PT_COLLECTION_TO_STRING:
      error = db_collection_to_string_dbval (result, arg1);
      if (error < 0)
	{
	  PT_ERRORc (parser, o1, er_msg ());
	  return 0;
	}
      return 1;

    default:
      break;
    }

  return 1;

overflow:
  PT_ERRORmf (parser, o1, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_DATA_OVERFLOW_ON, pt_show_type_enum (rTyp));
  return 0;

error_zerodate:
  PT_ERRORc (parser, o1, er_msg ());
  return 0;
}

/*
 * check if the expr node has any dblink-related term
 */
static bool
pt_is_dblink_related (PT_NODE * p)
{
  PT_OP_TYPE op;

  if (p->node_type == PT_EXPR)
    {
      op = p->info.expr.op;

      /* for and, or, xor operator do not check */
      if (op == PT_AND || op == PT_OR || op == PT_XOR)
	{
	  return false;
	}

      if (p->info.expr.arg1 && pt_is_dblink_related (p->info.expr.arg1))
	{
	  return true;
	}
      if (p->info.expr.arg2 && pt_is_dblink_related (p->info.expr.arg2))
	{
	  return true;
	}
      if (p->info.expr.arg3 && pt_is_dblink_related (p->info.expr.arg3))
	{
	  return true;
	}

      return false;
    }

  if (p->node_type == PT_NAME && p->info.name.spec_id)
    {
      PT_NODE *spec;

      spec = (PT_NODE *) (p->info.name.spec_id);
      if (spec->info.spec.derived_table_type == PT_DERIVED_DBLINK_TABLE)
	{
	  return true;
	}
    }

  return false;
}

/*
 * pt_fold_const_expr () - evaluate constant expression
 *   return: the evaluated expression, if successful,
 *           unchanged expr, if not successful.
 *   parser(in): parser global context info for reentrancy
 *   expr(in): a parse tree representation of a constant expression
 */

static PT_NODE *
pt_fold_const_expr (PARSER_CONTEXT * parser, PT_NODE * expr, void *arg)
{
  PT_TYPE_ENUM type1, type2 = PT_TYPE_NONE, type3 = PT_TYPE_NONE, result_type;
  PT_NODE *opd1 = NULL, *opd2 = NULL, *opd3 = NULL, *result = NULL;
  PT_NODE *host_var_opd1 = NULL, *host_var_opd2 = NULL, *host_var_opd3 = NULL;
  DB_VALUE dummy, dbval_res, *arg1, *arg2, *arg3;
  PT_OP_TYPE op;
  PT_NODE *expr_next;
  int line, column, save_set_host_var, paren_type;
  short location;
  const char *alias_print;
  unsigned is_hidden_column;

  // in case of error this functions return the unmodified expr node
  // to avoid a memory leak we need to restore the link of expr->next to expr_next
  // this will be done in the goto end label
  bool has_error = false;
  bool was_error_set = false;

  if (expr == NULL)
    {
      return expr;
    }

  if (expr->node_type != PT_EXPR)
    {
      return expr;
    }

  if (expr->flag.do_not_fold)
    {
      return expr;
    }

  save_set_host_var = parser->flag.set_host_var;
  parser->flag.set_host_var = (prm_get_bool_value (PRM_ID_HOSTVAR_PEEKING)
			       && PT_EXPR_INFO_IS_FLAGED (expr, PT_EXPR_INFO_REMOVABLE)) ? 1 : save_set_host_var;

  location = expr->info.expr.location;
  paren_type = expr->info.expr.paren_type;

  db_make_null (&dbval_res);

  line = expr->line_number;
  column = expr->column_number;
  alias_print = expr->alias_print;
  expr_next = expr->next;
  expr->next = NULL;
  result_type = expr->type_enum;
  result = expr;
  is_hidden_column = expr->flag.is_hidden_column;

  op = expr->info.expr.op;

  if (op == PT_FUNCTION_HOLDER)
    {
      assert (expr->info.expr.arg1 != NULL);

      if (expr->info.expr.arg1->node_type == PT_VALUE)
	{
	  /* const folding OK , replace current node with arg1 VALUE */
	  result = parser_copy_tree (parser, expr->info.expr.arg1);
	  result->info.value.location = location;
	  result->flag.is_hidden_column = is_hidden_column;
	  if (result->info.value.text == NULL)
	    {
	      result->info.value.text = pt_append_string (parser, NULL, result->alias_print);
	    }
	  parser_free_tree (parser, expr);
	}
      else if (expr->info.expr.arg1->node_type != PT_FUNCTION)
	{
	  assert (false);
	}
      goto end;
    }

  if (pt_is_range_expression (op) && expr->info.expr.arg2 != NULL && PT_IS_VALUE_NODE (expr->info.expr.arg2)
      && expr->info.expr.arg2->info.value.is_false_where)
    {
      /* the right operand is a subquery that returns no row (pt_to_false_subquery ()): x op ALL and x NOT IN over the
       * empty set are TRUE, x op SOME and x IN are FALSE, also for a NULL x */
      switch (op)
	{
	case PT_EQ_ALL:
	case PT_NE_ALL:
	case PT_GE_ALL:
	case PT_GT_ALL:
	case PT_LT_ALL:
	case PT_LE_ALL:
	case PT_IS_NOT_IN:
	  db_make_int (&dbval_res, 1);
	  break;
	default:
	  db_make_int (&dbval_res, 0);
	  break;
	}
      if (expr->or_next != NULL && db_get_int (&dbval_res) == 0)
	{
	  /* The predicate is a disjunct of a CNF term: the rest of the OR hangs on its or_next, which end: frees
	   * together with the predicate. FALSE drops out of the OR and the rest of it stays, as the evaluation below
	   * folds a disjunct; TRUE takes the whole OR. No value node is made for the FALSE that drops out. */
	  result = parser_copy_tree_list (parser, expr->or_next);
	}
      else
	{
	  result = pt_dbval_to_value (parser, &dbval_res);
	}
      if (result == NULL)
	{
	  has_error = true;
	}
      goto end;
    }

  /* special handling for only one range - convert to comp op */
  if (op == PT_RANGE)
    {
      PT_NODE *between_and;
      PT_OP_TYPE between_op;

      between_and = expr->info.expr.arg2;
      between_op = between_and->info.expr.op;
      if (between_and->or_next == NULL)
	{			/* has only one range */
	  opd1 = expr->info.expr.arg1;
	  opd2 = between_and->info.expr.arg1;
	  opd3 = between_and->info.expr.arg2;
	  if (opd1 && opd1->node_type == PT_VALUE && opd2 && opd2->node_type == PT_VALUE)
	    {			/* both const */
	      if (between_op == PT_BETWEEN_EQ_NA || between_op == PT_BETWEEN_GT_INF || between_op == PT_BETWEEN_GE_INF
		  || between_op == PT_BETWEEN_INF_LT || between_op == PT_BETWEEN_INF_LE)
		{
		  /* convert to comp op */
		  between_and->info.expr.arg1 = NULL;
		  parser_free_tree (parser, between_and);
		  expr->info.expr.arg2 = opd2;

		  if (between_op == PT_BETWEEN_EQ_NA)
		    {
		      op = expr->info.expr.op = PT_EQ;
		    }
		  else if (between_op == PT_BETWEEN_GT_INF)
		    {
		      op = expr->info.expr.op = PT_GT;
		    }
		  else if (between_op == PT_BETWEEN_GE_INF)
		    {
		      op = expr->info.expr.op = PT_GE;
		    }
		  else if (between_op == PT_BETWEEN_INF_LT)
		    {
		      op = expr->info.expr.op = PT_LT;
		    }
		  else
		    {
		      op = expr->info.expr.op = PT_LE;
		    }
		}
	      else if (between_op == PT_BETWEEN_GE_LE)
		{
		  if (opd3 && opd3->node_type == PT_VALUE)
		    {
		      /* convert to between op */
		      between_and->info.expr.op = PT_BETWEEN_AND;
		      op = expr->info.expr.op = PT_BETWEEN;
		    }
		}
	    }
	}
    }
  else if (op == PT_NEXT_VALUE || op == PT_CURRENT_VALUE || op == PT_CURRENT_VALUE_BY_OID
	   || op == PT_BIT_TO_BFILE || op == PT_CHAR_TO_BFILE
	   || op == PT_BFILE_FROM_FILE || op == PT_BFILE_TO_BIT || op == PT_BFILE_LENGTH
	   || op == PT_CHAR_TO_CFILE || op == PT_CFILE_FROM_FILE || op == PT_CFILE_TO_CHAR
	   || op == PT_CFILE_LENGTH || op == PT_BIT_TO_BLOB || op == PT_BLOB_FROM_FILE
	   || op == PT_CHAR_TO_BLOB || op == PT_BLOB_TO_BIT || op == PT_BLOB_LENGTH
	   || op == PT_CHAR_TO_CLOB || op == PT_CLOB_FROM_FILE || op == PT_CLOB_TO_CHAR || op == PT_CLOB_LENGTH
	   || op == PT_BLOB_TO_BFILE || op == PT_BFILE_TO_BLOB || op == PT_CLOB_TO_CFILE || op == PT_CFILE_TO_CLOB
	   || op == PT_EXEC_STATS || op == PT_TRACE_STATS || op == PT_TZ_OFFSET
	   || op == PT_ESTIMATED_TABLE_ROWS || op == PT_ESTIMATED_AVG_ROW_LENGTH
	   || op == PT_ESTIMATED_DATA_LENGTH || op == PT_ESTIMATED_DATA_FREE || op == PT_CLASS_LAST_ANALYZED_BY_OID
	   || op == PT_CLASS_STATS_STRATEGY_BY_OID)
    {
      goto end;
    }
  else if (op == PT_ROW_COUNT)
    {
      /* not folded: a driver compiles the statement once and executes it many times, each after another statement.
       * An execution reads the count of its own when it makes the XASL (pt_to_regu_variable ()) */
      goto end;
    }
  else if (op == PT_COERCIBILITY)
    {
      PT_COLL_INFER coll_infer;

      if (pt_get_collation_info (expr->info.expr.arg1, &coll_infer))
	{
	  if (coll_infer.coerc_level >= PT_COLLATION_L2_COERC && coll_infer.coerc_level <= PT_COLLATION_L2_BIN_COERC
	      && coll_infer.can_force_cs == true)
	    {
	      db_make_int (&dbval_res, -1);
	    }
	  else
	    {
	      db_make_int (&dbval_res, (int) (coll_infer.coerc_level));
	    }
	}
      else
	{
	  if (prm_get_bool_value (PRM_ID_RETURN_NULL_ON_FUNCTION_ERRORS))
	    {
	      er_clear ();
	      db_make_null (&dbval_res);
	    }
	  else
	    {
	      er_set (ER_WARNING_SEVERITY, ARG_FILE_LINE, ER_OBJ_INVALID_ARGUMENTS, 0);
	      PT_ERRORc (parser, expr, er_msg ());
	      goto end;
	    }
	}

      result = pt_dbval_to_value (parser, &dbval_res);
      goto end;
    }

  opd1 = expr->info.expr.arg1;

  if (opd1 && op == PT_DEFAULTF)
    {
      PT_NODE *default_value, *default_value_date_type;
      bool needs_update_precision = false;

      default_value = parser_copy_tree (parser, opd1->info.name.default_value);
      if (default_value == NULL)
	{
	  has_error = true;
	  goto end;
	}

      default_value_date_type = opd1->info.name.default_value->data_type;
      if (opd1->data_type != NULL)
	{
	  switch (opd1->type_enum)
	    {
	    case PT_TYPE_CHAR:
	    case PT_TYPE_VARCHAR:
	    case PT_TYPE_BIT:
	    case PT_TYPE_VARBIT:
	    case PT_TYPE_NUMERIC:
	    case PT_TYPE_ENUMERATION:
	      if (default_value_date_type == NULL
		  || (default_value_date_type->info.data_type.precision != opd1->data_type->info.data_type.precision)
		  || (opd1->type_enum == PT_TYPE_NUMERIC
		      && (default_value_date_type->info.data_type.dec_precision
			  != opd1->data_type->info.data_type.dec_precision)))
		{
		  needs_update_precision = true;
		}
	      break;

	    default:
	      break;
	    }
	}

      if ((opd1->info.name.default_value->type_enum == PT_TYPE_NULL)
	  || (opd1->info.name.default_value->type_enum == opd1->type_enum && needs_update_precision == false))
	{
	  result = default_value;
	  if (PT_IS_VALUE_NODE (result))
	    {
	      result->info.value.is_folded_default = true;
	    }
	}
      else
	{
	  PT_NODE *dt, *cast_expr;

	  /* need to coerce to opd1->type_enum */
	  cast_expr = parser_new_node (parser, PT_EXPR);
	  if (cast_expr == NULL)
	    {
	      parser_free_tree (parser, default_value);
	      has_error = true;

	      goto end;
	    }

	  cast_expr->line_number = opd1->info.name.default_value->line_number;
	  cast_expr->column_number = opd1->info.name.default_value->column_number;
	  cast_expr->info.expr.op = PT_CAST;
	  cast_expr->info.expr.arg1 = default_value;
	  cast_expr->type_enum = opd1->type_enum;
	  cast_expr->info.expr.location = is_hidden_column;

	  if (opd1->data_type && !PT_IS_COLLECTION_TYPE (opd1->type_enum))
	    {
	      dt = parser_copy_tree (parser, opd1->data_type);
	      if (dt == NULL)
		{
		  parser_free_tree (parser, default_value);
		  parser_free_tree (parser, cast_expr);

		  has_error = true;
		  goto end;
		}
	    }
	  else
	    {
	      dt = parser_new_node (parser, PT_DATA_TYPE);
	      if (dt == NULL)
		{
		  parser_free_tree (parser, default_value);
		  parser_free_tree (parser, cast_expr);

		  has_error = true;
		  goto end;
		}
	      dt->type_enum = opd1->type_enum;

	      /* the data type of a collection is the list of the types of its elements */
	      if (opd1->data_type != NULL)
		{
		  dt->data_type = parser_copy_tree_list (parser, opd1->data_type);
		  if (dt->data_type == NULL)
		    {
		      parser_free_tree (parser, default_value);
		      parser_free_tree (parser, cast_expr);
		      parser_free_tree (parser, dt);

		      has_error = true;
		      goto end;
		    }
		}
	    }

	  cast_expr->info.expr.cast_type = dt;
	  result = cast_expr;
	}

      /* the value keeps telling it is the DEFAULT of its own column (pt_to_insert_default_slots) */
      result->flag.is_own_default = expr->flag.is_own_default;
      goto end;
    }

  if (op == PT_OID_OF_DUPLICATE_KEY)
    {
      OID null_oid;
      PT_NODE *tmp_value = parser_new_node (parser, PT_VALUE);

      if (tmp_value == NULL)
	{
	  has_error = true;
	  goto end;
	}

      /* a NULL OID is returned; the resulting PT_VALUE node will be replaced with a PT_HOST_VAR by the auto
       * parameterization step because of the special force_auto_parameterize flag. Also see and pt_dup_key_update_stmt
       * () and qo_rewrite_queries () */
      tmp_value->type_enum = PT_TYPE_OBJECT;
      OID_SET_NULL (&null_oid);
      db_make_oid (&tmp_value->info.value.db_value, &null_oid);
      tmp_value->info.value.db_value_is_initialized = true;
      tmp_value->data_type = parser_copy_tree (parser, expr->data_type);
      if (tmp_value->data_type == NULL)
	{
	  parser_free_tree (parser, tmp_value);
	  tmp_value = NULL;
	  has_error = true;
	  goto end;
	}
      result = tmp_value;
      goto end;
    }

  if (opd1 && opd1->node_type == PT_HOST_VAR && opd1->info.host_var.index < parser->host_var_count)
    {
      arg1 = pt_value_to_db (parser, opd1);
      if (!DB_IS_NULL (arg1))
	{
	  opd1 = pt_dbval_to_value (parser, arg1);
	  if (opd1 == NULL)
	    {
	      has_error = true;
	      goto end;
	    }
	  result->info.expr.arg1 = (op == PT_LIKE_ESCAPE) ? opd1 : result->info.expr.arg1;
	  host_var_opd1 = (op == PT_LIKE_ESCAPE) ? NULL : opd1;
	}
    }

  if (opd1 && opd1->node_type == PT_VALUE)
    {
      arg1 = pt_value_to_db (parser, opd1);
      type1 = opd1->type_enum;
    }
  else
    {
      if (op == PT_EQ && expr->info.expr.qualifier == PT_EQ_TORDER)
	{
	  goto end;
	}
      db_make_null (&dummy);
      arg1 = &dummy;
      type1 = PT_TYPE_NULL;
    }

  /* special handling for PT_BETWEEN and PT_NOT_BETWEEN */
  if ((op == PT_BETWEEN || op == PT_NOT_BETWEEN)
      && (expr->info.expr.arg2->node_type == PT_EXPR && pt_is_between_range_op (expr->info.expr.arg2->info.expr.op)))
    {
      opd2 = expr->info.expr.arg2->info.expr.arg1;
    }
  else
    {
      opd2 = expr->info.expr.arg2;
    }

  if (opd2 && opd2->node_type == PT_HOST_VAR && opd2->info.host_var.index < parser->host_var_count)
    {
      arg2 = pt_value_to_db (parser, opd2);
      if (!DB_IS_NULL (arg2))
	{
	  opd2 = pt_dbval_to_value (parser, arg2);
	  if (opd2 == NULL)
	    {
	      has_error = true;
	      goto end;
	    }
	  result->info.expr.arg2 = (op == PT_LIKE) ? opd2 : result->info.expr.arg2;
	  host_var_opd2 = (op == PT_LIKE) ? NULL : opd2;
	}
    }

  if (opd2 && opd2->node_type == PT_VALUE)
    {
      arg2 = pt_value_to_db (parser, opd2);
      type2 = opd2->type_enum;
    }
  else
    {
      switch (op)
	{
	case PT_TRIM:
	case PT_LTRIM:
	case PT_RTRIM:
	  {
	    arg2 = NULL;
	  }
	  break;

	case PT_FROM_UNIXTIME:
	  arg2 = NULL;
	  break;

	case PT_LIKE_LOWER_BOUND:
	case PT_LIKE_UPPER_BOUND:
	case PT_TIMESTAMP:
	  /* If an operand2 exists and it's not a value, do not fold. */
	  if (opd2 != NULL)
	    {
	      goto end;
	    }
	  arg2 = NULL;
	  break;

	case PT_INCR:
	case PT_DECR:
	  {
	    PT_NODE *entity = NULL, *spec;
	    PT_NODE *dtype;
	    const char *attr_name;
	    SEMANTIC_CHK_INFO *sc_info = (SEMANTIC_CHK_INFO *) arg;
	    int attrid, shared, error, save;
	    DB_DOMAIN *dom;

	    /* add an argument, oid of instance to do increment */
	    if (opd1 != NULL && opd1->node_type == PT_NAME)
	      {
		opd2 = pt_name (parser, "");
		if (opd2 == NULL)
		  {
		    has_error = true;
		    goto end;
		  }

		dtype = parser_new_node (parser, PT_DATA_TYPE);
		if (dtype == NULL)
		  {
		    has_error = true;
		    goto end;
		  }

		spec = (sc_info != NULL && sc_info->top_node != NULL)
		  ? pt_find_click_counter_spec (parser, sc_info->top_node, opd1) : NULL;
		if (spec != NULL)
		  {
		    entity = spec->info.spec.entity_name;
		  }

		if (entity == NULL || entity->info.name.db_object == NULL)
		  {
		    PT_ERRORf (parser, expr, "Attribute of derived class " "is not permitted in %s()",
			       (op == PT_INCR ? "INCR" : "DECR"));
		    has_error = true;
		    was_error_set = true;
		    goto end;
		  }
		dtype->type_enum = PT_TYPE_OBJECT;
		dtype->info.data_type.entity = entity;
		dtype->info.data_type.virt_type_enum = PT_TYPE_OBJECT;

		opd2->data_type = dtype;
		opd2->type_enum = PT_TYPE_OBJECT;
		opd2->info.name.meta_class = PT_OID_ATTR;
		opd2->info.name.spec_id = opd1->info.name.spec_id;
		opd2->info.name.resolved = pt_append_string (parser, NULL, opd1->info.name.resolved);
		if (opd2->info.name.resolved == NULL)
		  {
		    has_error = true;
		    goto end;
		  }

		attr_name = opd1->info.name.original;
		expr->info.expr.arg2 = opd2;
	      }
	    else if (opd1 != NULL && opd1->node_type == PT_DOT_)
	      {
		PT_NODE *arg2, *arg1 = opd1->info.dot.arg1;

		opd2 = parser_copy_tree_list (parser, arg1);
		if (opd2 == NULL)
		  {
		    has_error = true;
		    goto end;
		  }

		if (opd2->node_type == PT_DOT_)
		  {
		    arg2 = opd2->info.dot.arg2;
		    entity = arg2->data_type->info.data_type.entity;
		  }
		else
		  {
		    entity = opd2->data_type->info.data_type.entity;
		  }

		attr_name = opd1->info.dot.arg2->info.name.original;
		expr->info.expr.arg2 = opd2;
	      }
	    else
	      {
		PT_ERRORf (parser, expr, "Invalid argument in %s()", (op == PT_INCR ? "INCR" : "DECR"));

		has_error = true;
		was_error_set = true;
		goto end;
	      }

	    /* add an argument, id of attribute to do increment */
	    opd3 = parser_new_node (parser, PT_VALUE);
	    if (opd3 == NULL)
	      {
		has_error = true;
		goto end;
	      }

	    /* mq_translate_tree () checks the authorization of the target as UPDATE does, and a view user may lack it on
	     * the base class */
	    AU_SAVE_AND_DISABLE (save);
	    error = sm_att_info (entity->info.name.db_object, attr_name, &attrid, &dom, &shared, 0);
	    AU_RESTORE (save);
	    if (error < 0)
	      {
		has_error = true;
		goto end;
	      }

	    opd3->type_enum = PT_TYPE_INTEGER;
	    opd3->info.value.data_value.i = attrid;
	    expr->info.expr.arg3 = opd3;
	  }

	  [[fallthrough]];
	default:
	  if (op == PT_EQ && expr->info.expr.qualifier == PT_EQ_TORDER)
	    {
	      /* the DECODE equality compares a NULL as a value: a NULL first operand equals only the NULLs of the
	       * second, which a NULL standing for that operand would make it equal to on every row (CBRD-28613), as
	       * the first operand's check above keeps */
	      goto end;
	    }
	  db_make_null (&dummy);
	  arg2 = &dummy;
	  type2 = PT_TYPE_NULL;
	}
    }

  if (prm_get_bool_value (PRM_ID_ORACLE_STYLE_EMPTY_STRING)
      && (op == PT_STRCAT || op == PT_PLUS || op == PT_CONCAT || op == PT_CONCAT_WS || op == PT_REPLACE))
    {
      TP_DOMAIN *domain;

      if (op == PT_REPLACE)
	{
	  opd3 = expr->info.expr.arg3;
	  type3 = (opd3) ? opd3->type_enum : PT_TYPE_NULL;
	}

      /* use the caching variant of this function ! */
      domain = pt_xasl_node_to_domain (parser, expr);

      if (domain
	  && (QSTR_IS_ANY_CHAR_OR_BIT (TP_DOMAIN_TYPE (domain)) || TP_IS_LOB_TYPE (TP_DOMAIN_TYPE (domain))
	      || type1 == PT_TYPE_NULL || type2 == PT_TYPE_NULL))
	{
	  if (opd3)		/* REPLACE */
	    {
	      if (opd3->node_type == PT_VALUE && type3 == PT_TYPE_NULL)
		{
		  /* need to replace the NULL with empty string */
		  int err =
		    db_string_make_empty_typed_string (&opd3->info.value.db_value, DB_TYPE_STRING, DB_DEFAULT_PRECISION,
						       TP_DOMAIN_CODESET (domain), TP_DOMAIN_COLLATION (domain));
		  if (err != NO_ERROR)
		    {
		      has_error = true;
		    }
		  else
		    {
		      result = expr;
		    }
		}
	    }
	  else if (opd1 && opd1->node_type == PT_VALUE && type1 == PT_TYPE_NULL)
	    {
	      /* fold 'null || char_opnd' expr to 'char_opnd' */
	      result = parser_copy_tree (parser, opd2);
	      if (result == NULL)
		{
		  has_error = true;
		}
	    }
	  else if (opd2 && opd2->node_type == PT_VALUE && type2 == PT_TYPE_NULL)
	    {
	      /* fold 'char_opnd || null' expr to 'char_opnd' */
	      result = parser_copy_tree (parser, opd1);
	      if (result == NULL)
		{
		  has_error = true;
		}
	    }

	  goto end;		/* finish folding */
	}
    }

  /* special handling for PT_BETWEEN and PT_NOT_BETWEEN */
  if ((op == PT_BETWEEN || op == PT_NOT_BETWEEN)
      && (expr->info.expr.arg2->node_type == PT_EXPR && pt_is_between_range_op (expr->info.expr.arg2->info.expr.op)))
    {
      opd3 = expr->info.expr.arg2->info.expr.arg2;
    }
  else
    {
      opd3 = expr->info.expr.arg3;
    }

  if (opd3 && opd3->node_type == PT_HOST_VAR && opd3->info.host_var.index < parser->host_var_count)
    {
      arg3 = pt_value_to_db (parser, opd3);
      if (!DB_IS_NULL (arg3))
	{
	  opd3 = pt_dbval_to_value (parser, arg3);
	  if (opd3 == NULL)
	    {
	      has_error = true;
	      goto end;
	    }
	  host_var_opd3 = opd3;
	}
    }

  if (opd3 && opd3->node_type == PT_VALUE)
    {
      arg3 = pt_value_to_db (parser, opd3);
      type3 = opd3->type_enum;
    }
  else
    {
      switch (op)
	{
	case PT_LPAD:
	case PT_RPAD:
	case PT_REPLACE:
	  {
	    arg3 = NULL;
	  }
	  break;
	case PT_LIKE:
	case PT_NOT_LIKE:
	  /* no ESCAPE clause: a NULL value here would be taken as ESCAPE NULL, which escapes with a backslash */
	  arg3 = NULL;
	  type3 = PT_TYPE_NONE;
	  break;

	default:
	  db_make_null (&dummy);
	  arg3 = &dummy;
	  type3 = PT_TYPE_NULL;
	  break;
	}
    }

  /* If the search condition for the CASE op is already determined, optimize the tree and screen out the arguments for
   * a possible call of pt_evaluate_db_val_expr. */
  if ((op == PT_CASE || op == PT_DECODE) && opd3 && opd3->node_type == PT_VALUE)
    {
      if (arg3 && (DB_VALUE_TYPE (arg3) == DB_TYPE_INTEGER && db_get_int (arg3)))
	{
	  opd2 = NULL;
	}
      else
	{
	  opd1 = opd2;
	  arg1 = arg2;
	  opd2 = NULL;
	}

      if (opd1 && opd1->node_type != PT_VALUE)
	{
	  if (expr->info.expr.arg2 == opd1 && PT_IS_EXPR_NODE (opd1)
	      && (opd1->info.expr.op == PT_CASE || opd1->info.expr.op == PT_DECODE))
	    {
	      opd1->info.expr.continued_case = 0;
	    }

	  if (pt_check_same_datatype (parser, expr, opd1))
	    {
	      result = parser_copy_tree_list (parser, opd1);
	      if (result == NULL)
		{
		  has_error = true;
		  goto end;
		}
	    }
	  else
	    {
	      PT_NODE *res;

	      res = parser_new_node (parser, PT_EXPR);
	      if (res == NULL)
		{
		  has_error = true;
		  goto end;
		}

	      res->line_number = opd1->line_number;
	      res->column_number = opd1->column_number;
	      res->info.expr.op = PT_CAST;
	      res->info.expr.arg1 = parser_copy_tree_list (parser, opd1);
	      res->type_enum = expr->type_enum;
	      res->info.expr.location = expr->info.expr.location;
	      res->flag.is_hidden_column = is_hidden_column;
	      PT_EXPR_INFO_SET_FLAG (res, PT_EXPR_INFO_CAST_SHOULD_FOLD);

	      if (pt_is_set_type (expr))
		{
		  PT_NODE *sdt;

		  sdt = parser_new_node (parser, PT_DATA_TYPE);
		  if (sdt == NULL)
		    {
		      parser_free_tree (parser, res);
		      has_error = true;
		      goto end;
		    }
		  res->data_type = parser_copy_tree_list (parser, expr->data_type);
		  sdt->type_enum = expr->type_enum;
		  sdt->data_type = parser_copy_tree_list (parser, expr->data_type);
		  res->info.expr.cast_type = sdt;
		}
	      else if (PT_IS_PARAMETERIZED_TYPE (expr->type_enum))
		{
		  res->data_type = parser_copy_tree_list (parser, expr->data_type);
		  res->info.expr.cast_type = parser_copy_tree_list (parser, expr->data_type);
		  res->info.expr.cast_type->type_enum = expr->type_enum;
		}
	      else
		{
		  PT_NODE *dt;

		  dt = parser_new_node (parser, PT_DATA_TYPE);
		  if (dt == NULL)
		    {
		      parser_free_tree (parser, res);
		      has_error = true;
		      goto end;
		    }
		  dt->type_enum = expr->type_enum;
		  res->info.expr.cast_type = dt;
		}

	      result = res;
	    }
	}

      opd3 = NULL;
    }

  /* If the op is AND or OR and one argument is a true/false/NULL and the other is a logical expression, optimize the
   * tree so that one of the arguments replaces the node.  */
  if (opd1 && opd2
      && ((opd1->type_enum == PT_TYPE_LOGICAL || opd1->type_enum == PT_TYPE_NULL || opd1->type_enum == PT_TYPE_MAYBE)
	  && (opd2->type_enum == PT_TYPE_LOGICAL || opd2->type_enum == PT_TYPE_NULL
	      || opd2->type_enum == PT_TYPE_MAYBE))
      && ((opd1->node_type == PT_VALUE && opd2->node_type != PT_VALUE)
	  || (opd2->node_type == PT_VALUE && opd1->node_type != PT_VALUE)) && (op == PT_AND || op == PT_OR))
    {
      PT_NODE *val;
      PT_NODE *other;
      DB_VALUE *db_value;

      if (opd1->node_type == PT_VALUE)
	{
	  val = opd1;
	  other = opd2;
	}
      else
	{
	  val = opd2;
	  other = opd1;
	}

      db_value = pt_value_to_db (parser, val);
      if (db_value && DB_VALUE_TYPE (db_value) == DB_TYPE_NULL
	  && !PT_EXPR_INFO_IS_FLAGED (expr, PT_EXPR_INFO_CNF_DONE | PT_EXPR_INFO_FILTER_TERM))
	{
	  /* NULL AND x is FALSE when x is, and NULL OR x is UNKNOWN when x is FALSE: only on the AND/OR spine of a
	   * search condition (pt_mark_filter_terms (), and pt_cnf () marks its terms CNF_DONE), where UNKNOWN rejects
	   * the row as FALSE does, takes NULL for the AND and the other operand for the OR.  Under IS, NOT, XOR, CAST or
	   * CASE the node stays, and the grammar reads its NULL operand back from a stored definition */
	  goto end;
	}

      if (op == PT_AND)
	{
	  if (db_value && DB_VALUE_TYPE (db_value) == DB_TYPE_NULL)
	    {
	      result = val;
	    }
	  else if (db_value && db_get_int (db_value) == 1)
	    {
	      result = other;
	    }
	  else
	    {
	      result = val;
	    }
	}
      else
	{			/* op == PT_OR */
	  if (db_value && DB_VALUE_TYPE (db_value) == DB_TYPE_NULL)
	    {
	      result = other;
	    }
	  else if (db_value && db_get_int (db_value) == 1)
	    {
	      result = val;
	    }
	  else
	    {
	      result = other;
	    }
	}

      result = parser_copy_tree_list (parser, result);
      if (result == NULL)
	{
	  has_error = true;
	  goto end;
	}
    }
  else if (opd1 && pt_is_null_fold_operand (expr, opd1) && pt_is_range_expression (op)
	   && opd2 && PT_IS_QUERY_NODE_TYPE (opd2->node_type))
    {
      /* NULL <quantified comparison> (subquery) depends on the subquery result: when the subquery returns no row it
       * is TRUE for ALL and NOT IN and FALSE for SOME and IN, otherwise it is UNKNOWN. Leave it to run time. */
      goto end;
    }
  else if (opd1
	   && ((opd1->node_type == PT_VALUE
		&& (op != PT_CAST || PT_EXPR_INFO_IS_FLAGED (expr, PT_EXPR_INFO_CAST_SHOULD_FOLD))
		&& (!opd2 || opd2->node_type == PT_VALUE) && (!opd3 || opd3->node_type == PT_VALUE))
	       || (pt_is_null_fold_operand (expr, opd1)
		   && op != PT_CASE && op != PT_TO_CHAR && op != PT_TO_NUMBER && op != PT_TO_DATE && op != PT_TO_TIME
		   && op != PT_TO_TIMESTAMP && op != PT_TO_DATETIME && op != PT_NULLIF && op != PT_COALESCE
		   && op != PT_NVL && op != PT_NVL2 && op != PT_DECODE && op != PT_IFNULL && op != PT_TO_DATETIME_TZ
		   && op != PT_TO_TIMESTAMP_TZ
		   /* x IS UNKNOWN depends on x, so IS folds only when both operands are values */
		   && op != PT_IS && op != PT_IS_NOT
		   /* CAST (NULL AS type) is kept as a typed NULL, the same as a CAST of any other value */
		   && (op != PT_CAST || PT_EXPR_INFO_IS_FLAGED (expr, PT_EXPR_INFO_CAST_SHOULD_FOLD)))
	       || (opd2 && pt_is_null_fold_operand (expr, opd2)
		   && op != PT_CASE && op != PT_TO_CHAR && op != PT_TO_NUMBER && op != PT_TO_DATE && op != PT_TO_TIME
		   && op != PT_TO_TIMESTAMP && op != PT_TO_DATETIME && op != PT_BETWEEN && op != PT_NOT_BETWEEN
		   && op != PT_SYS_CONNECT_BY_PATH && op != PT_NULLIF && op != PT_COALESCE && op != PT_NVL
		   && op != PT_NVL2 && op != PT_DECODE && op != PT_IFNULL && op != PT_IF
		   && (op != PT_RANGE || !opd2->or_next) && op != PT_TO_DATETIME_TZ && op != PT_TO_TIMESTAMP_TZ
		   && op != PT_IS && op != PT_IS_NOT)
	       || (opd3 && pt_is_null_fold_operand (expr, opd3)
		   && op != PT_BETWEEN && op != PT_NOT_BETWEEN && op != PT_NVL2 && op != PT_IF)
	       || (opd2 && opd3 && op == PT_IF && (opd2->type_enum == PT_TYPE_NA || opd2->type_enum == PT_TYPE_NULL)
		   && (opd3->type_enum == PT_TYPE_NA || opd3->type_enum == PT_TYPE_NULL))
	       /* width_bucket special case */
	       || (op == PT_WIDTH_BUCKET && pt_is_const_foldable_width_bucket (parser, expr))))
    {
      PT_MISC_TYPE qualifier = (PT_MISC_TYPE) 0;
      TP_DOMAIN *domain;

      if (op == PT_TRIM || op == PT_EXTRACT || op == PT_SUBSTRING || op == PT_EQ)
	{
	  qualifier = expr->info.expr.qualifier;
	}

      /* use the caching variant of this function ! */
      domain = pt_xasl_node_to_domain (parser, expr);

      /* check to see if we received an error getting the domain */
      if (pt_has_error (parser))
	{
	  if (result)
	    {
	      if (result != expr)
		{
		  parser_free_tree (parser, result);
		}
	    }

	  has_error = true;
	  was_error_set = true;
	  goto end;
	}

      if (!pt_check_const_fold_op_w_args (op, arg1, arg2, arg3, domain)
	  || pt_limit_sum_overflows (expr, arg1, arg2, domain))
	{
	  goto end;
	}

      if (pt_evaluate_db_value_expr (parser, expr, op, arg1, arg2, arg3, &dbval_res, domain, opd1, opd2, opd3,
				     qualifier))
	{
	  if (er_errid () == ER_OUT_OF_VIRTUAL_MEMORY)
	    {
	      /* a comparison of JSON values that found no memory has no other way to say so: its result is no value */
	      has_error = true;
	      goto end;
	    }
	  if ((op == PT_LIKE_LOWER_BOUND || op == PT_LIKE_UPPER_BOUND) && !DB_IS_NULL (&dbval_res)
	      && QSTR_IS_ANY_CHAR_OR_BIT (DB_VALUE_DOMAIN_TYPE (&dbval_res)) && dbval_res.data.ch.info.is_max_string)
	    {
	      /* the bound of a pattern with no fixed prefix is the largest string of the domain (db_value_domain_max ()),
	       * which only this process holds: as a value it reaches the server as the empty string, which no row
	       * precedes, and the LIKE range loses every row (CBRD-28566). The server computes the bound instead */
	      goto end;
	    }
	  result = pt_dbval_to_value (parser, &dbval_res);
	  if (result && (op == PT_CASE || op == PT_DECODE) && expr->info.expr.continued_case)
	    {
	      /* an arm that continues the one before it prints as a fragment of that arm (" when ... else ..."), which
	       * the value takes the place of: keep its text as a whole CASE or DECODE (CBRD-28562) */
	      expr->info.expr.continued_case = 0;
	      result->expr_before_const_folding = pt_print_bytes (parser, expr);
	      expr->info.expr.continued_case = 1;
	    }
	  else if (result)
	    {
	      result->expr_before_const_folding = pt_print_bytes (parser, expr);
	    }
	  if (result && result->data_type == NULL && result->type_enum != PT_TYPE_NULL)
	    {
	      /* data_type may be needed later... e.g. in CTEs */
	      result->data_type = parser_copy_tree_list (parser, expr->data_type);
	    }
	  if (result && expr->or_next && result != expr)
	    {
	      PT_NODE *other;
	      DB_VALUE *db_value;

	      /* i.e., op == PT_OR */
	      db_value = pt_value_to_db (parser, result);	/* opd1 */
	      other = expr->or_next;	/* opd2 */
	      if (db_value && DB_VALUE_TYPE (db_value) == DB_TYPE_NULL)
		{
		  result = other;
		}
	      else if (db_value && DB_VALUE_TYPE (db_value) == DB_TYPE_INTEGER && db_get_int (db_value) == 1)
		{
		  parser_free_tree (parser, result->or_next);
		  result->or_next = NULL;
		}
	      else
		{
		  result = other;
		}

	      result = parser_copy_tree_list (parser, result);
	      if (result == NULL)
		{
		  pr_clear_value (&dbval_res);
		  has_error = true;
		  goto end;
		}
	    }
	}
    }
  else if (result_type == PT_TYPE_LOGICAL)
    {
      /* We'll check to see if the expression is always true or false due to type boundary overflows */
      if (opd1 && opd1->node_type == PT_VALUE && opd2 && opd2->node_type == PT_VALUE)
	{
	  result = pt_compare_bounds_to_value (parser, expr, op, opd1->type_enum, arg2, type2);
	}

      if (result && expr->or_next && result != expr)
	{
	  PT_NODE *other;
	  DB_VALUE *db_value;

	  /* i.e., op == PT_OR */
	  db_value = pt_value_to_db (parser, result);	/* opd1 */
	  other = result->or_next;	/* opd2 */
	  if (db_value && DB_VALUE_TYPE (db_value) == DB_TYPE_NULL)
	    {
	      result = other;
	    }
	  else if (db_value && DB_VALUE_TYPE (db_value) == DB_TYPE_INTEGER && db_get_int (db_value) == 1)
	    {
	      parser_free_tree (parser, result->or_next);
	      result->or_next = NULL;
	    }
	  else
	    {
	      result = other;
	    }

	  result = parser_copy_tree_list (parser, result);
	}

#if 0
      /* We tried to fold trivial expressions which is always true: e.g, inst_num() > 0
       * This looks like a nice optimization but it causes defects with rewrite optimization of limit clause.
       * Once we fold a rewritten predicate here, limit clause might be bound with an incorrect hostvar.
       * Please note that limit clause and rewritten predicates works independently.
       * The optimization cannot be applied until we change the design of limit evaluation.
       */
      if (opd1 && opd1->node_type == PT_EXPR && opd2 && opd2->node_type == PT_VALUE
	  && (opd1->info.expr.op == PT_INST_NUM || opd1->info.expr.op == PT_ORDERBY_NUM)
	  && (opd2->type_enum == PT_TYPE_INTEGER || opd2->type_enum == PT_TYPE_BIGINT))
	{
	  DB_BIGINT rvalue;

	  if (opd2->type_enum == PT_TYPE_INTEGER)
	    {
	      rvalue = opd2->info.value.data_value.i;
	    }
	  else if (opd2->type_enum == PT_TYPE_BIGINT)
	    {
	      rvalue = opd2->info.value.data_value.bigint;
	    }
	  else
	    {
	      assert (0);
	      rvalue = 0;
	    }

	  if ((op == PT_GT && rvalue <= 0) || (op == PT_GE && rvalue <= 1))
	    {
	      /* always true */
	      db_make_int (&dbval_res, 1);
	      result = pt_dbval_to_value (parser, &dbval_res);
	    }
	}
#endif

      if (result == NULL)
	{
	  has_error = true;
	  goto end;
	}
    }

end:
  pr_clear_value (&dbval_res);
  parser->flag.set_host_var = save_set_host_var;

  /* the values made above for host variables that the tree did not take */
  parser_free_tree (parser, host_var_opd1);
  parser_free_tree (parser, host_var_opd2);
  parser_free_tree (parser, host_var_opd3);

  if (has_error)
    {
      if (!was_error_set)
	{
	  PT_ERRORc (parser, expr, er_msg ());
	}

      expr->next = expr_next;
      return expr;
    }

  if (result)
    {
      result->line_number = line;
      result->column_number = column;
      result->alias_print = alias_print;
      result->flag.is_hidden_column = is_hidden_column;
      result->flag.is_value_query = expr->flag.is_value_query;

      if (result != expr)
	{
	  if (alias_print == NULL || (PT_IS_VALUE_NODE (result) && !result->info.value.text))
	    {
	      /* print expr to alias_print: an arm that continues the one before it prints whole, as for
	       * expr_before_const_folding above, since the value prints as this text (CBRD-28562) */
	      expr->alias_print = NULL;
	      if ((op == PT_CASE || op == PT_DECODE) && expr->info.expr.continued_case)
		{
		  expr->info.expr.continued_case = 0;
		  PT_NODE_PRINT_TO_ALIAS (parser, expr, PT_CONVERT_RANGE | PT_PRINT_NO_SPECIFIED_USER_NAME);
		  expr->info.expr.continued_case = 1;
		}
	      else
		{
		  PT_NODE_PRINT_TO_ALIAS (parser, expr, PT_CONVERT_RANGE | PT_PRINT_NO_SPECIFIED_USER_NAME);
		}
	    }
	  if (alias_print == NULL)
	    {
	      alias_print = expr->alias_print;
	    }
	  if (result->alias_print == NULL && expr->flag.is_alias_enabled_expr)
	    {
	      result->alias_print = pt_append_string (parser, NULL, alias_print);
	    }
	  /* the value prints as the expression it was folded from, which a stored text (a view spec) keeps. A subquery
	   * folded to an empty one is printed as a NULL value (pt_to_false_subquery ()), which reads back as NULL, not as
	   * the empty set: "x IN null" cannot be parsed, and "NOT EXISTS null" would be false. Such a value prints as
	   * itself when it prints as it reads back, a logical value or NULL. Another value keeps the text: a scalar
	   * subquery reads back as NULL there too, and a DOUBLE printed as itself loses its last digits. */
	  if (PT_IS_VALUE_NODE (result) && !result->info.value.text
	      && !(pt_has_false_subquery_operand (expr)
		   && (result_type == PT_TYPE_LOGICAL || result->type_enum == PT_TYPE_NULL)))
	    {
	      result->info.value.text = pt_append_string (parser, NULL, expr->alias_print);
	    }
	  if (PT_IS_VALUE_NODE (result))
	    {
	      result->info.value.is_collate_allowed = true;
	    }
	  parser_free_tree (parser, expr);
	}

      result->next = expr_next;

      if (result->type_enum != PT_TYPE_NA && result->type_enum != PT_TYPE_NULL)
	{
	  result->type_enum = result_type;
	}

      if (result->node_type == PT_EXPR)
	{
	  result->info.expr.location = location;
	  if (paren_type)
	    {
	      /* the expression left by constant folding takes over the parentheses of the one it replaces */
	      result->info.expr.paren_type = paren_type;
	    }
	}
      else if (result->node_type == PT_VALUE)
	{
	  result->info.value.location = location;
	}

      return result;
    }
  else
    {
      expr->next = expr_next;
      return expr;
    }
}

/*
 * pt_evaluate_function_w_args () - evaluate the function to a DB_VALUE
 *   return: 1, if successful,
 *           0, if not successful.
 *   parser(in): parser global context info for reentrancy
 *   fcode(in): function code
 *   args(in): array of arguments' values
 *   num_args(in): number of arguments
 *   result(out): result value of function (if evaluated)
 */
int
pt_evaluate_function_w_args (PARSER_CONTEXT * parser, FUNC_CODE fcode, DB_VALUE * args[], const int num_args,
			     DB_VALUE * result)
{
  int error = NO_ERROR, i;

  assert (parser != NULL);
  assert (result != NULL);

  if (!result)
    {
      return 0;
    }

  /* init array vars */
  for (i = 0; i < num_args; i++)
    {
      assert (args[i] != NULL);
    }

  switch (fcode)
    {
    case F_INSERT_SUBSTRING:
      error = db_string_insert_substring (args[0], args[1], args[2], args[3], result);
      if (error != NO_ERROR)
	{
	  return 0;
	}
      break;

    case F_ELT:
      error = db_string_elt (result, args, num_args);
      if (error != NO_ERROR)
	{
	  return 0;
	}
      break;

    case F_JSON_ARRAY:
      error = db_evaluate_json_array (result, args, num_args);
      break;

    case F_JSON_ARRAY_APPEND:
      error = db_evaluate_json_array_append (result, args, num_args);
      break;

    case F_JSON_ARRAY_INSERT:
      error = db_evaluate_json_array_insert (result, args, num_args);
      break;

    case F_JSON_CONTAINS:
      error = db_evaluate_json_contains (result, args, num_args);
      break;

    case F_JSON_CONTAINS_PATH:
      error = db_evaluate_json_contains_path (result, args, num_args);
      break;

    case F_JSON_DEPTH:
      error = db_evaluate_json_depth (result, args, num_args);
      break;

    case F_JSON_EXTRACT:
      error = db_evaluate_json_extract (result, args, num_args);
      break;

    case F_JSON_GET_ALL_PATHS:
      error = db_evaluate_json_get_all_paths (result, args, num_args);
      break;

    case F_JSON_INSERT:
      error = db_evaluate_json_insert (result, args, num_args);
      break;

    case F_JSON_KEYS:
      error = db_evaluate_json_keys (result, args, num_args);
      break;

    case F_JSON_LENGTH:
      error = db_evaluate_json_length (result, args, num_args);
      break;

    case F_JSON_MERGE:
      error = db_evaluate_json_merge_preserve (result, args, num_args);
      break;

    case F_JSON_MERGE_PATCH:
      error = db_evaluate_json_merge_patch (result, args, num_args);
      break;

    case F_JSON_OBJECT:
      error = db_evaluate_json_object (result, args, num_args);
      break;

    case F_JSON_PRETTY:
      error = db_evaluate_json_pretty (result, args, num_args);
      break;

    case F_JSON_QUOTE:
      error = db_evaluate_json_quote (result, args, num_args);
      break;

    case F_JSON_REPLACE:
      error = db_evaluate_json_replace (result, args, num_args);
      break;

    case F_JSON_REMOVE:
      error = db_evaluate_json_remove (result, args, num_args);
      break;

    case F_JSON_SEARCH:
      error = db_evaluate_json_search (result, args, num_args);
      break;

    case F_JSON_SET:
      error = db_evaluate_json_set (result, args, num_args);
      break;

    case F_JSON_TYPE:
      error = db_evaluate_json_type_dbval (result, args, num_args);
      break;

    case F_JSON_UNQUOTE:
      error = db_evaluate_json_unquote (result, args, num_args);
      break;

    case F_JSON_VALID:
      error = db_evaluate_json_valid (result, args, num_args);
      break;

    case F_REGEXP_COUNT:
      error = db_string_regexp_count (result, args, num_args, NULL);
      break;

    case F_REGEXP_INSTR:
      error = db_string_regexp_instr (result, args, num_args, NULL);
      break;

    case F_REGEXP_LIKE:
      error = db_string_regexp_like (result, args, num_args, NULL);
      break;

    case F_REGEXP_REPLACE:
      error = db_string_regexp_replace (result, args, num_args, NULL);
      break;

    case F_REGEXP_SUBSTR:
      error = db_string_regexp_substr (result, args, num_args, NULL);
      break;

    default:
      /* a supported function doesn't have const folding code */
      assert (false);
      break;
    }

  if (error != NO_ERROR)
    {
      PT_ERRORc (parser, NULL, er_msg ());
      return 0;
    }

  return 1;
}

/*
 * pt_fold_const_function () - evaluate constant function
 *   return: the evaluated expression, if successful,
 *           unchanged function, if not successful.
 *   parser(in): parser global context info for reentrancy
 *   func(in): a parse tree representation of a possibly constant function
 */
static PT_NODE *
pt_fold_const_function (PARSER_CONTEXT * parser, PT_NODE * func)
{
  PT_TYPE_ENUM result_type = PT_TYPE_NONE;
  PT_NODE *result = NULL;
  DB_VALUE dbval_res;
  PT_NODE *func_next;
  int line = 0, column = 0;
  short location;
  const char *alias_print = NULL;

  if (func == NULL)
    {
      return func;
    }

  if (func->node_type != PT_FUNCTION)
    {
      return func;
    }

  /* FUNCTION type set consisting of all constant values is changed to VALUE type set
     e.g.) (col1,1) in (..) and col1=1 -> qo_reduce_equality_terms() -> function type (1,1) -> value type (1,1) */
  if (pt_is_set_type (func) && func->info.function.function_type == F_SEQUENCE)
    {
      PT_NODE *func_arg = func->info.function.arg_list;
      bool is_const_multi_col = true;

      for ( /* none */ ; func_arg; func_arg = func_arg->next)
	{
	  if (func_arg && func_arg->node_type != PT_VALUE)
	    {
	      is_const_multi_col = false;
	      break;
	    }
	}
      if (is_const_multi_col)
	{
	  func->node_type = PT_VALUE;
	  func_arg = func->info.function.arg_list;
	  memset (&(func->info), 0, sizeof (func->info));
	  func->info.value.data_value.set = func_arg;
	  func->type_enum = PT_TYPE_SEQUENCE;
	}
    }

  if (func->flag.do_not_fold)
    {
      return func;
    }

  if (func->info.function.function_type == PT_COUNT)
    {
      parser_node *arg_list = func->info.function.arg_list;
      /* do special constant folding; COUNT(1), COUNT(?), COUNT(:x), ... -> COUNT(*) */
      if (pt_is_const (arg_list) && !PT_IS_NULL_NODE (arg_list))
	{
	  PT_MISC_TYPE all_or_distinct;
	  all_or_distinct = func->info.function.all_or_distinct;
	  if (func->info.function.function_type == PT_COUNT && all_or_distinct != PT_DISTINCT)
	    {
	      func->info.function.function_type = PT_COUNT_STAR;
	      parser_free_tree (parser, arg_list);
	      func->info.function.arg_list = NULL;
	    }
	}
    }

  /* only functions wrapped with expressions are supported */
  if (!pt_is_expr_wrapped_function (parser, func))
    {
      return func;
    }

  /* PT_FUNCTION doesn't have location attribute as PT_EXPR does temporary set location to 0 ( WHERE clause) */
  location = 0;

  db_make_null (&dbval_res);

  line = func->line_number;
  column = func->column_number;
  alias_print = func->alias_print;
  func_next = func->next;
  func->next = NULL;
  result_type = func->type_enum;
  result = func;

  if (pt_evaluate_function (parser, func, &dbval_res) == NO_ERROR)
    {
      PT_NODE *value = pt_dbval_to_value (parser, &dbval_res);
      if (value != NULL)
	{
	  result = value;
	}
    }

  pr_clear_value (&dbval_res);

  if (result)
    {
      if (result != func)
	{
	  if (alias_print == NULL || (PT_IS_VALUE_NODE (result) && !result->info.value.text))
	    {
	      func->alias_print = NULL;
	      PT_NODE_PRINT_TO_ALIAS (parser, func, PT_CONVERT_RANGE | PT_PRINT_NO_SPECIFIED_USER_NAME);
	    }
	  if (PT_IS_VALUE_NODE (result) && !result->info.value.text)
	    {
	      result->info.value.text = func->alias_print;
	    }
	  if (alias_print == NULL && func->flag.is_alias_enabled_expr)
	    {
	      alias_print = func->alias_print;
	    }

	  if (PT_IS_VALUE_NODE (result))
	    {
	      result->info.value.is_collate_allowed = true;
	    }

	  parser_free_tree (parser, func);
	}

      /* restore saved func attributes */
      result->next = func_next;

      if (result->type_enum != PT_TYPE_NA && result->type_enum != PT_TYPE_NULL)
	{
	  result->type_enum = result_type;
	}

      result->line_number = line;
      result->column_number = column;
      result->alias_print = alias_print;
      if (result->node_type == PT_VALUE)
	{
	  /* temporary set location to a 0 the location will be updated after const folding at the upper level : the
	   * parent node is a PT_EXPR node with a PT_FUNCTION_HOLDER operator type */
	  result->info.value.location = location;
	}
    }

  return result;
}				/* pt_fold_const_function() */

/*
 * pt_evaluate_function () - evaluate constant function
 *   return: NO_ERROR, if evaluation successfull,
 *	     an error code, if unsuccessful
 *   parser(in): parser global context info for reentrancy
 *   func(in): a parse tree representation of a possibly constant function
 *   dbval_res(in/out): the result DB_VALUE of evaluation
 *
 * pt_evaluate_function_holder gathers the arguments and calls the function the same way for a DEFAULT tree, where
 * an argument need not be a literal: keep the two in step.
 */
int
pt_evaluate_function (PARSER_CONTEXT * parser, PT_NODE * func, DB_VALUE * dbval_res)
{
  PT_NODE *operand;
  DB_VALUE dummy, **arg_array;
  FUNC_CODE fcode;
  int error = NO_ERROR, i;
  int num_args = 0;
  bool all_args_const = false;

  /* init array variables */
  arg_array = NULL;

  if (func == NULL)
    {
      return ER_FAILED;
    }

  if (func->node_type != PT_FUNCTION)
    {
      return ER_FAILED;
    }

  fcode = func->info.function.function_type;
  /* only functions wrapped with expressions are supported */
  if (!pt_is_expr_wrapped_function (parser, func))
    {
      return ER_FAILED;
    }

  db_make_null (dbval_res);

  /* count function's arguments */
  operand = func->info.function.arg_list;
  num_args = 0;
  while (operand)
    {
      ++num_args;
      operand = operand->next;
    }

  if (num_args != 0)
    {
      arg_array = (DB_VALUE **) calloc (num_args, sizeof (DB_VALUE *));
      if (arg_array == NULL)
	{
	  goto end;
	}
    }

  /* convert all operands to DB_VALUE arguments */
  /* for some functions this may not be necessary : you need to break from this loop and solve them at next steps */
  all_args_const = true;
  operand = func->info.function.arg_list;
  for (i = 0; i < num_args; i++)
    {
      if (operand != NULL && operand->node_type == PT_VALUE)
	{
	  DB_VALUE *arg = NULL;

	  arg = pt_value_to_db (parser, operand);
	  if (arg == NULL)
	    {
	      all_args_const = false;
	      break;
	    }
	  else
	    {
	      arg_array[i] = arg;
	    }
	}
      else
	{
	  db_make_null (&dummy);
	  arg_array[i] = &dummy;
	  all_args_const = false;
	  break;
	}
      operand = operand->next;
    }

  if (all_args_const && i == num_args)
    {
      TP_DOMAIN *domain;

      /* use the caching variant of this function ! */
      domain = pt_xasl_node_to_domain (parser, func);

      /* check if we received an error getting the domain */
      if (pt_has_error (parser))
	{
	  pr_clear_value (dbval_res);
	  error = ER_FAILED;
	  goto end;
	}

      if (pt_evaluate_function_w_args (parser, fcode, arg_array, num_args, dbval_res) != 1)
	{
	  error = ER_FAILED;
	  goto end;
	}
    }
  else
    {
      error = ER_FAILED;
    }
end:
  if (arg_array != NULL)
    {
      free_and_init (arg_array);
    }

  return error;
}

/*
 * pt_eval_type_outside_query_pre () - pt_eval_type_pre () that leaves a subquery as it is
 *
 * Note: a subquery is typed with its own statement.  Typed again from the rewrite of the query holding it, it may
 *	 be in the middle of its own rewrite: qo_reduce_equality_terms () moves the ON condition of a join into the
 *	 WHERE for a while, and pt_where_type () would read a false ON term there as a false WHERE.
 */
static PT_NODE *
pt_eval_type_outside_query_pre (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  if (PT_IS_QUERY (node))
    {
      *continue_walk = PT_LIST_WALK;
      return node;
    }
  return pt_eval_type_pre (parser, node, arg, continue_walk);
}

/*
 * pt_eval_type_outside_query () - pt_eval_type () that leaves a subquery as it is; the walk calls the post of a node
 *				    whose pre stopped there
 */
static PT_NODE *
pt_eval_type_outside_query (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  if (PT_IS_QUERY (node))
    {
      return node;
    }
  return pt_eval_type (parser, node, arg, continue_walk);
}

/*
 * pt_fold_constants_outside_query_pre () - pt_fold_constants_pre () that leaves a subquery as it is
 */
static PT_NODE *
pt_fold_constants_outside_query_pre (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  if (PT_IS_QUERY (node))
    {
      *continue_walk = PT_LIST_WALK;
      return node;
    }
  /* pt_fold_constants_pre () does not reset what the pre of a subquery left */
  *continue_walk = PT_CONTINUE_WALK;
  return pt_fold_constants_pre (parser, node, arg, continue_walk);
}

/*
 * pt_fold_constants_outside_query_post () - pt_fold_constants_post () that leaves a subquery as it is
 */
static PT_NODE *
pt_fold_constants_outside_query_post (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  if (PT_IS_QUERY (node))
    {
      return node;
    }
  return pt_fold_constants_post (parser, node, arg, continue_walk);
}

/*
 * pt_semantic_type_term_in_place () - pt_semantic_type_in_place () of a search condition term in the middle of a
 *					rewrite: the subqueries it holds are left as they are
 *   return: NO_ERROR or ER_FAILED
 *   parser(in):
 *   tree(in/out): replaced with the resulting tree; kept if the result is NULL
 *   sc_info_ptr(in):
 */
int
pt_semantic_type_term_in_place (PARSER_CONTEXT * parser, PT_NODE ** tree, SEMANTIC_CHK_INFO * sc_info_ptr)
{
  PT_NODE *result, *spec_list = NULL;

  if (pt_has_error (parser))
    {
      return ER_FAILED;
    }
  sc_info_ptr->has_dblink = false;

  result = parser_walk_tree (parser, *tree, pt_eval_type_outside_query_pre, sc_info_ptr, pt_eval_type_outside_query,
			     sc_info_ptr);
  if (result == NULL)
    {
      return ER_FAILED;
    }
  *tree = result;
  if (pt_has_error (parser))
    {
      return ER_FAILED;
    }

  if (!parser->flag.is_parsing_static_sql && !parser->flag.is_verifying_static_sql_text)
    {
      result = parser_walk_tree (parser, *tree, pt_fold_constants_outside_query_pre, &spec_list,
				 pt_fold_constants_outside_query_post, sc_info_ptr);
      /* the specs pt_fold_constants_pre () copied (see pt_semantic_type_in_place ()) */
      parser_free_tree_with_specs (parser, spec_list);
      if (result == NULL)
	{
	  return ER_FAILED;
	}
      *tree = result;
      if (pt_has_error (parser))
	{
	  return ER_FAILED;
	}
    }

  return NO_ERROR;
}

/*
 * pt_semantic_type_in_place () - pt_semantic_type () that keeps *tree pointing to the resulting tree even on error
 *   return: NO_ERROR or ER_FAILED
 *   parser(in):
 *   tree(in/out): replaced with the resulting tree, which may differ from the input tree; kept if the result is NULL
 *   sc_info_ptr(in):
 *
 * Note: pt_semantic_type () returns NULL on error, so a caller cannot get the node that replaced (and freed) the input
 *       tree during type checking or constant folding.
 */
int
pt_semantic_type_in_place (PARSER_CONTEXT * parser, PT_NODE ** tree, SEMANTIC_CHK_INFO * sc_info_ptr)
{
  PT_NODE *spec = NULL;
  PT_NODE *result = NULL;
  SEMANTIC_CHK_INFO sc_info = { *tree, NULL, 0, 0, 0, false, false, false };

  if (pt_has_error (parser))
    {
      return ER_FAILED;
    }
  if (sc_info_ptr == NULL)
    {
      sc_info_ptr = &sc_info;
    }

  sc_info_ptr->has_dblink = false;

  if (*tree)
    {
      switch ((*tree)->node_type)
	{
	case PT_DELETE:
	  spec = (*tree)->info.delete_.spec;
	  break;
	case PT_INSERT:
	  spec = (*tree)->info.insert.spec;
	  break;
	case PT_UPDATE:
	  spec = (*tree)->info.update.spec;
	  break;
	default:
	  break;
	}
    }

  if (spec && spec->info.spec.remote_server_name)
    {
      sc_info_ptr->has_dblink = true;
    }

  /* do type checking */
  result = parser_walk_tree (parser, *tree, pt_eval_type_pre, sc_info_ptr, pt_eval_type, sc_info_ptr);
  if (result == NULL)
    {
      return ER_FAILED;
    }
  *tree = result;
  if (pt_has_error (parser))
    {
      return ER_FAILED;
    }

  /* Parsing static sql is only for semantic check. Any kind of execution should be avoided. Its edited text is
   * compiled again only to make sure that it can be parsed and resolved again (see make_static_sql_text ()) */
  if (!parser->flag.is_parsing_static_sql && !parser->flag.is_verifying_static_sql_text)
    {
      PT_NODE *spec_list = NULL;
      PT_NODE *top_node = sc_info_ptr->top_node;

      if (PT_IS_QUERY (*tree))
	{
	  /* pt_fold_union () may have freed the set operation that the top node is or refers to */
	  sc_info_ptr->top_node = *tree;
	}
      /* do constant folding */
      result = parser_walk_tree (parser, *tree, pt_fold_constants_pre, &spec_list, pt_fold_constants_post, sc_info_ptr);
      sc_info_ptr->top_node = top_node;
      /* CBRD-27976: the walk copied the entity specs it met, for the NOT NULL check of a LIKE pattern. A copy keeps the
       * id of its spec, so no name holds the address of the copy as its id, and the copy goes back whole */
      parser_free_tree_with_specs (parser, spec_list);
      if (result == NULL)
	{
	  return ER_FAILED;
	}
      *tree = result;
      if (pt_has_error (parser))
	{
	  return ER_FAILED;
	}
    }

  return NO_ERROR;
}

/*
 * pt_semantic_type () - sets data types for all expressions in a parse tree
 * 			 and evaluates constant sub expressions
 *   return:
 *   parser(in):
 *   tree(in/out):
 *   sc_info_ptr(in):
 */

PT_NODE *
pt_semantic_type (PARSER_CONTEXT * parser, PT_NODE * tree, SEMANTIC_CHK_INFO * sc_info_ptr)
{
  if (pt_semantic_type_in_place (parser, &tree, sc_info_ptr) != NO_ERROR)
    {
      return NULL;
    }

  return tree;
}


/*
 * pt_class_name () - return the class name of a data_type node
 *   return:
 *   type(in): a data_type node
 */
static const char *
pt_class_name (const PT_NODE * type)
{
  if (!type || type->node_type != PT_DATA_TYPE || !type->info.data_type.entity
      || type->info.data_type.entity->node_type != PT_NAME)
    {
      return NULL;
    }
  else
    {
      return type->info.data_type.entity->info.name.original;
    }
}

/*
 * pt_set_default_data_type () -
 *   return:
 *   parser(in):
 *   type(in):
 *   dtp(in):
 */
static int
pt_set_default_data_type (PARSER_CONTEXT * parser, PT_TYPE_ENUM type, PT_NODE ** dtp)
{
  PT_NODE *dt;
  int error = NO_ERROR;

  dt = parser_new_node (parser, PT_DATA_TYPE);
  if (dt == NULL)
    {
      return ER_GENERIC_ERROR;
    }

  dt->type_enum = type;
  switch (type)
    {
    case PT_TYPE_CHAR:
    case PT_TYPE_VARCHAR:
    case PT_TYPE_CLOB:
      dt->info.data_type.precision = TP_FLOATING_PRECISION_VALUE;
      dt->info.data_type.units = (int) LANG_SYS_CODESET;
      dt->info.data_type.collation_id = LANG_SYS_COLLATION;
      break;

    case PT_TYPE_BIT:
    case PT_TYPE_VARBIT:
    case PT_TYPE_BLOB:
      dt->info.data_type.precision = TP_FLOATING_PRECISION_VALUE;
      dt->info.data_type.units = INTL_CODESET_RAW_BITS;
      break;

    case PT_TYPE_NUMERIC:
      dt->info.data_type.precision = TP_FLOATING_PRECISION_VALUE;
      /*
       * FIX ME!! Is it the case that this will always happen in
       * zero-scale context?  That's certainly the case when we're
       * coercing from integers, but what about floats and doubles?
       */
      dt->info.data_type.dec_precision = 0;
      break;

    default:
      PT_INTERNAL_ERROR (parser, "type check");
      error = ER_GENERIC_ERROR;
      break;
    }

  *dtp = dt;
  return error;
}

/*
 * pt_is_explicit_coerce_allowed_for_default_value () - check whether explicit coercion is allowed for default value
 *   return:  true, if explicit coercion is allowed
 *   parser(in): parser context
 *   data_type(in): data type to coerce
 *   desired_type(in): desired type
 */
static bool
pt_is_explicit_coerce_allowed_for_default_value (PARSER_CONTEXT * parser, PT_TYPE_ENUM data_type,
						 PT_TYPE_ENUM desired_type)
{
  /* Complete this function with other types that allow explicit coerce for default value */
  if (PT_IS_NUMERIC_TYPE (data_type))
    {
      if (PT_IS_STRING_TYPE (desired_type))
	{
	  /* We allow explicit coerce from integer to string types. */
	  return true;
	}
    }

  return false;
}

/*
 * pt_coerce_value () - coerce a PT_VALUE into another PT_VALUE of compatible type
 *   return: NO_ERROR on success, non-zero for ERROR
 *   parser(in):
 *   src(in): a pointer to the original PT_VALUE
 *   dest(out): a pointer to the coerced PT_VALUE
 *   desired_type(in): the desired type of the coerced result
 *   data_type(in): the data type list of a (desired) set type or the data type of an object or NULL
 */
int
pt_coerce_value (PARSER_CONTEXT * parser, PT_NODE * src, PT_NODE * dest, PT_TYPE_ENUM desired_type, PT_NODE * data_type)
{
  return pt_coerce_value_internal (parser, src, dest, desired_type, data_type, false, true);
}

/*
 * pt_coerce_value_explicit () - coerce a PT_VALUE into another PT_VALUE of compatible type
 *   return: NO_ERROR on success, non-zero for ERROR
 *   parser(in):
 *   src(in): a pointer to the original PT_VALUE
 *   dest(out): a pointer to the coerced PT_VALUE
 *   desired_type(in): the desired type of the coerced result
 *   data_type(in): the data type list of a (desired) set type or the data type of an object or NULL
 */
int
pt_coerce_value_explicit (PARSER_CONTEXT * parser, PT_NODE * src, PT_NODE * dest, PT_TYPE_ENUM desired_type,
			  PT_NODE * data_type)
{
  return pt_coerce_value_internal (parser, src, dest, desired_type, data_type, true, false);
}

/*
 * pt_coerce_value_w_precision () - pt_coerce_value that also checks the string precision of the result
 *   return: NO_ERROR on success, non-zero for ERROR
 *   parser(in):
 *   src(in): a pointer to the original PT_VALUE
 *   dest(out): a pointer to the coerced PT_VALUE
 *   desired_type(in): the desired type of the coerced result
 *   data_type(in): the data type list of a (desired) set type or the data type of an object or NULL
 */
int
pt_coerce_value_w_precision (PARSER_CONTEXT * parser, PT_NODE * src, PT_NODE * dest, PT_TYPE_ENUM desired_type,
			     PT_NODE * data_type)
{
  return pt_coerce_value_internal (parser, src, dest, desired_type, data_type, true, true);
}

/*
 * pt_coerce_value_for_default_value () - coerce the PT_VALUE written as a DEFAULT into another PT_VALUE of
 *	compatible type; the explicit coercions of pt_is_explicit_coerce_allowed_for_default_value are allowed
 *   return: NO_ERROR on success, non-zero for ERROR
 *   parser(in):
 *   src(in): a pointer to the original PT_VALUE
 *   dest(out): a pointer to the coerced PT_VALUE
 *   desired_type(in): the desired type of the coerced result
 *   data_type(in): the data type list of a (desired) set type or the data type of an object or NULL
 *   check_string_precision(in): true, if needs to consider string precision
 */
int
pt_coerce_value_for_default_value (PARSER_CONTEXT * parser, PT_NODE * src, PT_NODE * dest, PT_TYPE_ENUM desired_type,
				   PT_NODE * data_type, bool check_string_precision)
{
  bool implicit_coercion;

  assert (src != NULL && dest != NULL);

  if (src->node_type == PT_VALUE
      && pt_is_explicit_coerce_allowed_for_default_value (parser, src->type_enum, desired_type))
    {
      implicit_coercion = false;	/* explicit coercion */
    }
  else
    {
      implicit_coercion = true;
    }

  return pt_coerce_value_internal (parser, src, dest, desired_type, data_type, check_string_precision,
				   implicit_coercion);
}

/*
 * pt_coerce_value_internal () - coerce a PT_VALUE into another PT_VALUE of compatible type
 *   return: NO_ERROR on success, non-zero for ERROR
 *   parser(in):
 *   src(in): a pointer to the original PT_VALUE
 *   dest(out): a pointer to the coerced PT_VALUE
 *   desired_type(in): the desired type of the coerced result
 *   data_type(in): the data type list of a (desired) set type or the data type of an object or NULL
 *   check_string_precision(in): true, if needs to consider string precision
 *   do_implicit_coercion(in): true for implicit coercion, false for explicit coercion
 */
static int
pt_coerce_value_internal (PARSER_CONTEXT * parser, PT_NODE * src, PT_NODE * dest, PT_TYPE_ENUM desired_type,
			  PT_NODE * data_type, bool check_string_precision, bool implicit_coercion)
{
  PT_TYPE_ENUM original_type;
  PT_NODE *dest_next;
  int err = NO_ERROR;
  PT_NODE *temp = NULL;
  bool is_collation_change = false;
  bool has_type_string;
  bool is_same_type;
  DB_VALUE *db_src = NULL;
  bool need_src_clear = false;

  assert (src != NULL && dest != NULL);

  dest_next = dest->next;

  original_type = src->type_enum;

  if (PT_HAS_COLLATION (original_type) && PT_HAS_COLLATION (desired_type) && src->data_type != NULL && data_type != NULL
      && src->data_type->info.data_type.collation_id != data_type->info.data_type.collation_id)
    {
      is_collation_change = true;
    }

  has_type_string = PT_IS_STRING_TYPE (original_type);
  is_same_type = (original_type == desired_type && !is_collation_change);

  if ((is_same_type && original_type != PT_TYPE_NUMERIC && desired_type != PT_TYPE_OBJECT
       && (has_type_string == false || check_string_precision == false))
      || original_type == PT_TYPE_NA || original_type == PT_TYPE_NULL)
    {
      if (src != dest)
	{
	  *dest = *src;
	  dest->next = dest_next;
	}
      return NO_ERROR;
    }

  if (data_type == NULL && PT_IS_PARAMETERIZED_TYPE (desired_type)
      && (err = pt_set_default_data_type (parser, desired_type, &data_type)) < 0)
    {
      return err;
    }

  if (is_same_type && src->data_type != NULL)
    {
      if ((original_type == PT_TYPE_NUMERIC
	   && (src->data_type->info.data_type.precision == data_type->info.data_type.precision)
	   && (src->data_type->info.data_type.dec_precision == data_type->info.data_type.dec_precision))
	  || (has_type_string && src->data_type->info.data_type.precision == data_type->info.data_type.precision))
	{
	  /* match */
	  if (src != dest)
	    {
	      *dest = *src;
	      dest->next = dest_next;
	    }
	  return NO_ERROR;
	}
    }

  if (original_type == PT_TYPE_NONE && src->node_type != PT_HOST_VAR)
    {
      if (src != dest)
	{
	  *dest = *src;
	  dest->next = dest_next;
	}
      dest->type_enum = desired_type;
      dest->data_type = parser_copy_tree_list (parser, data_type);
      /* don't return, in case further coercion is needed set original type to match desired type to avoid confusing
       * type check below */
    }

  switch (src->node_type)
    {
    case PT_HOST_VAR:
      /* binding of host variables may be delayed in the case of an esql PREPARE statement until an OPEN cursor or an
       * EXECUTE statement. in this case we seem to have no choice but to assume each host variable is typeless and can
       * be coerced into any desired type. */
      if (parser->flag.set_host_var == 0)
	{
	  dest->type_enum = desired_type;
	  dest->data_type = parser_copy_tree_list (parser, data_type);
	  return NO_ERROR;
	}

      [[fallthrough]];

    case PT_VALUE:
      {
	DB_VALUE db_dest;
	TP_DOMAIN *desired_domain;

	db_src = pt_value_to_db (parser, src);
	if (!db_src)
	  {
	    err = ER_GENERIC_ERROR;
	    break;
	  }

	db_make_null (&db_dest);

	/* be sure to use the domain caching versions */
	if (data_type)
	  {
	    desired_domain = pt_node_data_type_to_db_domain (parser, (PT_NODE *) data_type, desired_type);
	    /* need a caching version of this function ? */
	    if (desired_domain != NULL)
	      {
		desired_domain = tp_domain_cache (desired_domain);
	      }
	  }
	else
	  {
	    desired_domain = pt_xasl_type_enum_to_domain (desired_type);
	  }

	err = tp_value_cast (db_src, &db_dest, desired_domain, implicit_coercion);

	switch (err)
	  {
	  case DOMAIN_INCOMPATIBLE:
	    err = ER_IT_INCOMPATIBLE_DATATYPE;
	    break;
	  case DOMAIN_OVERFLOW:
	    err = ER_IT_DATA_OVERFLOW;
	    break;
	  case DOMAIN_ERROR:
	    assert (er_errid () != NO_ERROR);
	    err = er_errid ();
	    break;
	  default:
	    break;
	  }

	if (err == DOMAIN_COMPATIBLE && src->node_type == PT_HOST_VAR
	    && prm_get_bool_value (PRM_ID_HOSTVAR_LATE_BINDING) == false)
	  {
	    /* when the type of the host variable is compatible to coerce, it is enough. NEVER change the node type to
	     * PT_VALUE. */
	    pr_clear_value (&db_dest);
	    return NO_ERROR;
	  }

	if (src->info.value.db_value_is_in_workspace)
	  {
	    if (err == NO_ERROR)
	      {
		(void) pr_clear_value (db_src);
	      }
	    else
	      {
		/* still needs db_src to print the message */
		need_src_clear = true;
	      }
	  }

	if (err >= 0)
	  {
	    temp = pt_dbval_to_value (parser, &db_dest);
	    (void) pr_clear_value (&db_dest);
	    if (!temp)
	      {
		err = ER_GENERIC_ERROR;
	      }
	    else
	      {
		temp->line_number = dest->line_number;
		temp->column_number = dest->column_number;
		temp->alias_print = dest->alias_print;
		temp->info.value.print_charset = dest->info.value.print_charset;
		temp->info.value.print_collation = dest->info.value.print_collation;
		temp->info.value.is_collate_allowed = dest->info.value.is_collate_allowed;

		// clear dest before overwriting; make sure data_type is not affected
		if (data_type == dest->data_type)
		  {
		    dest->data_type = NULL;
		  }
		parser_clear_node (parser, dest);

		*dest = *temp;
		if (data_type != NULL)
		  {
		    dest->data_type = parser_copy_tree_list (parser, data_type);
		    if (dest->data_type == NULL)
		      {
			err = ER_GENERIC_ERROR;
		      }
		  }
		dest->next = dest_next;
		temp->info.value.db_value_is_in_workspace = 0;
		parser_free_node (parser, temp);
	      }
	  }
      }
      break;

    case PT_FUNCTION:
      if (src == dest)
	{
	  switch (src->info.function.function_type)
	    {
	    case F_MULTISET:
	    case F_SEQUENCE:
	      switch (desired_type)
		{
		case PT_TYPE_SET:
		  dest->info.function.function_type = F_SET;
		  dest->type_enum = PT_TYPE_SET;
		  break;
		case PT_TYPE_SEQUENCE:
		  dest->info.function.function_type = F_SEQUENCE;
		  dest->type_enum = PT_TYPE_SEQUENCE;
		  break;
		case PT_TYPE_MULTISET:
		  dest->info.function.function_type = F_MULTISET;
		  dest->type_enum = PT_TYPE_MULTISET;
		  break;
		default:
		  break;
		}
	      break;

	    case F_TABLE_MULTISET:
	    case F_TABLE_SEQUENCE:
	      switch (desired_type)
		{
		case PT_TYPE_SET:
		  dest->info.function.function_type = F_TABLE_SET;
		  dest->type_enum = PT_TYPE_SET;
		  break;
		case PT_TYPE_SEQUENCE:
		  dest->info.function.function_type = F_TABLE_SEQUENCE;
		  dest->type_enum = PT_TYPE_SEQUENCE;
		  break;
		case PT_TYPE_MULTISET:
		  dest->info.function.function_type = F_TABLE_MULTISET;
		  dest->type_enum = PT_TYPE_MULTISET;
		  break;
		default:
		  break;
		}
	      break;

	    default:
	      break;
	    }
	}
      break;

    default:
      err = ((pt_common_type (desired_type, src->type_enum) == PT_TYPE_NONE) ? ER_IT_INCOMPATIBLE_DATATYPE : NO_ERROR);
      break;
    }

  if (err == ER_IT_DATA_OVERFLOW)
    {
      PT_ERRORmf2 (parser, src, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_OVERFLOW_COERCING_TO,
		   pt_short_print (parser, src), pt_show_type_enum (desired_type));
    }
  else if (err < 0 && er_errid () == ER_OUT_OF_VIRTUAL_MEMORY)
    {
      PT_ERRORc (parser, src, er_msg ());
    }
  else if (err < 0 && PT_IS_LOBFILE_TYPE (desired_type) && ER_IS_ES_ERROR (err) && er_errid () == err)
    {
      /* the LOB file of the value could not be made (e.g. the LOB directory is missing): say why, not that the
       * value cannot be coerced (CBRD-28899) */
      PT_ERRORc (parser, src, er_msg ());
    }
  else if (err < 0)
    {
      PT_ERRORmf2 (parser, src, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_CANT_COERCE_TO,
		   pt_short_print (parser, src),
		   (desired_type == PT_TYPE_OBJECT ? pt_class_name (data_type) : pt_show_type_enum (desired_type)));
    }

  if (need_src_clear)
    {
      (void) pr_clear_value (db_src);
    }

  return err;
}

#if defined(ENABLE_UNUSED_FUNCTION)
/*
 * generic_func_casecmp () -
 *   return:
 *   a(in):
 *   b(in):
 */
static int
generic_func_casecmp (const void *a, const void *b)
{
  return intl_identifier_casecmp (((const GENERIC_FUNCTION_RECORD *) a)->function_name,
				  ((const GENERIC_FUNCTION_RECORD *) b)->function_name);
}

/*
 * init_generic_funcs () -
 *   return:
 *   void(in):
 */
static void
init_generic_funcs (void)
{
  qsort (pt_Generic_functions, (sizeof (pt_Generic_functions) / sizeof (GENERIC_FUNCTION_RECORD)),
	 sizeof (GENERIC_FUNCTION_RECORD), &generic_func_casecmp);
  pt_Generic_functions_sorted = 1;
}
#endif /* ENABLE_UNUSED_FUNCTION */

/*
 * pt_type_generic_func () - Searches the generic_funcs table to find
 * 			     the given generic function
 *   return: 1 if the generic function is defined, 0 otherwise
 *   parser(in):
 *   node(in):
 */

int
pt_type_generic_func (PARSER_CONTEXT * parser, PT_NODE * node)
{
#if !defined(ENABLE_UNUSED_FUNCTION)
  /* If you want to use generic function, remove this block. */
  return 0;
#else /* !ENABLE_UNUSED_FUNCTION */
  GENERIC_FUNCTION_RECORD *record_p, key;
  PT_NODE *offset;

  if (!pt_Generic_functions_sorted)
    {
      init_generic_funcs ();
    }

  if (node->node_type != PT_FUNCTION || node->info.function.function_type != PT_GENERIC
      || !node->info.function.generic_name)
    {
      return 0;			/* this is not a generic function */
    }

  /* Check first to see if the function exists in our table. */
  key.function_name = node->info.function.generic_name;
  record_p =
    (GENERIC_FUNCTION_RECORD *) bsearch (&key, pt_Generic_functions,
					 (sizeof (pt_Generic_functions) / sizeof (GENERIC_FUNCTION_RECORD)),
					 sizeof (GENERIC_FUNCTION_RECORD), &generic_func_casecmp);
  if (!record_p)
    {
      return 0;			/* we can't find it */
    }

  offset = parser_new_node (parser, PT_VALUE);
  if (offset == NULL)
    {
      return 0;
    }

  offset->type_enum = PT_TYPE_INTEGER;
  offset->info.value.data_value.i = record_p->func_ptr_offset;
  node->info.function.arg_list = parser_append_node (node->info.function.arg_list, offset);

  /* type the node */
  pt_string_to_data_type (parser, record_p->return_type, node);

  return 1;
#endif /* ENABLE_UNUSED_FUNCTION */
}


/*
 * pt_compare_bounds_to_value () - compare constant value to base type
 * 	boundaries.  If value is out of bounds, we already know the
 * 	result of a logical comparison (<, >, <=, >=, ==)
 *   return: null or logical value node set to true or false.
 *   parser(in): parse tree
 *   expr(in): logical expression to be examined
 *   op(in): expression operator
 *   lhs_type(in): type of left hand operand
 *   rhs_val(in): value of right hand operand
 *   rhs_type(in): type of right hand operand
 *
 * Note :
 *    This function coerces a PT_VALUE to another PT_VALUE of compatible type.
 */

static PT_NODE *
pt_compare_bounds_to_value (PARSER_CONTEXT * parser, PT_NODE * expr, PT_OP_TYPE op, PT_TYPE_ENUM lhs_type,
			    DB_VALUE * rhs_val, PT_TYPE_ENUM rhs_type)
{
  bool lhs_less = false;
  bool lhs_greater = false;
  bool always_false = false;
  bool always_false_due_to_null = false;
  bool always_true = false;
  PT_NODE *result = expr;
  double dtmp;

  /* we can't determine anything if the types are the same */
  if (lhs_type == rhs_type)
    {
      return result;
    }

  /* check if op is always false due to null */
  if (op != PT_IS_NULL && op != PT_IS_NOT_NULL)
    {
      if (DB_IS_NULL (rhs_val) && rhs_type != PT_TYPE_SET && rhs_type != PT_TYPE_SEQUENCE
	  && rhs_type != PT_TYPE_MULTISET)
	{
	  always_false_due_to_null = true;
	  goto end;
	}
    }

  /* we only allow PT_EQ, PT_GT, PT_GE, PT_LT, PT_LE. */
  if (op != PT_EQ && op != PT_GT && op != PT_GE && op != PT_LT && op != PT_LE)
    {
      return result;
    }

  /* we need to extend the following to compare dates and times, but probably not until we make the ranges of PT_* and
   * DB_* the same */
  switch (lhs_type)
    {
    case PT_TYPE_SMALLINT:
      switch (rhs_type)
	{
	case PT_TYPE_INTEGER:
	  if (db_get_int (rhs_val) > DB_INT16_MAX)
	    lhs_less = true;
	  else if (db_get_int (rhs_val) < DB_INT16_MIN)
	    lhs_greater = true;
	  break;
	case PT_TYPE_BIGINT:
	  if (db_get_bigint (rhs_val) > DB_INT16_MAX)
	    lhs_less = true;
	  else if (db_get_bigint (rhs_val) < DB_INT16_MIN)
	    lhs_greater = true;
	  break;
	case PT_TYPE_FLOAT:
	  if (db_get_float (rhs_val) > DB_INT16_MAX)
	    lhs_less = true;
	  else if (db_get_float (rhs_val) < DB_INT16_MIN)
	    lhs_greater = true;
	  break;

	case PT_TYPE_DOUBLE:
	  if (db_get_double (rhs_val) > DB_INT16_MAX)
	    lhs_less = true;
	  else if (db_get_double (rhs_val) < DB_INT16_MIN)
	    lhs_greater = true;
	  break;

	case PT_TYPE_NUMERIC:
	  numeric_coerce_num_to_double (rhs_val, db_get_numeric_scale (rhs_val, NULL), &dtmp);
	  if (dtmp > DB_INT16_MAX)
	    lhs_less = true;
	  else if (dtmp < DB_INT16_MIN)
	    lhs_greater = true;
	  break;

	case PT_TYPE_MONETARY:
	  dtmp = (db_get_monetary (rhs_val))->amount;
	  if (dtmp > DB_INT16_MAX)
	    lhs_less = true;
	  else if (dtmp < DB_INT16_MIN)
	    lhs_greater = true;
	  break;

	default:
	  break;
	}
      break;

    case PT_TYPE_INTEGER:
      switch (rhs_type)
	{
	case PT_TYPE_BIGINT:
	  if (db_get_bigint (rhs_val) > DB_INT32_MAX)
	    lhs_less = true;
	  else if (db_get_bigint (rhs_val) < DB_INT32_MIN)
	    lhs_greater = true;
	  break;
	case PT_TYPE_FLOAT:
	  /* OR_INT32_BOUND_D is 2^31. The comparison used to read "> DB_INT32_MAX", where
	   * the int operand was converted to float and so already rounded up to 2^31: this
	   * spells out the bound that was actually being used, without changing it. Note
	   * that the PT_TYPE_DOUBLE / NUMERIC / MONETARY arms below keep comparing against
	   * DB_INT32_MAX itself, which double represents exactly, so they and this arm
	   * disagree for a right hand side of exactly 2^31. That predates this change and
	   * is left alone; making the arms agree is a behaviour change of its own. */
	  if (db_get_float (rhs_val) > OR_INT32_BOUND_D)
	    lhs_less = true;
	  else if (db_get_float (rhs_val) < DB_INT32_MIN)
	    lhs_greater = true;
	  break;

	case PT_TYPE_DOUBLE:
	  if (db_get_double (rhs_val) > DB_INT32_MAX)
	    lhs_less = true;
	  else if (db_get_double (rhs_val) < DB_INT32_MIN)
	    lhs_greater = true;
	  break;

	case PT_TYPE_NUMERIC:
	  numeric_coerce_num_to_double (rhs_val, db_get_numeric_scale (rhs_val, NULL), &dtmp);
	  if (dtmp > DB_INT32_MAX)
	    lhs_less = true;
	  else if (dtmp < DB_INT32_MIN)
	    lhs_greater = true;
	  break;

	case PT_TYPE_MONETARY:
	  dtmp = (db_get_monetary (rhs_val))->amount;
	  if (dtmp > DB_INT32_MAX)
	    lhs_less = true;
	  else if (dtmp < DB_INT32_MIN)
	    lhs_greater = true;
	  break;
	default:
	  break;
	}
      break;

    case PT_TYPE_BIGINT:
      switch (rhs_type)
	{
	case PT_TYPE_FLOAT:
	  if (db_get_float (rhs_val) > OR_BIGINT_BOUND_D)
	    lhs_less = true;
	  else if (db_get_float (rhs_val) < DB_BIGINT_MIN)
	    lhs_greater = true;
	  break;
	case PT_TYPE_DOUBLE:
	  if (db_get_double (rhs_val) > OR_BIGINT_BOUND_D)
	    lhs_less = true;
	  else if (db_get_double (rhs_val) < DB_BIGINT_MIN)
	    lhs_greater = true;
	  break;
	case PT_TYPE_NUMERIC:
	  numeric_coerce_num_to_double (rhs_val, db_get_numeric_scale (rhs_val, NULL), &dtmp);
	  if (dtmp > OR_BIGINT_BOUND_D)
	    lhs_less = true;
	  else if (dtmp < DB_BIGINT_MIN)
	    lhs_greater = true;
	  break;
	case PT_TYPE_MONETARY:
	  dtmp = (db_get_monetary (rhs_val))->amount;
	  if (dtmp > OR_BIGINT_BOUND_D)
	    lhs_less = true;
	  else if (dtmp < DB_BIGINT_MIN)
	    lhs_greater = true;
	  break;
	default:
	  break;
	}
      break;

    case PT_TYPE_FLOAT:
      switch (rhs_type)
	{
	case PT_TYPE_DOUBLE:
	  if (db_get_double (rhs_val) > FLT_MAX)
	    lhs_less = true;
	  else if (db_get_double (rhs_val) < -(FLT_MAX))
	    lhs_greater = true;
	  break;

	case PT_TYPE_NUMERIC:
	  numeric_coerce_num_to_double (rhs_val, db_get_numeric_scale (rhs_val, NULL), &dtmp);
	  if (dtmp > FLT_MAX)
	    lhs_less = true;
	  else if (dtmp < -(FLT_MAX))
	    lhs_greater = true;
	  break;

	case PT_TYPE_MONETARY:
	  dtmp = (db_get_monetary (rhs_val))->amount;
	  if (dtmp > FLT_MAX)
	    lhs_less = true;
	  else if (dtmp < -(FLT_MAX))
	    lhs_greater = true;
	  break;

	default:
	  break;
	}
      break;

    default:
      break;
    }

  if (lhs_less)
    {
      if (op == PT_EQ || op == PT_GT || op == PT_GE)
	{
	  always_false = true;
	}
      else if (op == PT_LT || op == PT_LE)
	{
	  always_true = true;
	}
    }
  else if (lhs_greater)
    {
      if (op == PT_EQ || op == PT_LT || op == PT_LE)
	{
	  always_false = true;
	}
      else if (op == PT_GT || op == PT_GE)
	{
	  always_true = true;
	}
    }

end:
  if (always_false)
    {
      result = parser_new_node (parser, PT_VALUE);
      if (result == NULL)
	{
	  PT_INTERNAL_ERROR (parser, "allocate new node");
	  return NULL;
	}

      result->type_enum = PT_TYPE_LOGICAL;
      result->info.value.data_value.i = false;
      result->info.value.location = expr->info.expr.location;
      (void) pt_value_to_db (parser, result);
    }
  else if (always_false_due_to_null)
    {
      result = parser_new_node (parser, PT_VALUE);
      if (result == NULL)
	{
	  PT_INTERNAL_ERROR (parser, "allocate new node");
	  return NULL;
	}

      result->type_enum = PT_TYPE_NULL;
      result->info.value.location = expr->info.expr.location;
      (void) pt_value_to_db (parser, result);
    }
  else if (always_true)
    {
      result = parser_new_node (parser, PT_VALUE);
      if (result == NULL)
	{
	  PT_INTERNAL_ERROR (parser, "allocate new node");
	  return NULL;
	}

      result->type_enum = PT_TYPE_LOGICAL;
      result->info.value.data_value.i = true;
      result->info.value.location = expr->info.expr.location;
      (void) pt_value_to_db (parser, result);
    }

  return result;
}


/*
 * pt_converse_op () - Figure out the converse of a relational operator,
 * 	so that we can flip a relational expression into a canonical form
 *   return:
 *   op(in):
 */

PT_OP_TYPE
pt_converse_op (PT_OP_TYPE op)
{
  switch (op)
    {
    case PT_EQ:
      return PT_EQ;
    case PT_LT:
      return PT_GT;
    case PT_LE:
      return PT_GE;
    case PT_GT:
      return PT_LT;
    case PT_GE:
      return PT_LE;
    case PT_NE:
      return PT_NE;
    default:
      return (PT_OP_TYPE) 0;
    }
}


/*
 * pt_is_between_range_op () -
 *   return:
 *   op(in):
 */
int
pt_is_between_range_op (PT_OP_TYPE op)
{
  switch (op)
    {
    case PT_BETWEEN_AND:
    case PT_BETWEEN_GE_LE:
    case PT_BETWEEN_GE_LT:
    case PT_BETWEEN_GT_LE:
    case PT_BETWEEN_GT_LT:
    case PT_BETWEEN_EQ_NA:
    case PT_BETWEEN_INF_LE:
    case PT_BETWEEN_INF_LT:
    case PT_BETWEEN_GE_INF:
    case PT_BETWEEN_GT_INF:
      return 1;
    default:
      return 0;
    }
}

/*
 * pt_is_comp_op () -
 *   return:
 *   op(in):
 */
int
pt_is_comp_op (PT_OP_TYPE op)
{
  switch (op)
    {
    case PT_LIKE:
    case PT_NOT_LIKE:
    case PT_IS_IN:
    case PT_IS_NOT_IN:
    case PT_IS_NULL:
    case PT_IS_NOT_NULL:
    case PT_IS:
    case PT_IS_NOT:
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
    case PT_EQ:
    case PT_NE:
    case PT_GE:
    case PT_GT:
    case PT_LT:
    case PT_LE:
    case PT_NULLSAFE_EQ:
    case PT_GT_INF:
    case PT_LT_INF:
    case PT_BETWEEN:
    case PT_BETWEEN_AND:
    case PT_BETWEEN_GE_LE:
    case PT_BETWEEN_GE_LT:
    case PT_BETWEEN_GT_LE:
    case PT_BETWEEN_GT_LT:
    case PT_BETWEEN_EQ_NA:
    case PT_BETWEEN_INF_LE:
    case PT_BETWEEN_INF_LT:
    case PT_BETWEEN_GE_INF:
    case PT_BETWEEN_GT_INF:
    case PT_RANGE:
      return 1;
    default:
      return 0;
    }
}


/*
 * pt_negate_op () -
 *   return:
 *   op(in):
 */
PT_OP_TYPE
pt_negate_op (PT_OP_TYPE op)
{
  switch (op)
    {
    case PT_EQ:
      return PT_NE;
    case PT_NE:
      return PT_EQ;
    case PT_SETEQ:
      return PT_SETNEQ;
    case PT_SETNEQ:
      return PT_SETEQ;
    case PT_GT:
      return PT_LE;
    case PT_GE:
      return PT_LT;
    case PT_LT:
      return PT_GE;
    case PT_LE:
      return PT_GT;
    case PT_BETWEEN:
      return PT_NOT_BETWEEN;
    case PT_NOT_BETWEEN:
      return PT_BETWEEN;
    case PT_IS_IN:
      return PT_IS_NOT_IN;
    case PT_IS_NOT_IN:
      return PT_IS_IN;
    case PT_LIKE:
      return PT_NOT_LIKE;
    case PT_NOT_LIKE:
      return PT_LIKE;
    case PT_RLIKE:
      return PT_NOT_RLIKE;
    case PT_NOT_RLIKE:
      return PT_RLIKE;
    case PT_RLIKE_BINARY:
      return PT_NOT_RLIKE_BINARY;
    case PT_NOT_RLIKE_BINARY:
      return PT_RLIKE_BINARY;
    case PT_IS_NULL:
      return PT_IS_NOT_NULL;
    case PT_IS_NOT_NULL:
      return PT_IS_NULL;
    case PT_EQ_SOME:
      return PT_NE_ALL;
    case PT_NE_SOME:
      return PT_EQ_ALL;
    case PT_GT_SOME:
      return PT_LE_ALL;
    case PT_GE_SOME:
      return PT_LT_ALL;
    case PT_LT_SOME:
      return PT_GE_ALL;
    case PT_LE_SOME:
      return PT_GT_ALL;
    case PT_EQ_ALL:
      return PT_NE_SOME;
    case PT_NE_ALL:
      return PT_EQ_SOME;
    case PT_GT_ALL:
      return PT_LE_SOME;
    case PT_GE_ALL:
      return PT_LT_SOME;
    case PT_LT_ALL:
      return PT_GE_SOME;
    case PT_LE_ALL:
      return PT_GT_SOME;
    case PT_IS:
      return PT_IS_NOT;
    case PT_IS_NOT:
      return PT_IS;
    default:
      return (PT_OP_TYPE) 0;
    }
}


/*
 * pt_comp_to_between_op () -
 *   return:
 *   left(in):
 *   right(in):
 *   type(in):
 *   between(out):
 */
int
pt_comp_to_between_op (PT_OP_TYPE left, PT_OP_TYPE right, PT_COMP_TO_BETWEEN_OP_CODE_TYPE type, PT_OP_TYPE * between)
{
  size_t i;

  for (i = 0; i < COMPARE_BETWEEN_OPERATOR_COUNT; i++)
    {
      if (left == pt_Compare_between_operator_table[i].left && right == pt_Compare_between_operator_table[i].right)
	{
	  *between = pt_Compare_between_operator_table[i].between;

	  return 0;
	}
    }

  if (type == PT_RANGE_INTERSECTION)
    {				/* range intersection */
      if ((left == PT_GE && right == PT_EQ) || (left == PT_EQ && right == PT_LE))
	{
	  *between = PT_BETWEEN_EQ_NA;
	  return 0;
	}
    }

  return -1;
}


/*
 * pt_between_to_comp_op () -
 *   return:
 *   between(in):
 *   left(out):
 *   right(out):
 */
int
pt_between_to_comp_op (PT_OP_TYPE between, PT_OP_TYPE * left, PT_OP_TYPE * right)
{
  size_t i;

  for (i = 0; i < COMPARE_BETWEEN_OPERATOR_COUNT; i++)
    if (between == pt_Compare_between_operator_table[i].between)
      {
	*left = pt_Compare_between_operator_table[i].left;
	*right = pt_Compare_between_operator_table[i].right;

	return 0;
      }

  return -1;
}

/*
 * pt_get_equivalent_type_with_op () - get the type to which a node should be
 *			       converted to in order to match an expression
 *			       definition;
 *   return	  : the new type
 *   def_type(in) : the type defined in the expression signature
 *   arg_type(in) : the type of the received expression argument
 *   op(in)	  : operator
 *
 *  Note : this is a wrapper for 'pt_get_equivalent_type' : the default
 *	   equivalent type may be overridden for certain operators
 */
static PT_TYPE_ENUM
pt_get_equivalent_type_with_op (const PT_ARG_TYPE def_type, const PT_TYPE_ENUM arg_type, PT_OP_TYPE op)
{
  if (pt_is_op_hv_late_bind (op) && (def_type.type == pt_arg_type::GENERIC && arg_type == PT_TYPE_MAYBE))
    {
      /* leave undetermined type */
      return PT_TYPE_MAYBE;
    }
  if (op == PT_FORMAT && arg_type == PT_TYPE_MAYBE && def_type.type == pt_arg_type::GENERIC
      && def_type.val.generic_type == PT_GENERIC_TYPE_NUMBER)
    {
      /* CBRD-25678: the number FORMAT formats is not converted into the largest number type (DOUBLE), which would
       * round a NUMERIC: the compilation of the bind type signature types it by its value
       * (pt_type_signature_binds_by_value) as the literal of the value is typed. FORMAT is not a late bind operator
       * (pt_is_op_hv_late_bind): that would also leave its result type to execution, and FORMAT always gives a
       * string. Only this argument is left: the decimals keep their BIGINT. */
      return PT_TYPE_MAYBE;
    }
  return pt_get_equivalent_type (def_type, arg_type);
}

/*
 * pt_is_op_hv_late_bind () - the operators whose result type is resolved at execution when a host variable
 *			       argument has no compile-time type
 *
 *   return: true if the operator leaves a MAYBE host variable argument to the execution's domain resolution
 *   op(in): operator type
 *
 *  Note: type inference leaves such an argument as TYPE_MAYBE (the default behavior would match it with a concrete
 *	  type from one of the operator's signatures) and gives the expression the VARIABLE result type; the
 *	  expression is wrapped with a cast rather than forced to the "expected domain" of its context. The
 *	  compilation of the bind type signature types the argument by its value.
 */
bool
pt_is_op_hv_late_bind (PT_OP_TYPE op)
{
  switch (op)
    {
    case PT_ABS:
    case PT_CEIL:
    case PT_FLOOR:
    case PT_PLUS:
    case PT_DIVIDE:
    case PT_MODULUS:
    case PT_TIMES:
    case PT_MINUS:
    case PT_ROUND:
    case PT_TRUNC:
    case PT_UNARY_MINUS:
    case PT_EVALUATE_VARIABLE:
    case PT_DEFINE_VARIABLE:
    case PT_ADDTIME:
    case PT_TO_CHAR:
    case PT_HEX:
    case PT_CONV:
    case PT_ASCII:
    case PT_IFNULL:
    case PT_NVL:
    case PT_NVL2:
    case PT_COALESCE:
    case PT_NULLIF:
    case PT_LEAST:
    case PT_GREATEST:
    case PT_FROM_TZ:
    case PT_NEW_TIME:
    case PT_STR_TO_DATE:
    case PT_HOURF:
    case PT_MINUTEF:
    case PT_SECONDF:
    case PT_BIT_LENGTH:
    case PT_OCTET_LENGTH:
    case PT_TO_DATE:
    case PT_TO_DATETIME:
    case PT_TO_DATETIME_TZ:
    case PT_TO_TIME:
    case PT_TO_TIMESTAMP:
    case PT_TO_TIMESTAMP_TZ:
      return true;

    default:
      return false;
    }
  return false;
}

/*
 * pt_wrap_expr_w_exp_dom_cast () - checks if the expression requires wrapping
 *	      with a cast to the type set in expected domain and performs the
 *	      wrap with cast if needed.
 *
 *   return: new node (if wrap is performed), or unaltered node, if wrap is
 *	     not needed
 *   parser(in): parser context
 *   expr(in): expression node to be checked and wrapped
 */
static PT_NODE *
pt_wrap_expr_w_exp_dom_cast (PARSER_CONTEXT * parser, PT_NODE * expr)
{
  /* expressions returning MAYBE, but with an expected domain are wrapped with cast */
  if (expr != NULL && expr->type_enum == PT_TYPE_MAYBE && pt_is_op_hv_late_bind (expr->info.expr.op)
      && expr->expected_domain != NULL)
    {
      PT_NODE *new_expr = NULL, *cast_type = NULL;

      if (expr->type_enum == PT_TYPE_ENUMERATION)
	{
	  /* expressions should not return PT_TYPE_ENUMERATION */
	  assert (false);
	  PT_INTERNAL_ERROR (parser, "INVALID expected domain (PT_TYPE_ENUMERATION)");
	  return NULL;
	}

      /* for session variable, it needs to cast the expected domain */
      if (expr->info.expr.op == PT_EVALUATE_VARIABLE && expr->expected_domain)
	{
	  cast_type = pt_domain_to_data_type (parser, expr->expected_domain);
	}

      new_expr =
	pt_wrap_with_cast_op (parser, expr, pt_db_to_type_enum (expr->expected_domain->type->id),
			      expr->expected_domain->precision, expr->expected_domain->scale, cast_type);

      if (new_expr != NULL)
	{
	  /* reset expected domain of wrapped expression to NULL: it will be replaced at XASL generation with
	   * DB_TYPE_VARIABLE domain */
	  expr->expected_domain = NULL;
	  expr = new_expr;
	}
    }

  return expr;
}

/*
 * pt_is_op_with_forced_common_type () - checks if the operator is in the list
 *			      of operators that should force its arguments to
 *			      the same type if none of the arguments has a
 *			      determined type
 *
 *   return: true if arguments types should be mirrored
 *   op(in): operator type
 *
 *  Note: this functions is used by type inference algorithm
 */
bool
pt_is_op_with_forced_common_type (PT_OP_TYPE op)
{
  switch (op)
    {
    case PT_IFNULL:
    case PT_COALESCE:
    case PT_NVL:
    case PT_NVL2:
    case PT_NULLIF:
    case PT_LEAST:
    case PT_GREATEST:
    case PT_BETWEEN:
      return true;
    default:
      return false;
    }
  return false;
}

/*
 * pt_limit_sum_overflows () - whether the offset + count of a LIMIT rewrite would overflow the SMALLINT or INTEGER
 *			       type of its sum when it is folded over bound values
 *   return: true to leave the sum unfolded, so that it adds in BIGINT at run time (pt_widen_limit_sum ())
 *   expr(in): the expression to fold
 *   arg1(in): 1st db_value operand
 *   arg2(in): 2nd db_value operand
 *   domain(in): node domain
 */
static bool
pt_limit_sum_overflows (const PT_NODE * expr, DB_VALUE * arg1, DB_VALUE * arg2, TP_DOMAIN * domain)
{
  DB_BIGINT sum;

  if (expr->info.expr.op != PT_PLUS || !PT_EXPR_INFO_IS_FLAGED (expr, PT_EXPR_INFO_LIMIT_SUM) || domain == NULL
      || arg1 == NULL || arg2 == NULL || DB_IS_NULL (arg1) || DB_IS_NULL (arg2))
    {
      return false;
    }

  if (DB_VALUE_DOMAIN_TYPE (arg1) == DB_TYPE_INTEGER)
    {
      sum = db_get_int (arg1);
    }
  else if (DB_VALUE_DOMAIN_TYPE (arg1) == DB_TYPE_SHORT)
    {
      sum = db_get_short (arg1);
    }
  else
    {
      return false;
    }

  if (DB_VALUE_DOMAIN_TYPE (arg2) == DB_TYPE_INTEGER)
    {
      sum += db_get_int (arg2);
    }
  else if (DB_VALUE_DOMAIN_TYPE (arg2) == DB_TYPE_SHORT)
    {
      sum += db_get_short (arg2);
    }
  else
    {
      return false;
    }

  if (TP_DOMAIN_TYPE (domain) == DB_TYPE_INTEGER)
    {
      return sum > DB_INT32_MAX || sum < DB_INT32_MIN;
    }
  if (TP_DOMAIN_TYPE (domain) == DB_TYPE_SHORT)
    {
      return sum > DB_INT16_MAX || sum < DB_INT16_MIN;
    }
  return false;
}

/*
 * pt_check_const_fold_op_w_args () - checks if it is safe to perform constant
 *				     folding on the expression, given the
 *				     arguments' values
 *   return: true if folding is allowed, false otherwise
 *   op(in): a PT_OP_TYPE (the desired operation)
 *   arg1(in): 1st db_value operand
 *   arg2(in): 2nd db_value operand
 *   arg3(in): 3rd db_value operand
 *   domain(in): node domain
 *
 *  Note : this function is used in context of constant folding to check if
 *	   folding an expression produces a large sized (string) result
 *	   which may cause performance problem
 */
static bool
pt_check_const_fold_op_w_args (PT_OP_TYPE op, DB_VALUE * arg1, DB_VALUE * arg2, DB_VALUE * arg3, TP_DOMAIN * domain)
{
  const int MAX_RESULT_SIZE_ON_CONST_FOLDING = 256;
  switch (op)
    {
    case PT_CAST:
      if (TP_DOMAIN_TYPE (domain) == DB_TYPE_CFILE || TP_DOMAIN_TYPE (domain) == DB_TYPE_BFILE)
	{
	  return false;
	}
      break;

    case PT_SPACE:
      if (DB_VALUE_DOMAIN_TYPE (arg1) == DB_TYPE_INTEGER)
	{
	  int count_i = db_get_int (arg1);
	  if (count_i > MAX_RESULT_SIZE_ON_CONST_FOLDING)
	    {
	      return false;
	    }
	}
      else if (DB_VALUE_DOMAIN_TYPE (arg1) == DB_TYPE_SHORT)
	{
	  short count_sh = db_get_short (arg1);
	  if (count_sh > MAX_RESULT_SIZE_ON_CONST_FOLDING)
	    {
	      return false;
	    }
	}
      else if (DB_VALUE_DOMAIN_TYPE (arg1) == DB_TYPE_BIGINT)
	{
	  DB_BIGINT count_b = db_get_bigint (arg1);
	  if (count_b > MAX_RESULT_SIZE_ON_CONST_FOLDING)
	    {
	      return false;
	    }
	}
      break;

    case PT_REPEAT:
      if (DB_VALUE_DOMAIN_TYPE (arg2) == DB_TYPE_INTEGER)
	{
	  int count_i = db_get_int (arg2);
	  if (QSTR_IS_ANY_CHAR (DB_VALUE_DOMAIN_TYPE (arg1)))
	    {
	      int arg1_len = db_get_string_size (arg1);

	      if (arg1_len * count_i > MAX_RESULT_SIZE_ON_CONST_FOLDING)
		{
		  return false;
		}
	    }
	}
      break;

    case PT_LPAD:
    case PT_RPAD:
      /* check if constant folding is OK */
      if (DB_VALUE_DOMAIN_TYPE (arg2) == DB_TYPE_INTEGER)
	{
	  int count_i = db_get_int (arg2);
	  if (arg3 != NULL && QSTR_IS_ANY_CHAR (DB_VALUE_DOMAIN_TYPE (arg3)))
	    {
	      int arg3_len = db_get_string_size (arg3);

	      if (arg3_len * count_i > MAX_RESULT_SIZE_ON_CONST_FOLDING)
		{
		  return false;
		}
	    }
	}
      break;

    default:
      break;
    }

  return true;
}

/*
 * pt_is_op_w_collation () - check if is required to check collation or
 *			     codeset of this operator
 *
 *   return:
 *   node(in): a parse tree node
 *
 */
static bool
pt_is_op_w_collation (const PT_OP_TYPE op)
{
  switch (op)
    {
    case PT_EQ:
    case PT_NE:
    case PT_GE:
    case PT_GT:
    case PT_LT:
    case PT_LE:
    case PT_NULLSAFE_EQ:
    case PT_BETWEEN:
    case PT_NOT_BETWEEN:
    case PT_BETWEEN_AND:
    case PT_BETWEEN_GE_LE:
    case PT_BETWEEN_GE_LT:
    case PT_BETWEEN_GT_LE:
    case PT_BETWEEN_GT_LT:
    case PT_CONCAT:
    case PT_CONCAT_WS:
    case PT_PLUS:
    case PT_LIKE:
    case PT_NOT_LIKE:
    case PT_SUBSTRING_INDEX:
    case PT_RPAD:
    case PT_LPAD:
    case PT_MID:
    case PT_SUBSTRING:
    case PT_REPLACE:
    case PT_TRANSLATE:
    case PT_COALESCE:
    case PT_STRCAT:
    case PT_TIME_FORMAT:
    case PT_DATE_FORMAT:
    case PT_TIMEF:
    case PT_DATEF:
    case PT_SETEQ:
    case PT_SETNEQ:
    case PT_SUBSET:
    case PT_SUBSETEQ:
    case PT_SUPERSET:
    case PT_SUPERSETEQ:
    case PT_GREATEST:
    case PT_LEAST:
    case PT_NULLIF:
    case PT_LOWER:
    case PT_UPPER:
    case PT_RTRIM:
    case PT_LTRIM:
    case PT_TRIM:
    case PT_LEFT:
    case PT_RIGHT:
    case PT_NVL:
    case PT_NVL2:
    case PT_IFNULL:
    case PT_IS_IN:
    case PT_IS_NOT_IN:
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
    case PT_FINDINSET:
    case PT_INSTR:
    case PT_LOCATE:
    case PT_POSITION:
    case PT_STRCMP:
    case PT_IF:
    case PT_FIELD:
    case PT_REVERSE:
    case PT_CONNECT_BY_ROOT:
    case PT_PRIOR:
    case PT_QPRIOR:
    case PT_INDEX_PREFIX:
    case PT_MINUS:
      return true;
    default:
      return false;
    }
  return false;
}

/*
 * pt_get_collation_info () - get the collation info of parse tree node
 *
 *   return: true if node has collation
 *   node(in): a parse tree node
 *   coll_infer(out): collation inference data
 */
bool
pt_get_collation_info (const PT_NODE * node, PT_COLL_INFER * coll_infer)
{
  bool has_collation = false;

  assert (node != NULL);
  assert (coll_infer != NULL);

  coll_infer->coerc_level = PT_COLLATION_NOT_COERC;
  coll_infer->codeset = LANG_COERCIBLE_CODESET;
  coll_infer->coll_id = LANG_COERCIBLE_COLL;
  coll_infer->can_force_cs = false;

  if (node->data_type != NULL)
    {
      if (PT_HAS_COLLATION (node->type_enum))
	{
	  coll_infer->coll_id = node->data_type->info.data_type.collation_id;
	  coll_infer->codeset = (INTL_CODESET) node->data_type->info.data_type.units;
	  has_collation = true;

	  if (node->data_type->info.data_type.collation_flag == TP_DOMAIN_COLL_LEAVE)
	    {
	      coll_infer->can_force_cs = true;
	    }
	}
    }
  else if (node->expected_domain != NULL)
    {
      if (TP_TYPE_HAS_COLLATION (TP_DOMAIN_TYPE (node->expected_domain)))
	{
	  coll_infer->coll_id = TP_DOMAIN_COLLATION (node->expected_domain);
	  coll_infer->codeset = TP_DOMAIN_CODESET (node->expected_domain);
	  has_collation = true;

	  if (TP_DOMAIN_COLLATION_FLAG (node->expected_domain) == TP_DOMAIN_COLL_LEAVE)
	    {
	      coll_infer->can_force_cs = true;
	    }
	}
    }
  else if (node->type_enum == PT_TYPE_MAYBE || (node->node_type == PT_VALUE && PT_HAS_COLLATION (node->type_enum)))
    {
      coll_infer->coll_id = LANG_SYS_COLLATION;
      coll_infer->codeset = LANG_SYS_CODESET;
      has_collation = true;

      if (node->type_enum == PT_TYPE_MAYBE)
	{
	  coll_infer->can_force_cs = true;
	}
    }

  if (has_collation && PT_HAS_COLLATION_MODIFIER (node))
    {
      LANG_COLLATION *lc = lang_get_collation (PT_GET_COLLATION_MODIFIER (node));

      assert (lc != NULL);

      coll_infer->coll_id = PT_GET_COLLATION_MODIFIER (node);

      if (node->data_type != NULL)
	{
	  assert (node->data_type->info.data_type.units == lc->codeset);
	}
      else if (node->expected_domain != NULL)
	{
	  assert (TP_DOMAIN_CODESET (node->expected_domain) == lc->codeset);
	}

      coll_infer->coerc_level = PT_COLLATION_NOT_COERC;
      coll_infer->can_force_cs = false;
      return has_collation;
    }

  switch (node->node_type)
    {
    case PT_VALUE:
      if (coll_infer->coll_id == LANG_COLL_BINARY)
	{
	  coll_infer->coerc_level = PT_COLLATION_L4_BINARY_COERC;
	}
      else if (LANG_IS_COERCIBLE_COLL (coll_infer->coll_id))
	{
	  coll_infer->coerc_level = PT_COLLATION_L4_BIN_COERC;
	}
      else
	{
	  coll_infer->coerc_level = PT_COLLATION_L4_COERC;
	}
      break;

    case PT_HOST_VAR:
      coll_infer->coerc_level = PT_COLLATION_FULLY_COERC;
      coll_infer->can_force_cs = true;
      break;

    case PT_EXPR:
      if (node->info.expr.op == PT_CURRENT_USER || node->info.expr.op == PT_USER || node->info.expr.op == PT_DATABASE
	  || node->info.expr.op == PT_SCHEMA || node->info.expr.op == PT_VERSION)
	{
	  coll_infer->coerc_level = PT_COLLATION_L3_COERC;
	  break;
	}

      if (node->info.expr.op == PT_EVALUATE_VARIABLE || node->info.expr.op == PT_DEFINE_VARIABLE)
	{
	  coll_infer->coerc_level = PT_COLLATION_FULLY_COERC;
	  break;
	}

      if (node->info.expr.op == PT_CAST && PT_EXPR_INFO_IS_FLAGED (node, PT_EXPR_INFO_CAST_SHOULD_FOLD))
	{
	  PT_COLL_INFER coll_infer_dummy;
	  /* collation and codeset of wrapped CAST, but get coercibility from original node */
	  pt_get_collation_info (node->info.expr.arg1, &coll_infer_dummy);
	  coll_infer->coerc_level = coll_infer_dummy.coerc_level;

	  if (!PT_HAS_COLLATION (node->info.expr.arg1->type_enum) && node->info.expr.arg1->type_enum != PT_TYPE_MAYBE)
	    {
	      coll_infer->can_force_cs = true;
	    }
	  break;
	}
      [[fallthrough]];
    case PT_SELECT:
    case PT_UNION:
    case PT_DIFFERENCE:
    case PT_INTERSECTION:
    case PT_FUNCTION:
    case PT_METHOD_CALL:
      if (coll_infer->coll_id == LANG_COLL_BINARY)
	{
	  coll_infer->coerc_level = PT_COLLATION_L2_BINARY_COERC;
	}
      else if (LANG_IS_COERCIBLE_COLL (coll_infer->coll_id))
	{
	  coll_infer->coerc_level = PT_COLLATION_L2_BIN_COERC;
	}
      else
	{
	  coll_infer->coerc_level = PT_COLLATION_L2_COERC;
	}
      break;

    case PT_NAME:
      if (PT_NAME_INFO_IS_FLAGED (node, PT_NAME_GENERATED_DERIVED_SPEC))
	{
	  if (coll_infer->coll_id == LANG_COLL_BINARY)
	    {
	      coll_infer->coerc_level = PT_COLLATION_L2_BINARY_COERC;
	    }
	  else if (LANG_IS_COERCIBLE_COLL (coll_infer->coll_id))
	    {
	      coll_infer->coerc_level = PT_COLLATION_L2_BIN_COERC;
	    }
	  else
	    {
	      coll_infer->coerc_level = PT_COLLATION_L2_COERC;
	    }
	  break;
	}
      else if (pt_is_input_parameter (node) || node->type_enum == PT_TYPE_MAYBE)
	{
	  coll_infer->coerc_level = PT_COLLATION_L5_COERC;
	  break;
	}
      [[fallthrough]];
    case PT_DOT_:
      if (coll_infer->coll_id == LANG_COLL_BINARY)
	{
	  coll_infer->coerc_level = PT_COLLATION_L1_ISO_BIN_COERC;
	}
      else if (LANG_IS_COERCIBLE_COLL (coll_infer->coll_id))
	{
	  coll_infer->coerc_level = PT_COLLATION_L1_BIN_COERC;
	}
      else
	{
	  coll_infer->coerc_level = PT_COLLATION_L1_COERC;
	}
      break;

    default:
      coll_infer->coerc_level = PT_COLLATION_NOT_COERC;
    }

  return has_collation;
}

/*
 * pt_get_collation_info_for_collection_type () - get the collation info of a
 *	    parse tree node with collection type
 *
 *   return:  NO_COLLATION = node doesn't have collation;
 *	      HAS_COLLATION = node has collation
 *	      ERROR_COLLATION = node has multiple component types with
 *	      collation and collations are not compatible
 *
 *   parser(in)
 *   node(in): a parse tree node
 *   coll_infer(out): collation inference data
 *
 */
static COLLATION_RESULT
pt_get_collation_info_for_collection_type (PARSER_CONTEXT * parser, const PT_NODE * node, PT_COLL_INFER * coll_infer)
{
  bool has_collation = false;
  bool is_collection_of_collection = false;
  bool first_element = true;
  int status_inner_collection;

  assert (node != NULL);
  assert (coll_infer != NULL);

  coll_infer->coerc_level = PT_COLLATION_NOT_COERC;
  coll_infer->codeset = LANG_COERCIBLE_CODESET;
  coll_infer->coll_id = LANG_COERCIBLE_COLL;
  coll_infer->can_force_cs = false;

  if (node->node_type == PT_HOST_VAR && node->expected_domain != NULL
      && TP_IS_SET_TYPE (TP_DOMAIN_TYPE (node->expected_domain)))
    {
      coll_infer->coerc_level = PT_COLLATION_FULLY_COERC;
      coll_infer->can_force_cs = true;
      return HAS_COLLATION;
    }

  assert (PT_IS_COLLECTION_TYPE (node->type_enum));

  if (node->data_type != NULL)
    {
      const PT_NODE *current_set_node = node;

      /* if node is a collection of collection, advance to the first element of it */
      if ((node->node_type == PT_FUNCTION) && (node->info.function.arg_list != NULL))
	{
	  if (((node->info.function.function_type == F_TABLE_SET)
	       || (node->info.function.function_type == F_TABLE_MULTISET)
	       || (node->info.function.function_type == F_TABLE_SEQUENCE))
	      && (node->info.function.arg_list->node_type == PT_SELECT))
	    {
	      current_set_node = node->info.function.arg_list->info.query.q.select.list;
	      is_collection_of_collection = true;
	    }
	  else if ((node->info.function.function_type == F_SET) || (node->info.function.function_type == F_MULTISET)
		   || (node->info.function.function_type == F_SEQUENCE))
	    {
	      current_set_node = node->info.function.arg_list;
	      is_collection_of_collection = true;
	    }
	}
      else if ((node->node_type == PT_VALUE) && (PT_IS_COLLECTION_TYPE (node->type_enum)))
	{
	  current_set_node = node->info.value.data_value.set;
	  is_collection_of_collection = true;
	}
      else if ((node->node_type == PT_SELECT) && (PT_IS_COLLECTION_TYPE (node->type_enum)))
	{
	  current_set_node = node->info.query.q.select.list;
	  is_collection_of_collection = true;
	}

      if (is_collection_of_collection)
	{
	  /* the elements of the collection and their collations: pt_get_collation_of_collection () goes through the
	   * whole list from the node it gets, so one call from the head does it -- a call per element went through the
	   * rest of the list again each time, N^2 / 2 nodes, most of the compile of an IN list of thousands of values
	   * (CBRD-28751) */
	  status_inner_collection =
	    pt_get_collation_of_collection (parser, current_set_node, coll_infer, true, &first_element);

	  if (status_inner_collection == HAS_COLLATION)
	    {
	      has_collation = true;
	    }
	  else if (status_inner_collection == ERROR_COLLATION)
	    {
	      goto error;
	    }
	}
      else
	{
	  status_inner_collection =
	    pt_get_collation_of_collection (parser, current_set_node->data_type, coll_infer, false, &first_element);

	  if (status_inner_collection == HAS_COLLATION)
	    {
	      has_collation = true;
	    }
	  else if (status_inner_collection == ERROR_COLLATION)
	    {
	      goto error;
	    }
	}
    }
  else
    {
      if (node->node_type == PT_FUNCTION && node->info.function.arg_list != NULL
	  && node->info.function.arg_list->type_enum == PT_TYPE_MAYBE)
	{
	  /* charset and collation of system */
	  has_collation = true;

	  if (node->info.function.function_type == F_SET || node->info.function.function_type == F_MULTISET
	      || node->info.function.function_type == F_SEQUENCE)
	    {
	      coll_infer->can_force_cs = true;
	      coll_infer->coerc_level = PT_COLLATION_L5_COERC;
	      coll_infer->codeset = LANG_COERCIBLE_CODESET;
	      coll_infer->coll_id = LANG_COERCIBLE_COLL;
	      return HAS_COLLATION;
	    }
	}
    }

  if (!has_collation)
    {
      return NO_COLLATION;
    }

  if (has_collation && PT_HAS_COLLATION_MODIFIER (node))
    {
      LANG_COLLATION *lc = lang_get_collation (PT_GET_COLLATION_MODIFIER (node));

      assert (lc != NULL);

      coll_infer->coll_id = PT_GET_COLLATION_MODIFIER (node);

      assert (coll_infer->codeset == lc->codeset);

      coll_infer->coerc_level = PT_COLLATION_NOT_COERC;
      return HAS_COLLATION;
    }

  switch (node->node_type)
    {
    case PT_VALUE:
      assert (has_collation);
      if (coll_infer->coll_id == LANG_COLL_BINARY)
	{
	  coll_infer->coerc_level = PT_COLLATION_L4_BINARY_COERC;
	}
      else if (LANG_IS_COERCIBLE_COLL (coll_infer->coll_id))
	{
	  coll_infer->coerc_level = PT_COLLATION_L4_BIN_COERC;
	}
      else
	{
	  coll_infer->coerc_level = PT_COLLATION_L4_COERC;
	}
      break;

    case PT_HOST_VAR:
      assert (has_collation);
      coll_infer->coerc_level = PT_COLLATION_FULLY_COERC;
      break;

    case PT_EXPR:
    case PT_FUNCTION:
    case PT_SELECT:
    case PT_UNION:
    case PT_DIFFERENCE:
    case PT_INTERSECTION:
      if ((!has_collation && LANG_SYS_COLLATION == LANG_COLL_BINARY) || (coll_infer->coll_id == LANG_COLL_BINARY))
	{
	  coll_infer->coerc_level = PT_COLLATION_L2_BINARY_COERC;
	}
      else if (!has_collation || LANG_IS_COERCIBLE_COLL (coll_infer->coll_id))
	{
	  coll_infer->coerc_level = PT_COLLATION_L2_BIN_COERC;
	}
      else
	{
	  coll_infer->coerc_level = PT_COLLATION_L2_COERC;
	}
      break;

    case PT_NAME:
    case PT_DOT_:
      assert (has_collation);
      if (coll_infer->coll_id == LANG_COLL_BINARY)
	{
	  coll_infer->coerc_level = PT_COLLATION_L1_ISO_BIN_COERC;
	}
      else if (LANG_IS_COERCIBLE_COLL (coll_infer->coll_id))
	{
	  coll_infer->coerc_level = PT_COLLATION_L1_BIN_COERC;
	}
      else
	{
	  coll_infer->coerc_level = PT_COLLATION_L1_COERC;
	}
      break;

    case PT_DATA_TYPE:
      /* the data type of a collection element that is a collection: the caller, pt_get_collation_of_collection (),
       * reads only its collation and codeset */
      break;

    default:
      assert (!has_collation);
      coll_infer->coerc_level = PT_COLLATION_NOT_COERC;
    }

  return has_collation ? HAS_COLLATION : NO_COLLATION;

error:
  PT_ERRORm (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_COLLECTION_EL_COLLATION_ERROR);

  return ERROR_COLLATION;
}

/*
 *  pt_get_collation_of_collection () - get the collation info of a
 *	    parse tree node with a collection type
 *
 *   return:  NO_COLLATION = node doesn't have collation;
 *	      HAS_COLLATION = node has collation
 *	      ERROR_COLLATION = node has multiple component types with
 *	      collation and collations are not compatible
 *
 *   parser(in)
 *   node(in): a parse tree node
 *   coll_infer(out): collation inference data
 *   is_inner_collection(in): the node is an inner collection (inside
 *   another collection)
 *   first_element(in/out): is this the first element of the outer collection
 *   (of all of the collections of collection)
 *
 */
static COLLATION_RESULT
pt_get_collation_of_collection (PARSER_CONTEXT * parser, const PT_NODE * node, PT_COLL_INFER * coll_infer,
				const bool is_inner_collection, bool * is_first_element)
{
  const PT_NODE *current_node;
  bool has_collation = false;

  /* check all collatable types of collection */
  while (node != NULL)
    {
      if (is_inner_collection)
	{
	  current_node = node->data_type;
	}
      else
	{
	  current_node = node;
	}

      if (current_node != NULL)
	{
	  if (PT_IS_COLLECTION_TYPE (node->type_enum))
	    {
	      PT_COLL_INFER coll_infer_elem;
	      int status;

	      status = pt_get_collation_info_for_collection_type (parser, node, &coll_infer_elem);

	      if (status == HAS_COLLATION)
		{
		  has_collation = true;
		}
	      else if (status == ERROR_COLLATION)
		{
		  goto error;
		}

	      if (*is_first_element)
		{
		  coll_infer->coll_id = coll_infer_elem.coll_id;
		  coll_infer->codeset = coll_infer_elem.codeset;
		  *is_first_element = false;
		}
	      else if ((coll_infer_elem.coll_id != coll_infer->coll_id)
		       || (coll_infer_elem.codeset != coll_infer->codeset))
		{
		  /* error : different collations in same collection */
		  goto error;
		}
	    }
	  else if (PT_HAS_COLLATION (current_node->type_enum))
	    {
	      assert (current_node->node_type == PT_DATA_TYPE);

	      has_collation = true;
	      if (*is_first_element)
		{
		  coll_infer->codeset = (INTL_CODESET) current_node->info.data_type.units;
		  coll_infer->coll_id = current_node->info.data_type.collation_id;
		  *is_first_element = false;
		}
	      else if ((coll_infer->coll_id != current_node->info.data_type.collation_id)
		       || (coll_infer->codeset != current_node->info.data_type.units))
		{
		  /* error : different collations in same collection */
		  goto error;
		}
	    }
	}
      node = node->next;
    }

  return has_collation ? HAS_COLLATION : NO_COLLATION;

error:
  PT_ERRORm (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_COLLECTION_EL_COLLATION_ERROR);

  return ERROR_COLLATION;
}

/*
 *  pt_coerce_node_collection_of_collection () - changes the collation of a
 *					       collection type parse tree node
 *
 *   return: parse node after coercion
 *   parser(in)
 *   node(in): a parse tree node
 *   coll_id(in): collation
 *   codeset(in): codeset
 *   force_mode(in): true if codeset and collation have to forced
 *   use_collate_modifier(in): true if collation coercion should be done using
 *			       a COLLATE expression modifier
 *   wrap_type_for_maybe(in): type to use for wrap with cast when current type
 *			      is uncertain (PT_TYPE_MAYBE)
 *   wrap_type_collection(in): collection type to use for wrap with cast when
 *			       current type is uncertain; if this value is not
 *			       of collection type, then the wrap is without
 *			       a collection
 */
static PT_NODE *
pt_coerce_node_collection_of_collection (PARSER_CONTEXT * parser, PT_NODE * node, const int coll_id,
					 const INTL_CODESET codeset, bool force_mode, bool use_collate_modifier,
					 PT_TYPE_ENUM wrap_type_for_maybe, PT_TYPE_ENUM wrap_type_collection)
{
  PT_NODE *current_set_node = NULL, *prev_node = NULL, *save_next = NULL;
  bool is_collection_of_collection = false;

  if (node->data_type != NULL)
    {
      /* if node is a collection of collection, advance to the first element of it */
      if ((node->node_type == PT_FUNCTION) && (node->info.function.arg_list != NULL))
	{
	  if (((node->info.function.function_type == F_TABLE_SET)
	       || (node->info.function.function_type == F_TABLE_MULTISET)
	       || (node->info.function.function_type == F_TABLE_SEQUENCE))
	      && (node->info.function.arg_list->node_type == PT_SELECT))
	    {
	      current_set_node = node->info.function.arg_list->info.query.q.select.list;
	      is_collection_of_collection = true;
	    }
	  else if ((node->info.function.function_type == F_SET) || (node->info.function.function_type == F_MULTISET)
		   || (node->info.function.function_type == F_SEQUENCE))
	    {
	      current_set_node = node->info.function.arg_list;
	      is_collection_of_collection = true;
	    }
	}
      else if ((node->node_type == PT_VALUE) && (PT_IS_COLLECTION_TYPE (node->type_enum)))
	{
	  current_set_node = node->info.value.data_value.set;
	  is_collection_of_collection = true;
	}

      if (is_collection_of_collection == true)
	{
	  assert (current_set_node != NULL);
	  /* change the elements of the collection by applying the new collation to them */
	  while (current_set_node != NULL)
	    {
	      save_next = current_set_node->next;

	      current_set_node =
		pt_coerce_node_collation (parser, current_set_node, coll_id, codeset, force_mode, use_collate_modifier,
					  wrap_type_for_maybe, wrap_type_collection);

	      if (current_set_node != NULL)
		{
		  if (prev_node == NULL)
		    {
		      if ((node->node_type == PT_FUNCTION) && (node->info.function.arg_list != NULL))
			{
			  if (((node->info.function.function_type == F_TABLE_SET)
			       || (node->info.function.function_type == F_TABLE_MULTISET)
			       || (node->info.function.function_type == F_TABLE_SEQUENCE))
			      && (node->info.function.arg_list->node_type == PT_SELECT))
			    {
			      node->info.function.arg_list->info.query.q.select.list = current_set_node;
			    }
			  else if ((node->info.function.function_type == F_SET)
				   || (node->info.function.function_type == F_MULTISET)
				   || (node->info.function.function_type == F_SEQUENCE))
			    {
			      node->info.function.arg_list = current_set_node;
			    }
			}
		      else if ((node->node_type == PT_VALUE) && (PT_IS_COLLECTION_TYPE (node->type_enum)))
			{
			  node->info.value.data_value.set = current_set_node;
			}
		    }
		  else
		    {
		      assert (prev_node != NULL);
		      prev_node->next = current_set_node;
		    }

		  current_set_node->next = save_next;
		}
	      else
		{
		  assert (current_set_node == NULL);
		  goto cannot_coerce;
		}
	      prev_node = current_set_node;
	      current_set_node = current_set_node->next;
	    }			/* while (current_set_node != NULL) */

	  if (node->node_type == PT_VALUE)
	    {
	      node->info.value.db_value_is_initialized = 0;
	      (void) pt_value_to_db (parser, node);
	    }
	}			/* if (is_collection_of_collection == true) */
    }

  return node;

cannot_coerce:
  if (codeset != LANG_COERCIBLE_CODESET || !LANG_IS_COERCIBLE_COLL (coll_id))
    {
      return NULL;
    }
  return node;
}

/*
 * pt_coerce_node_collation () - changes the collation of parse tree node
 *
 *   return: parse node after coercion
 *   node(in): a parse tree node
 *   coll_id(in): collation
 *   codeset(in): codeset
 *   force_mode(in): true if codeset and collation have to forced
 *   use_collate_modifier(in): true if collation coercion should be done using
 *			       a COLLATE expression modifier
 *   wrap_type_for_maybe(in): type to use for wrap with cast when current type
 *			      is uncertain (PT_TYPE_MAYBE)
 *   wrap_type_collection(in): collection type to use for wrap with cast when
 *			       current type is uncertain; if this value is not
 *			       of collection type, then the wrap is without
 *			       a collection
 *
 *  Note : 'force_mode' controlls how new collation and charset are applied:
 *	   When 'force_mode' in set, collation and charset are forced;
 *	   if not set, and codeset change is detected, then collation
 *	   coercion will require a CAST (wrap with cast) or a value coerce
 *	   in order to ensure charset conversion. If charset doesn't change,
 *	   it is safe to force directly the new collation.
 *	   When 'node' is an argument of an expression 'force_mode' is false;
 *	   'force_mode' is on when 'node' is a result (expression) : for this
 *	   case it is assumed the algorithm ensures the result's collation and
 *	   codeset by previously applying the coercion on its arguments.
 *
 *	   use_collate_modifier : if true and wrap_with_cast is done, the
 *	   CAST operator is flagged with PT_EXPR_INFO_CAST_COLL_MODIFIER; this
 *	   flag is set only when CAST operation does not change charset, but
 *	   only collation; this kind of CAST is not transformed into T_CAST
 *	   during XASL generation, but into a flagged REGU_VARIABLE which
 *	   "knows" to "update" its collation after "fetch". See usage of
 *	   REGU_VARIABLE_APPLY_COLLATION flag.
 *
 */
PT_NODE *
pt_coerce_node_collation (PARSER_CONTEXT * parser, PT_NODE * node, const int coll_id, const INTL_CODESET codeset,
			  bool force_mode, bool use_collate_modifier, PT_TYPE_ENUM wrap_type_for_maybe,
			  PT_TYPE_ENUM wrap_type_collection)
{
  PT_NODE_TYPE original_node_type;
  PT_NODE *wrap_dt;
  PT_NODE *collection_node;
  bool preset_hv_in_collection = false;
  bool is_string_literal = false;

  assert (node != NULL);

  wrap_dt = NULL;

  collection_node =
    pt_coerce_node_collection_of_collection (parser, node, coll_id, codeset, force_mode, use_collate_modifier,
					     wrap_type_for_maybe, wrap_type_collection);
  if (collection_node != node)
    {
      return collection_node;
    }

  original_node_type = node->node_type;
  switch (node->node_type)
    {
    case PT_NAME:
    case PT_DOT_:
      if (node->type_enum == PT_TYPE_MAYBE)
	{
	  /* wrap with cast */
	  wrap_dt = parser_new_node (parser, PT_DATA_TYPE);
	  if (wrap_dt == NULL)
	    {
	      goto cannot_coerce;
	    }

	  assert (PT_IS_CHAR_STRING_TYPE (wrap_type_for_maybe));

	  wrap_dt->type_enum = wrap_type_for_maybe;
	  wrap_dt->info.data_type.precision = TP_FLOATING_PRECISION_VALUE;
	  wrap_dt->info.data_type.collation_id = coll_id;
	  wrap_dt->info.data_type.units = codeset;
	  wrap_dt->info.data_type.collation_flag = TP_DOMAIN_COLL_ENFORCE;
	  force_mode = false;
	}
      else if (!PT_HAS_COLLATION (node->type_enum) && !PT_IS_COLLECTION_TYPE (node->type_enum))
	{
	  goto cannot_coerce;
	}
      break;
    case PT_EXPR:
    case PT_SELECT:
    case PT_FUNCTION:
    case PT_METHOD_CALL:
    case PT_UNION:
    case PT_INTERSECTION:
    case PT_DIFFERENCE:
      if (!PT_HAS_COLLATION (node->type_enum) && !PT_IS_COLLECTION_TYPE (node->type_enum)
	  && node->type_enum != PT_TYPE_MAYBE)
	{
	  goto cannot_coerce;
	}

      if ((node->data_type == NULL && node->type_enum == PT_TYPE_MAYBE)
	  || (PT_IS_COLLECTION_TYPE (node->type_enum) && node->node_type == PT_FUNCTION))
	{
	  /* wrap with cast */
	  wrap_dt = parser_new_node (parser, PT_DATA_TYPE);
	  if (wrap_dt == NULL)
	    {
	      goto cannot_coerce;
	    }

	  assert (PT_IS_CHAR_STRING_TYPE (wrap_type_for_maybe));

	  wrap_dt->type_enum = wrap_type_for_maybe;
	  wrap_dt->info.data_type.precision = TP_FLOATING_PRECISION_VALUE;
	  wrap_dt->info.data_type.collation_id = coll_id;
	  wrap_dt->info.data_type.units = codeset;
	  wrap_dt->info.data_type.collation_flag = TP_DOMAIN_COLL_ENFORCE;
	  force_mode = false;
	}
      break;
    case PT_VALUE:
      if (!PT_HAS_COLLATION (node->type_enum) && !PT_IS_COLLECTION_TYPE (node->type_enum))
	{
	  /* CBRD-28066: a value without a collation - a NUMERIC literal carries its precision in a data type - keeps
	   * it, as an element of a collection whose collation is applied to its elements */
	  return node;
	}
      if (node->data_type == NULL && PT_HAS_COLLATION (node->type_enum) && coll_id != LANG_SYS_COLLATION)
	{
	  /* create a data type */
	  node->data_type = parser_new_node (parser, PT_DATA_TYPE);
	  if (node->data_type == NULL)
	    {
	      goto cannot_coerce;
	    }

	  node->data_type->type_enum = node->type_enum;
	  node->data_type->info.data_type.precision = TP_FLOATING_PRECISION_VALUE;
	  node->data_type->info.data_type.collation_id = LANG_SYS_COLLATION;
	  node->data_type->info.data_type.units = LANG_SYS_CODESET;
	}
      break;
    case PT_HOST_VAR:
      if (node->type_enum == PT_TYPE_MAYBE && node->expected_domain == NULL)
	{
	  TP_DOMAIN *dom_hv;
	  DB_TYPE exp_db_type;

	  assert (PT_IS_CHAR_STRING_TYPE (wrap_type_for_maybe));

	  if (PT_IS_COLLECTION_TYPE (wrap_type_collection))
	    {
	      exp_db_type = pt_type_enum_to_db (wrap_type_collection);
	      dom_hv = tp_domain_resolve_default (exp_db_type);
	    }
	  else
	    {
	      exp_db_type = pt_type_enum_to_db (wrap_type_for_maybe);
	      dom_hv = tp_domain_resolve_default_w_coll (exp_db_type, coll_id, TP_DOMAIN_COLL_ENFORCE);
	    }
	  dom_hv = tp_domain_cache (dom_hv);
	  SET_EXPECTED_DOMAIN (node, dom_hv);
	}
      else if (node->info.host_var.typed_by_value && PT_IS_CHAR_STRING_TYPE (node->type_enum)
	       && node->expected_domain == NULL && node->data_type != NULL
	       && (node->data_type->info.data_type.collation_id != coll_id
		   || node->data_type->info.data_type.units != codeset))
	{
	  /* CBRD-25678: a host variable typed by its value (pt_type_host_var_by_value) is sent in the codeset and
	   * collation of its value, as a string literal is written in its own: wrap it with a cast as the literal is
	   * wrapped. Its position stays value-typed (no expected domain), so the plan serves values of any length. */
	  wrap_dt = parser_new_node (parser, PT_DATA_TYPE);
	  if (wrap_dt == NULL)
	    {
	      goto cannot_coerce;
	    }
	  wrap_dt->type_enum = node->type_enum;
	  wrap_dt->info.data_type.precision = TP_FLOATING_PRECISION_VALUE;
	  wrap_dt->info.data_type.collation_id = coll_id;
	  wrap_dt->info.data_type.units = codeset;
	  wrap_dt->info.data_type.collation_flag = TP_DOMAIN_COLL_NORMAL;
	  force_mode = false;
	}
      break;
    default:
      /* by default, no not coerce */
      goto cannot_coerce;
    }

  if (node->node_type == PT_VALUE && PT_IS_CHAR_STRING_TYPE (node->type_enum)
      && node->info.value.is_collate_allowed == false)
    {
      is_string_literal = true;
    }

  if (node->data_type != NULL || wrap_dt != NULL)
    {
      assert (PT_IS_COLLECTION_TYPE (node->type_enum) || PT_HAS_COLLATION (node->type_enum)
	      || node->type_enum == PT_TYPE_MAYBE);

      if (PT_IS_COLLECTION_TYPE (node->type_enum))
	{
	  PT_NODE *dt_node;
	  PT_NODE *dt = NULL, *arg;
	  bool apply_wrap_cast = false;

	  if (node->data_type == NULL)
	    {
	      assert (wrap_dt != NULL);
	      /* collection without data type : any (?, ?) */
	      node->data_type = wrap_dt;
	      force_mode = true;
	      preset_hv_in_collection = true;
	    }

	  assert (node->data_type != NULL);
	  dt_node = node->data_type;

	  /* check if wrap with cast is necessary */
	  if (!force_mode || node->node_type != PT_EXPR || node->info.expr.op != PT_CAST)
	    {
	      do
		{
		  if (PT_HAS_COLLATION (dt_node->type_enum) && dt_node->info.data_type.collation_id != coll_id)
		    {
		      apply_wrap_cast = true;
		      break;
		    }

		  dt_node = dt_node->next;
		}
	      while (dt_node != NULL);

	      if (apply_wrap_cast == false && node->node_type == PT_FUNCTION
		  && ((node->info.function.function_type == F_MULTISET) || (node->info.function.function_type == F_SET)
		      || (node->info.function.function_type == F_SEQUENCE)))
		{
		  arg = node->info.function.arg_list;
		  do
		    {
		      if ((PT_HAS_COLLATION (arg->type_enum) && arg->data_type != NULL
			   && (arg->data_type->info.data_type.collation_id != coll_id))
			  || (arg->type_enum == PT_TYPE_MAYBE && arg->node_type != PT_HOST_VAR))
			{
			  apply_wrap_cast = true;
			  break;
			}

		      arg = arg->next;
		    }
		  while (arg != NULL);
		}
	    }

	  if (apply_wrap_cast)
	    {
	      dt = parser_copy_tree_list (parser, node->data_type);
	      dt_node = dt;
	    }
	  else
	    {
	      dt_node = node->data_type;
	    }

	  /* apply new collation and codeset for all collatable sub-types */
	  do
	    {
	      if (PT_HAS_COLLATION (dt_node->type_enum))
		{
		  dt_node->info.data_type.collation_id = coll_id;
		  dt_node->info.data_type.units = (int) codeset;
		  if (!PT_IS_COLLECTION_TYPE (node->type_enum))
		    {
		      dt_node->info.data_type.collation_flag = TP_DOMAIN_COLL_ENFORCE;
		    }
		  else
		    {
		      dt_node->info.data_type.collation_flag = TP_DOMAIN_COLL_NORMAL;
		    }
		}

	      dt_node = dt_node->next;
	    }
	  while (dt_node != NULL);

	  if (apply_wrap_cast)
	    {
	      node = pt_wrap_collection_with_cast_op (parser, node, node->type_enum, dt, true, false);
	      /* flag PT_EXPR_INFO_CAST_COLL_MODIFIER is not set here; COLLATE modifier is not supported for this
	       * context */
	    }
	  else if (dt != NULL)
	    {
	      parser_free_node (parser, dt);
	    }
	}
      else if (PT_HAS_COLLATION (node->type_enum) || node->type_enum == PT_TYPE_MAYBE)
	{
	  /* We wrap with cast when: - force_mode is disabled (we apply new collation on existing node), and - it is a
	   * string literal node with different codeset - it is a other node type with differrent collation - it is not
	   * a CAST expression - it is not HOST_VAR node, unless the host variable is typed by its value (CBRD-25678,
	   * wrap_dt made above) */
	  if (!force_mode
	      && ((node->data_type != NULL
		   && ((is_string_literal == false && node->data_type->info.data_type.collation_id != coll_id)
		       || node->data_type->info.data_type.units != codeset)) || wrap_dt != NULL)
	      && (node->node_type != PT_EXPR || node->info.expr.op != PT_CAST
		  || pt_cast_needs_wrap_for_collation (node, codeset))
	      && (node->node_type != PT_HOST_VAR || node->info.host_var.typed_by_value))
	    {
	      if (wrap_dt == NULL)
		{
		  wrap_dt = parser_copy_tree_list (parser, node->data_type);
		  wrap_dt->info.data_type.collation_id = coll_id;
		  wrap_dt->info.data_type.units = (int) codeset;
		  wrap_dt->info.data_type.collation_flag = TP_DOMAIN_COLL_NORMAL;
		}
	      if (node->node_type == PT_VALUE && codeset == INTL_CODESET_RAW_BYTES
		  && node->data_type->info.data_type.units != INTL_CODESET_RAW_BYTES)
		{
		  /* cannot have values of ENUM type here */
		  assert (PT_IS_CHAR_STRING_TYPE (node->type_enum));
		  /* converting from multibyte charset to binary charset, may truncate the string data (precision is
		   * kept); this workaround ensures that new precision (after charset conversion) grows to the size in
		   * bytes of original data: conversion rule from multibyte charset to binary is to reinterpret the
		   * bytes as binary characters. */
		  if (node->info.value.data_value.str != NULL)
		    {
		      wrap_dt->info.data_type.precision = node->info.value.data_value.str->length;
		    }
		  else if (node->info.value.db_value_is_initialized)
		    {
		      wrap_dt->info.data_type.precision = db_get_string_size (&(node->info.value.db_value));
		    }
		}

	      if (node->node_type == PT_SELECT || node->node_type == PT_DIFFERENCE || node->node_type == PT_INTERSECTION
		  || node->node_type == PT_UNION)
		{
		  PT_NODE *select_list;
		  int nb_select_list;

		  if (node->node_type == PT_SELECT)
		    {
		      select_list = node->info.query.q.select.list;
		    }
		  else
		    {
		      /* It is enough to count the number of select list items from one of the
		       * union/intersect/difference arguments. If they would be different, this code would not be
		       * reached, an arg incompatibility is thrown before. Because of the left side recursivity of
		       * table ops, arg2 is always a PT_SELECT. */
		      PT_NODE *union_arg2 = node->info.query.q.union_.arg2;
		      assert (union_arg2->node_type == PT_SELECT);
		      select_list = union_arg2->info.query.q.select.list;
		    }

		  nb_select_list = pt_length_of_list (select_list);
		  if (nb_select_list != 1)
		    {
		      goto cannot_coerce;
		    }
		  if (pt_wrap_select_list_with_cast_op (parser, node, wrap_dt->type_enum,
							wrap_dt->info.data_type.precision,
							wrap_dt->info.data_type.dec_precision, wrap_dt,
							true) != NO_ERROR)
		    {
		      goto cannot_coerce;
		    }
		  /* flag PT_EXPR_INFO_CAST_COLL_MODIFIER is not set here; COLLATE modifier is not supported for this
		   * context */
		}
	      else
		{
		  bool cast_should_fold = false;

		  if (node->node_type == PT_VALUE)
		    {
		      if (is_string_literal == false && node->data_type
			  && codeset == node->data_type->info.data_type.units)
			{
			  /* force using COLLATE modifier for VALUEs when codeset is not changed */
			  use_collate_modifier = true;
			}
		      else
			{
			  cast_should_fold = true;
			}
		    }

		  node = pt_wrap_with_cast_op (parser, node, wrap_dt->type_enum, wrap_dt->info.data_type.precision,
					       wrap_dt->info.data_type.dec_precision, wrap_dt);
		  if (node != NULL && use_collate_modifier)
		    {
		      assert (node->node_type == PT_EXPR && node->info.expr.op == PT_CAST);
		      PT_EXPR_INFO_SET_FLAG (node, PT_EXPR_INFO_CAST_COLL_MODIFIER);
		      PT_SET_NODE_COLL_MODIFIER (node, coll_id);
		    }

		  if (node != NULL && cast_should_fold)
		    {
		      assert (node->node_type == PT_EXPR && node->info.expr.op == PT_CAST);
		      PT_EXPR_INFO_SET_FLAG (node, PT_EXPR_INFO_CAST_SHOULD_FOLD);
		    }
		}

	      /* 'wrap_dt' is copied in 'pt_wrap_with_cast_op' */
	      parser_free_node (parser, wrap_dt);
	    }
	  else if (node->data_type == NULL)
	    {
	      /* a CAST is not wrapped above, and a COLLATE modifier CAST whose type could not be resolved (an error is
	       * already set, but type checking goes on inside a collection constructor or an IN list) has no data type
	       * to take the collation */
	      goto cannot_coerce;
	    }
	  else
	    {
	      node->data_type->info.data_type.collation_id = coll_id;
	      node->data_type->info.data_type.units = (int) codeset;
	      node->data_type->info.data_type.collation_flag = TP_DOMAIN_COLL_NORMAL;
	    }
	}
    }
  else if (node->expected_domain != NULL && TP_TYPE_HAS_COLLATION (TP_DOMAIN_TYPE (node->expected_domain))
	   && (TP_DOMAIN_COLLATION (node->expected_domain) != coll_id
	       || TP_DOMAIN_COLLATION_FLAG (node->expected_domain) == TP_DOMAIN_COLL_LEAVE))
    {
      TP_DOMAIN *new_domain;

      if (PT_IS_COLLECTION_TYPE (node->type_enum))
	{
	  goto cannot_coerce;
	}

      assert (TP_TYPE_HAS_COLLATION (TP_DOMAIN_TYPE (node->expected_domain)));

      if (node->expected_domain->is_cached)
	{
	  /* create new domain */
	  new_domain = tp_domain_copy (node->expected_domain, false);
	  new_domain->codeset = (unsigned char) codeset;
	  new_domain->collation_id = coll_id;
	  if (node->type_enum == PT_TYPE_MAYBE)
	    {
	      if (TP_DOMAIN_COLLATION_FLAG (node->expected_domain) == TP_DOMAIN_COLL_LEAVE)
		{
		  new_domain->collation_flag = TP_DOMAIN_COLL_NORMAL;
		}
	      else
		{
		  new_domain->collation_flag = TP_DOMAIN_COLL_ENFORCE;
		}
	    }

	  /* the existing 'expected_domain' may have been created for this specific node and cached, it will remain
	   * cached */
	  new_domain = tp_domain_cache (new_domain);
	  node->expected_domain = new_domain;
	}
      else
	{
	  /* safe to change the domain directly */
	  node->expected_domain->codeset = (unsigned char) codeset;
	  node->expected_domain->collation_id = coll_id;
	  if (node->type_enum == PT_TYPE_MAYBE)
	    {
	      if (TP_DOMAIN_COLLATION_FLAG (node->expected_domain) == TP_DOMAIN_COLL_LEAVE)
		{
		  node->expected_domain->collation_flag = TP_DOMAIN_COLL_NORMAL;
		}
	      else
		{
		  node->expected_domain->collation_flag = TP_DOMAIN_COLL_ENFORCE;
		}
	    }
	}
    }
  else if (node->expected_domain != NULL && TP_IS_SET_TYPE (TP_DOMAIN_TYPE (node->expected_domain)))
    {
      /* collection domain */
      TP_DOMAIN *elem_dom;
      TP_DOMAIN *curr_set_dom;
      TP_DOMAIN *new_set_dom;
      TP_DOMAIN *new_elem_dom;
      TP_DOMAIN *save_elem_dom_next;
      DB_TYPE exp_db_type;

      /* add domain of string with expected collation */
      curr_set_dom = node->expected_domain;
      elem_dom = curr_set_dom->setdomain;

      /* copy only parent collection domain */
      curr_set_dom->setdomain = NULL;
      new_set_dom = tp_domain_copy (curr_set_dom, false);
      curr_set_dom->setdomain = elem_dom;
      while (elem_dom != NULL)
	{
	  /* create a new domain from this */
	  save_elem_dom_next = elem_dom->next;
	  elem_dom->next = NULL;
	  new_elem_dom = tp_domain_copy (elem_dom, false);
	  elem_dom->next = save_elem_dom_next;

	  if (TP_IS_CHAR_TYPE (TP_DOMAIN_TYPE (elem_dom)))
	    {
	      /* for string domains overwrite collation */
	      new_elem_dom->collation_id = coll_id;
	      new_elem_dom->codeset = codeset;
	    }

	  tp_domain_add (&(new_set_dom->setdomain), new_elem_dom);
	  elem_dom = elem_dom->next;
	}

      if (PT_IS_CHAR_STRING_TYPE (wrap_type_for_maybe))
	{
	  exp_db_type = pt_type_enum_to_db (wrap_type_for_maybe);
	  /* create an expected domain to force collation */
	  new_elem_dom = tp_domain_resolve_default_w_coll (exp_db_type, coll_id, TP_DOMAIN_COLL_ENFORCE);
	  new_elem_dom = tp_domain_copy (new_elem_dom, false);
	  tp_domain_add (&(new_set_dom->setdomain), new_elem_dom);
	}

      node->expected_domain = tp_domain_cache (new_set_dom);
    }

  switch (node->node_type)
    {
    case PT_VALUE:
      if (node->info.value.db_value_is_initialized && node->data_type != NULL)
	{
	  if (PT_IS_COLLECTION_TYPE (node->type_enum))
	    {
	      int i;
	      DB_VALUE *sub_value = NULL;
	      SETREF *setref = db_get_set (&(node->info.value.db_value));
	      int set_size = setobj_size (setref->set);

	      for (i = 0; i < set_size; i++)
		{
		  setobj_get_element_ptr (setref->set, i, &sub_value);
		  if (sub_value != NULL && TP_IS_CHAR_TYPE (DB_VALUE_TYPE (sub_value)))
		    {
		      db_string_put_cs_and_collation (sub_value, (unsigned char) codeset, coll_id);
		    }
		}
	    }
	  else
	    {
	      assert (PT_IS_CHAR_STRING_TYPE (node->type_enum));
	      db_string_put_cs_and_collation (&(node->info.value.db_value), (unsigned char) codeset, coll_id);
	    }
	}
      break;
    case PT_HOST_VAR:
      if (pt_collation_rule_cast (parser, node, coll_id, codeset))
	{
	  break;
	}
      if (node->expected_domain != NULL)
	{
	  pt_preset_hostvar (parser, node);
	}
      else if (node->data_type != NULL && PT_HAS_COLLATION (node->data_type->type_enum))
	{
	  /* this is a HV from an auto-parametrization */
	  node->data_type->info.data_type.collation_id = coll_id;
	  node->data_type->info.data_type.units = (int) codeset;
	  node->data_type->info.data_type.collation_flag = TP_DOMAIN_COLL_ENFORCE;
	}
      break;
    case PT_FUNCTION:
      if (preset_hv_in_collection)
	{
	  PT_NODE *arg;
	  TP_DOMAIN *dom_hv;
	  DB_TYPE exp_db_type;

	  assert (PT_IS_COLLECTION_TYPE (node->type_enum));

	  arg = node->info.function.arg_list;
	  while (arg != NULL)
	    {
	      /* shortcut: CBRD-27583 records no bind domain for the ENFORCE domain written below for a bind without one
	       * that the rule cast takes instead, so a ?:N reused in an IN collection and in a string context can be
	       * converted unlike its bind converts it; record it (pt_record_host_var_bind_domain) when such a case is
	       * met */
	      if (arg->node_type != PT_HOST_VAR || pt_collation_rule_cast (parser, arg, coll_id, codeset))
		{
		  arg = arg->next;
		  continue;
		}

	      if (arg->expected_domain != NULL)
		{
		  if (!TP_TYPE_HAS_COLLATION (TP_DOMAIN_TYPE (arg->expected_domain))
		      || TP_DOMAIN_COLLATION (arg->expected_domain) == coll_id)
		    {
		      arg = arg->next;
		      continue;
		    }

		  if (arg->expected_domain->is_cached)
		    {
		      /* create new domain */
		      dom_hv = tp_domain_copy (arg->expected_domain, false);
		    }
		  else
		    {
		      dom_hv = arg->expected_domain;
		    }

		  dom_hv->codeset = (unsigned char) codeset;
		  dom_hv->collation_id = coll_id;
		  dom_hv->collation_flag = TP_DOMAIN_COLL_NORMAL;
		}
	      else
		{
		  assert (PT_IS_CHAR_STRING_TYPE (wrap_type_for_maybe));
		  exp_db_type = pt_type_enum_to_db (wrap_type_for_maybe);
		  /* create an expected domain to force collation */
		  dom_hv = tp_domain_resolve_default_w_coll (exp_db_type, coll_id, TP_DOMAIN_COLL_ENFORCE);
		}

	      dom_hv = tp_domain_cache (dom_hv);
	      SET_EXPECTED_DOMAIN (arg, dom_hv);
	      pt_preset_hostvar (parser, arg);
	      arg = arg->next;
	    }
	}
      break;
    case PT_EXPR:
      if (is_string_literal == true && node->node_type == PT_EXPR && node->info.expr.op == PT_CAST)
	{
	  PT_NODE *save_next;
	  /* a PT_VALUE node was wrapped with CAST to change the charset and collation, but the value originated from a
	   * simple string literal which does not allow COLLATE; this forces a charset conversion and print with the
	   * new charset introducer, and without COLLATE */
	  assert (PT_EXPR_INFO_IS_FLAGED (node, PT_EXPR_INFO_CAST_SHOULD_FOLD));
	  save_next = node->next;
	  node->next = NULL;
	  node = pt_fold_const_expr (parser, node, NULL);
	  if (node != NULL)
	    {
	      node->next = save_next;
	      node->info.value.is_collate_allowed = false;
	      node->info.value.print_charset = true;
	      /* print text with new charset */
	      node->info.value.text = NULL;
	      PT_NODE_PRINT_VALUE_TO_TEXT (parser, node);
	    }
	  break;
	}
      /* special case : CAST */
      if (node->info.expr.op == PT_CAST && node->info.expr.cast_type != NULL)
	{
	  /* propagate the collation and codeset to cast */
	  PT_NODE *cast_type = node->info.expr.cast_type;

	  if (PT_IS_COLLECTION_TYPE (cast_type->type_enum))
	    {
	      PT_NODE *dt_node = cast_type->data_type;

	      assert (dt_node != NULL);

	      /* force collation on each collection component */
	      do
		{
		  if (PT_HAS_COLLATION (dt_node->type_enum))
		    {
		      dt_node->info.data_type.collation_id = coll_id;
		      dt_node->info.data_type.units = (int) codeset;
		      if ((original_node_type != PT_EXPR) && (!PT_IS_COLLECTION_TYPE (node->type_enum)))
			{
			  dt_node->info.data_type.collation_flag = TP_DOMAIN_COLL_ENFORCE;
			}
		      else
			{
			  dt_node->info.data_type.collation_flag = TP_DOMAIN_COLL_NORMAL;
			}
		    }

		  dt_node = dt_node->next;
		}
	      while (dt_node != NULL);
	    }
	  else
	    {
	      assert (PT_HAS_COLLATION (cast_type->type_enum));

	      cast_type->info.data_type.collation_id = coll_id;
	      cast_type->info.data_type.units = (int) codeset;

	      assert (node->data_type != NULL);
	      assert (node->data_type->info.data_type.collation_id == coll_id);

	      cast_type->info.data_type.collation_flag = node->data_type->info.data_type.collation_flag;
	    }
	}
      break;
    default:
      break;
    }

  return node;

cannot_coerce:
  if (codeset != LANG_COERCIBLE_CODESET || !LANG_IS_COERCIBLE_COLL (coll_id))
    {
      return NULL;
    }
  return node;
}

/*
 * pt_common_collation () - compute common collation of an operation
 *
 *   return: 0 comon collation and codeset have been detected, -1 otherwise
 *   arg1_coll_infer(in): collation inference data of arg1
 *   arg2_coll_infer(in): collation inference data of arg2
 *   arg3_coll_infer(in): collation inference data of arg3
 *   args_w_coll(in): how many arguments have collation
 *   op_has_3_args(in): true operation has 3 arguments
 *   common_coll(out): common collation detected
 *   common_cs(out): common codeset detected
 *
 */
int
pt_common_collation (PT_COLL_INFER * arg1_coll_infer, PT_COLL_INFER * arg2_coll_infer, PT_COLL_INFER * arg3_coll_infer,
		     const int args_w_coll, bool op_has_3_args, int *common_coll, INTL_CODESET * common_cs)
{
#define MORE_COERCIBLE(arg1_coll_infer, arg2_coll_infer)		     \
  ((((arg1_coll_infer)->can_force_cs) && !((arg2_coll_infer)->can_force_cs)) \
   || ((arg1_coll_infer)->coerc_level > (arg2_coll_infer)->coerc_level	     \
       && (arg1_coll_infer)->can_force_cs == (arg2_coll_infer)->can_force_cs))

  assert (common_coll != NULL);
  assert (common_cs != NULL);
  assert (arg1_coll_infer != NULL);
  assert (arg2_coll_infer != NULL);

  if (op_has_3_args)
    {
      assert (arg3_coll_infer != NULL);
    }

  if (arg1_coll_infer->coll_id != arg2_coll_infer->coll_id
      && arg1_coll_infer->coerc_level == arg2_coll_infer->coerc_level
      && arg1_coll_infer->can_force_cs == arg2_coll_infer->can_force_cs)
    {
      goto error;
    }
  else if (MORE_COERCIBLE (arg1_coll_infer, arg2_coll_infer))
    {
      /* coerce arg1 collation */
      if (!INTL_CAN_COERCE_CS (arg1_coll_infer->codeset, arg2_coll_infer->codeset) && !arg1_coll_infer->can_force_cs)
	{
	  goto error;
	}
      *common_coll = arg2_coll_infer->coll_id;
      *common_cs = arg2_coll_infer->codeset;

      /* check arg3 */
      if (op_has_3_args && arg3_coll_infer->coll_id != *common_coll)
	{
	  bool set_arg3 = false;

	  if (MORE_COERCIBLE (arg2_coll_infer, arg3_coll_infer))
	    {
	      set_arg3 = true;
	    }
	  else if (MORE_COERCIBLE (arg3_coll_infer, arg2_coll_infer))
	    {
	      set_arg3 = false;
	    }
	  else
	    {
	      goto error;
	    }

	  if (set_arg3)
	    {
	      /* coerce to collation of arg3 */
	      if (!INTL_CAN_COERCE_CS (arg2_coll_infer->codeset, arg3_coll_infer->codeset)
		  && !arg2_coll_infer->can_force_cs)
		{
		  goto error;
		}
	      if (!INTL_CAN_COERCE_CS (arg1_coll_infer->codeset, arg3_coll_infer->codeset)
		  && !arg1_coll_infer->can_force_cs)
		{
		  goto error;
		}

	      *common_coll = arg3_coll_infer->coll_id;
	      *common_cs = arg3_coll_infer->codeset;
	    }
	  else
	    {
	      /* coerce arg3 collation */
	      if (!INTL_CAN_COERCE_CS (arg3_coll_infer->codeset, arg2_coll_infer->codeset)
		  && !arg3_coll_infer->can_force_cs)
		{
		  goto error;
		}

	      assert (*common_coll == arg2_coll_infer->coll_id);
	      assert (*common_cs == arg2_coll_infer->codeset);
	    }
	}
    }
  else
    {
      assert (MORE_COERCIBLE (arg2_coll_infer, arg1_coll_infer)
	      || arg2_coll_infer->coll_id == arg1_coll_infer->coll_id);

      /* coerce arg2 collation */
      if (!INTL_CAN_COERCE_CS (arg2_coll_infer->codeset, arg1_coll_infer->codeset) && !arg2_coll_infer->can_force_cs)
	{
	  goto error;
	}

      *common_coll = arg1_coll_infer->coll_id;
      *common_cs = arg1_coll_infer->codeset;

      /* check arg3 */
      if (op_has_3_args && arg3_coll_infer->coll_id != *common_coll)
	{
	  bool set_arg3 = false;
	  if (MORE_COERCIBLE (arg1_coll_infer, arg3_coll_infer))
	    {
	      set_arg3 = true;
	    }
	  else if (MORE_COERCIBLE (arg3_coll_infer, arg1_coll_infer))
	    {
	      set_arg3 = false;
	    }
	  else
	    {
	      goto error;
	    }

	  if (set_arg3)
	    {
	      /* coerce to collation of arg3 */
	      if (!INTL_CAN_COERCE_CS (arg1_coll_infer->codeset, arg3_coll_infer->codeset)
		  && !arg1_coll_infer->can_force_cs)
		{
		  goto error;
		}

	      if (!INTL_CAN_COERCE_CS (arg2_coll_infer->codeset, arg3_coll_infer->codeset)
		  && !arg2_coll_infer->can_force_cs)
		{
		  goto error;
		}

	      *common_coll = arg3_coll_infer->coll_id;
	      *common_cs = arg3_coll_infer->codeset;
	    }
	  else
	    {
	      /* coerce arg3 collation */
	      if (!INTL_CAN_COERCE_CS (arg3_coll_infer->codeset, arg1_coll_infer->codeset)
		  && !arg3_coll_infer->can_force_cs)
		{
		  goto error;
		}

	      assert (*common_coll == arg1_coll_infer->coll_id);
	      assert (*common_cs == arg1_coll_infer->codeset);
	    }
	}
    }

  return NO_ERROR;

error:

  return ER_FAILED;

#undef MORE_COERCIBLE
}

/*
 * pt_is_collation_cast_of_maybe () - CBRD-28928: whether node is the cast pt_coerce_node_collation () wraps around
 *   an operand whose type is not decided (MAYBE) to enforce a collation on it: the cast declares a string but leaves a
 *   value of any other type as it is (domain_character_cast ())
 *
 *   return: true for such a cast
 *   node(in): a parse tree node
 */
static bool
pt_is_collation_cast_of_maybe (const PT_NODE * node)
{
  return node != NULL && node->node_type == PT_EXPR && node->info.expr.op == PT_CAST
    && node->info.expr.cast_type != NULL
    && node->info.expr.cast_type->info.data_type.collation_flag == TP_DOMAIN_COLL_ENFORCE
    && node->info.expr.arg1 != NULL && node->info.expr.arg1->type_enum == PT_TYPE_MAYBE;
}

/*
 * pt_check_expr_collation () - checks the collation of an expression node
 *
 *   return: error code
 *   parser(in): parser context
 *   node(in): a parse tree expression node
 *
 */
static int
pt_check_expr_collation (PARSER_CONTEXT * parser, PT_NODE ** node)
{
  PT_TYPE_ENUM arg1_type = PT_TYPE_NONE, arg2_type = PT_TYPE_NONE;
  PT_TYPE_ENUM arg3_type = PT_TYPE_NONE;
  PT_TYPE_ENUM arg1_wrap_type = PT_TYPE_NONE, arg2_wrap_type = PT_TYPE_NONE;
  PT_TYPE_ENUM arg3_wrap_type = PT_TYPE_NONE, expr_wrap_type = PT_TYPE_NONE;
  PT_TYPE_ENUM arg1_collection_wrap_type = PT_TYPE_NONE, arg2_collection_wrap_type = PT_TYPE_NONE;
  PT_OP_TYPE op;
  PT_COLL_INFER arg1_coll_inf, arg2_coll_inf, arg3_coll_inf;
  PT_NODE *expr = *node;
  PT_NODE *arg1, *arg2, *arg3;
  PT_NODE *new_node;
  int common_coll = LANG_COERCIBLE_COLL;
  INTL_CODESET common_cs = LANG_COERCIBLE_CODESET;
  int args_w_coll_maybe = 0;
  int args_having_coll = 0;
  bool op_has_3_args;
  bool reverse_arg2_arg3;
  int expr_coll_modifier = -1;
  INTL_CODESET expr_cs_modifier = INTL_CODESET_NONE;
  bool use_cast_collate_modifier = false;
  bool arg1_need_coerce = false;
  bool arg2_need_coerce = false;
  bool arg3_need_coerce = false;

  assert (expr != NULL);
  assert (expr->node_type == PT_EXPR);

  arg1_coll_inf.coll_id = arg2_coll_inf.coll_id = arg3_coll_inf.coll_id = LANG_COERCIBLE_COLL;
  arg1_coll_inf.codeset = arg2_coll_inf.codeset = arg3_coll_inf.codeset = LANG_COERCIBLE_CODESET;
  arg1_coll_inf.coerc_level = arg2_coll_inf.coerc_level = arg3_coll_inf.coerc_level = PT_COLLATION_NOT_APPLICABLE;
  arg1_coll_inf.can_force_cs = arg2_coll_inf.can_force_cs = arg3_coll_inf.can_force_cs = true;

  /* NULL has no collation */
  if (expr->type_enum == PT_TYPE_NULL)
    {
      return NO_ERROR;
    }

  op = expr->info.expr.op;
  arg1 = expr->info.expr.arg1;
  arg2 = expr->info.expr.arg2;
  arg3 = expr->info.expr.arg3;

  expr_coll_modifier = PT_GET_COLLATION_MODIFIER (expr);

  if (PT_HAS_COLLATION_MODIFIER (expr))
    {
      LANG_COLLATION *lc = lang_get_collation (expr_coll_modifier);

      assert (lc != NULL);
      expr_cs_modifier = lc->codeset;
    }

  pt_fix_arguments_collation_flag (expr);

  if (!pt_is_op_w_collation (op) || (op == PT_PLUS && prm_get_bool_value (PRM_ID_PLUS_AS_CONCAT) == false))
    {
      if (PT_HAS_COLLATION_MODIFIER (expr))
	{
	  if (!(op == PT_EVALUATE_VARIABLE || pt_is_comp_op (op)) && !PT_HAS_COLLATION (expr->type_enum))
	    {
	      PT_ERRORm (parser, expr, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_COLLATE_NOT_ALLOWED);
	      goto error_exit;
	    }
	  goto coerce_result;
	}
      return NO_ERROR;
    }

  op_has_3_args = (op == PT_CONCAT_WS || op == PT_REPLACE || op == PT_TRANSLATE || op == PT_BETWEEN
		   || op == PT_NOT_BETWEEN || op == PT_IF || op == PT_FIELD || op == PT_INDEX_PREFIX || op == PT_NVL2);
  reverse_arg2_arg3 = (op == PT_RPAD || op == PT_LPAD);

  /* step 1 : get info */
  if (reverse_arg2_arg3)
    {
      PT_NODE *tmp = arg2;
      arg2 = arg3;
      arg3 = tmp;
    }

  if (arg1)
    {
      arg1_type = arg1->type_enum;
    }

  if (arg2)
    {
      arg2_type = arg2->type_enum;
    }

  if (arg3)
    {
      arg3_type = arg3->type_enum;
    }

  /* will not check collation for BETWEEN op when arg1 does not have collation or arg2 is a range expression */
  if ((op == PT_BETWEEN || op == PT_NOT_BETWEEN)
      && (!(PT_HAS_COLLATION (arg1_type) || arg1_type == PT_TYPE_MAYBE)
	  || (arg2 && arg2->node_type == PT_EXPR && pt_is_between_range_op (arg2->info.expr.op))))
    {
      return NO_ERROR;
    }

  if (op == PT_MINUS && (!PT_IS_COLLECTION_TYPE (arg1_type) && !PT_IS_COLLECTION_TYPE (arg2_type))
      && (arg1_type != PT_TYPE_MAYBE || arg2_type != PT_TYPE_MAYBE))
    {
      return NO_ERROR;
    }

  if (PT_HAS_COLLATION (arg1_type)
      || (arg1_type == PT_TYPE_MAYBE
	  && (arg1->expected_domain == NULL || !TP_IS_SET_TYPE (TP_DOMAIN_TYPE (arg1->expected_domain)))))
    {
      if (pt_get_collation_info (arg1, &arg1_coll_inf))
	{
	  args_w_coll_maybe++;
	}

      if (arg1_coll_inf.can_force_cs == false)
	{
	  args_having_coll++;
	  common_coll = arg1_coll_inf.coll_id;
	  common_cs = arg1_coll_inf.codeset;
	}
      else
	{
	  arg1_need_coerce = true;
	}
    }
  else if (PT_IS_COLLECTION_TYPE (arg1_type)
	   || (arg1_type == PT_TYPE_MAYBE && TP_IS_SET_TYPE (TP_DOMAIN_TYPE (arg1->expected_domain))))
    {
      int status = pt_get_collation_info_for_collection_type (parser, arg1,
							      &arg1_coll_inf);

      if (status == ERROR_COLLATION)
	{
	  goto error_exit;
	}
      else if (status == HAS_COLLATION)
	{
	  args_w_coll_maybe++;
	  if (arg1_coll_inf.can_force_cs == false)
	    {
	      args_having_coll++;
	      common_coll = arg1_coll_inf.coll_id;
	      common_cs = arg1_coll_inf.codeset;
	    }
	  else
	    {
	      arg1_need_coerce = true;
	    }
	}
    }

  if (PT_HAS_COLLATION (arg2_type)
      || (arg2_type == PT_TYPE_MAYBE
	  && (arg2->expected_domain == NULL || !TP_IS_SET_TYPE (TP_DOMAIN_TYPE (arg2->expected_domain)))))
    {
      if (pt_get_collation_info (arg2, &arg2_coll_inf))
	{
	  args_w_coll_maybe++;
	}

      if (arg2_coll_inf.can_force_cs == false)
	{
	  args_having_coll++;
	  common_coll = arg2_coll_inf.coll_id;
	  common_cs = arg2_coll_inf.codeset;
	}
      else
	{
	  arg2_need_coerce = true;
	}
    }
  else if (PT_IS_COLLECTION_TYPE (arg2_type)
	   || (arg2_type == PT_TYPE_MAYBE && TP_IS_SET_TYPE (TP_DOMAIN_TYPE (arg2->expected_domain))))
    {
      int status = pt_get_collation_info_for_collection_type (parser, arg2,
							      &arg2_coll_inf);

      if (status == ERROR_COLLATION)
	{
	  goto error_exit;
	}
      else if (status == HAS_COLLATION)
	{
	  args_w_coll_maybe++;
	  if (arg2_coll_inf.can_force_cs == false)
	    {
	      args_having_coll++;
	      common_coll = arg2_coll_inf.coll_id;
	      common_cs = arg2_coll_inf.codeset;
	    }
	  else
	    {
	      arg2_need_coerce = true;
	    }
	}
    }

  if (op_has_3_args)
    {
      if (PT_HAS_COLLATION (arg3_type) || arg3_type == PT_TYPE_MAYBE)
	{
	  if (pt_get_collation_info (arg3, &arg3_coll_inf))
	    {
	      args_w_coll_maybe++;
	    }

	  if (arg3_coll_inf.can_force_cs == false)
	    {
	      args_having_coll++;
	      common_coll = arg3_coll_inf.coll_id;
	      common_cs = arg3_coll_inf.codeset;
	    }
	  else
	    {
	      arg3_need_coerce = true;
	    }
	}
      else if (PT_IS_COLLECTION_TYPE (arg3_type))
	{
	  int status = pt_get_collation_info_for_collection_type (parser, arg3,
								  &arg3_coll_inf);

	  if (status == ERROR_COLLATION)
	    {
	      goto error_exit;
	    }
	  else if (status == HAS_COLLATION)
	    {
	      args_w_coll_maybe++;
	      if (arg3_coll_inf.can_force_cs == false)
		{
		  args_having_coll++;
		  common_coll = arg3_coll_inf.coll_id;
		  common_cs = arg3_coll_inf.codeset;
		}
	    }
	}
    }

  if (expr_coll_modifier != -1 && pt_is_comp_op (op) && args_w_coll_maybe > 0)
    {
      /* for comparisons, force the collation of each argument to have the collation of expression */
      if (PT_HAS_COLLATION (arg1_type) && arg1_coll_inf.codeset != expr_cs_modifier)
	{
	  PT_ERRORmf2 (parser, arg1, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_CS_MATCH_COLLATE,
		       lang_get_codeset_name (arg1_coll_inf.codeset), lang_get_codeset_name (expr_cs_modifier));
	  goto error_exit;
	}
      if (PT_HAS_COLLATION (arg2_type) && arg2_coll_inf.codeset != expr_cs_modifier)
	{
	  PT_ERRORmf2 (parser, arg2, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_CS_MATCH_COLLATE,
		       lang_get_codeset_name (arg2_coll_inf.codeset), lang_get_codeset_name (expr_cs_modifier));
	  goto error_exit;
	}
      if (PT_HAS_COLLATION (arg3_type) && arg3_coll_inf.codeset != expr_cs_modifier)
	{
	  PT_ERRORmf2 (parser, arg3, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_CS_MATCH_COLLATE,
		       lang_get_codeset_name (arg3_coll_inf.codeset), lang_get_codeset_name (expr_cs_modifier));
	  goto error_exit;
	}

      common_cs = expr_cs_modifier;
      common_coll = expr_coll_modifier;
      use_cast_collate_modifier = true;
      goto coerce_arg;
    }

  if (args_w_coll_maybe <= 1)
    {
      goto coerce_result;
    }

  /* step 2 : compute collation to use */
  assert (args_w_coll_maybe >= 2);

  if (op_has_3_args)
    {
      if (args_w_coll_maybe < 3)
	{
	  if (!(PT_HAS_COLLATION (arg1_type) || arg1_type == PT_TYPE_MAYBE || PT_IS_COLLECTION_TYPE (arg1_type)))
	    {
	      arg1_coll_inf.coll_id = common_coll;
	      arg1_coll_inf.codeset = common_cs;
	      arg1_coll_inf.coerc_level = PT_COLLATION_NOT_APPLICABLE;
	    }

	  if (!(PT_HAS_COLLATION (arg2_type) || arg2_type == PT_TYPE_MAYBE || PT_IS_COLLECTION_TYPE (arg2_type)))
	    {
	      arg2_coll_inf.coll_id = common_coll;
	      arg2_coll_inf.codeset = common_cs;
	      arg2_coll_inf.coerc_level = PT_COLLATION_NOT_APPLICABLE;
	    }

	  if (!(PT_HAS_COLLATION (arg3_type) || arg3_type == PT_TYPE_MAYBE || PT_IS_COLLECTION_TYPE (arg3_type)))
	    {
	      arg3_coll_inf.coll_id = common_coll;
	      arg3_coll_inf.codeset = common_cs;
	      arg3_coll_inf.coerc_level = PT_COLLATION_NOT_APPLICABLE;
	    }
	}

      if (arg1_coll_inf.coll_id == arg2_coll_inf.coll_id && arg2_coll_inf.coll_id == arg3_coll_inf.coll_id
	  && (arg1_type != PT_TYPE_MAYBE && arg2_type != PT_TYPE_MAYBE && arg2_type != PT_TYPE_MAYBE)
	  && (arg1_need_coerce == false && arg2_need_coerce == false && arg3_need_coerce == false))
	{
	  assert (arg1_coll_inf.codeset == arg2_coll_inf.codeset && arg2_coll_inf.codeset == arg3_coll_inf.codeset);
	  goto coerce_result;
	}
    }
  else
    {
      if (arg1_coll_inf.coll_id == arg2_coll_inf.coll_id && (arg1_type != PT_TYPE_MAYBE && arg2_type != PT_TYPE_MAYBE)
	  && (arg1_need_coerce == false && arg2_need_coerce == false))
	{
	  assert (arg1_coll_inf.codeset == arg2_coll_inf.codeset);
	  goto coerce_result;
	}
    }

  assert (arg1_coll_inf.coll_id != arg2_coll_inf.coll_id || arg1_coll_inf.coll_id != arg3_coll_inf.coll_id
	  || arg1_type == PT_TYPE_MAYBE || arg2_type == PT_TYPE_MAYBE || arg3_type == PT_TYPE_MAYBE
	  || arg1_need_coerce == true || arg2_need_coerce == true || arg3_need_coerce == true);

  if (pt_common_collation (&arg1_coll_inf, &arg2_coll_inf, &arg3_coll_inf, args_w_coll_maybe, op_has_3_args,
			   &common_coll, &common_cs) != 0)
    {
      goto error;
    }

coerce_arg:
  /* step 3 : coerce collation of expression arguments */
  if (((arg1_type == PT_TYPE_MAYBE || arg1_need_coerce) && args_having_coll > 0)
      || (common_coll != arg1_coll_inf.coll_id && (PT_HAS_COLLATION (arg1_type) || PT_IS_COLLECTION_TYPE (arg1_type))))
    {
      if (arg1_type == PT_TYPE_MAYBE || PT_IS_COLLECTION_TYPE (arg1_type))
	{
	  arg1_wrap_type = pt_wrap_type_for_collation (arg1, arg2, arg3, &arg1_collection_wrap_type);
	}
      else
	{
	  arg1_wrap_type = PT_TYPE_NONE;
	}

      new_node =
	pt_coerce_node_collation (parser, arg1, common_coll, common_cs, arg1_coll_inf.can_force_cs,
				  use_cast_collate_modifier, PT_COLL_WRAP_TYPE_FOR_MAYBE (arg1_wrap_type),
				  arg1_collection_wrap_type);

      if (new_node == NULL)
	{
	  goto error;
	}

      expr->info.expr.arg1 = new_node;
    }

  if (((arg2_type == PT_TYPE_MAYBE || arg2_need_coerce) && args_having_coll > 0)
      || (common_coll != arg2_coll_inf.coll_id && (PT_HAS_COLLATION (arg2_type) || PT_IS_COLLECTION_TYPE (arg2_type))))
    {
      if (arg2_type == PT_TYPE_MAYBE || PT_IS_COLLECTION_TYPE (arg2_type))
	{
	  arg2_wrap_type = pt_wrap_type_for_collation (arg1, arg2, arg3, &arg1_collection_wrap_type);
	}
      else
	{
	  arg2_wrap_type = PT_TYPE_NONE;
	}

      new_node =
	pt_coerce_node_collation (parser, arg2, common_coll, common_cs, arg2_coll_inf.can_force_cs,
				  use_cast_collate_modifier, PT_COLL_WRAP_TYPE_FOR_MAYBE (arg2_wrap_type),
				  arg2_collection_wrap_type);

      if (new_node == NULL)
	{
	  goto error;
	}

      if (reverse_arg2_arg3)
	{
	  expr->info.expr.arg3 = new_node;
	}
      else
	{
	  expr->info.expr.arg2 = new_node;
	}
    }

  if (op_has_3_args
      && (((arg3_type == PT_TYPE_MAYBE || arg3_need_coerce) && args_having_coll > 0)
	  || (common_coll != arg3_coll_inf.coll_id && PT_HAS_COLLATION (arg3_type))))
    {
      if (arg3_type == PT_TYPE_MAYBE)
	{
	  arg3_wrap_type = pt_wrap_type_for_collation (arg1, arg2, arg3, NULL);
	}
      else
	{
	  arg3_wrap_type = PT_TYPE_NONE;
	}

      new_node =
	pt_coerce_node_collation (parser, arg3, common_coll, common_cs, arg3_coll_inf.can_force_cs,
				  use_cast_collate_modifier, PT_COLL_WRAP_TYPE_FOR_MAYBE (arg3_wrap_type),
				  PT_TYPE_NONE);

      if (new_node == NULL)
	{
	  goto error;
	}

      expr->info.expr.arg3 = new_node;
    }

  /* step 4: update collation of expression result */
coerce_result:
  if (op == PT_CHR || op == PT_CFILE_TO_CHAR || op == PT_CLOB_TO_CHAR)
    {
      /* for these operators, we don't want the arguments' collations to infere common collation, but special values of
       * arg2 */
      common_cs = (INTL_CODESET) expr->data_type->info.data_type.units;
      common_coll = expr->data_type->info.data_type.collation_id;
    }

  if (expr_coll_modifier != -1 && expr->data_type != NULL)
    {
      if (expr_cs_modifier != common_cs)
	{
	  PT_ERRORmf2 (parser, expr, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_CS_MATCH_COLLATE,
		       lang_get_codeset_name (common_cs), lang_get_codeset_name (expr_cs_modifier));
	  goto error_exit;
	}

      common_coll = expr_coll_modifier;
      common_cs = expr_cs_modifier;
    }

  switch (op)
    {
    case PT_COALESCE:
    case PT_NVL:
    case PT_NVL2:
    case PT_IFNULL:
    case PT_GREATEST:
    case PT_LEAST:
    case PT_NULLIF:
      if (expr->flag.is_wrapped_res_for_coll)
	{
	  break;
	}
      if (expr->type_enum == PT_TYPE_MAYBE && args_having_coll > 0)
	{
	  assert (args_w_coll_maybe > 0);
	  if (op == PT_NVL2)
	    {
	      if (PT_HAS_COLLATION (arg1_type))
		{
		  expr_wrap_type = arg1_type;
		}
	      else if (PT_HAS_COLLATION (arg2_type))
		{
		  expr_wrap_type = arg2_type;
		}
	      else
		{
		  expr_wrap_type = arg3_type;
		}
	    }
	  else
	    {
	      if (PT_HAS_COLLATION (arg1_type))
		{
		  expr_wrap_type = arg1_type;
		}
	      else
		{
		  expr_wrap_type = arg2_type;
		}
	    }

	  assert (PT_HAS_COLLATION (expr_wrap_type));

	  new_node =
	    pt_coerce_node_collation (parser, expr, common_coll, common_cs, true, false,
				      PT_COLL_WRAP_TYPE_FOR_MAYBE (expr_wrap_type), PT_TYPE_NONE);

	  expr->flag.is_wrapped_res_for_coll = 1;
	  if (new_node == NULL)
	    {
	      goto error;
	    }

	  expr = new_node;
	  break;
	}
      [[fallthrough]];
    case PT_PLUS:
      if (expr->type_enum == PT_TYPE_MAYBE)
	{
	  if (args_having_coll == 0)
	    {
	      break;
	    }
	}
      else if (!PT_HAS_COLLATION (expr->type_enum))
	{
	  break;
	}
      [[fallthrough]];
    case PT_CONCAT:
    case PT_CONCAT_WS:
    case PT_RPAD:
    case PT_LPAD:
    case PT_SUBSTRING:
    case PT_MID:
    case PT_REPLACE:
    case PT_TRANSLATE:
    case PT_STRCAT:
    case PT_DATE_FORMAT:
    case PT_TIME_FORMAT:
    case PT_LOWER:
    case PT_UPPER:
    case PT_REPEAT:
    case PT_RTRIM:
    case PT_LTRIM:
    case PT_TRIM:
    case PT_LEFT:
    case PT_RIGHT:
    case PT_SUBSTRING_INDEX:
    case PT_DATEF:
    case PT_TIMEF:
    case PT_IF:
    case PT_REVERSE:
    case PT_CONNECT_BY_ROOT:
    case PT_PRIOR:
    case PT_QPRIOR:
    case PT_INDEX_PREFIX:
      if (args_having_coll > 0)
	{
	  if (expr->type_enum == PT_TYPE_MAYBE)
	    {
	      if (expr->flag.is_wrapped_res_for_coll)
		{
		  break;
		}
	      expr_wrap_type = pt_wrap_type_for_collation (arg1, arg2, arg3, NULL);
	      expr->flag.is_wrapped_res_for_coll = 1;
	    }
	  else
	    {
	      expr_wrap_type = PT_TYPE_NONE;
	    }

	  new_node =
	    pt_coerce_node_collation (parser, expr, common_coll, common_cs, true, false,
				      PT_COLL_WRAP_TYPE_FOR_MAYBE (expr_wrap_type), PT_TYPE_NONE);
	  if (new_node == NULL)
	    {
	      goto error;
	    }

	  expr = new_node;
	}
      break;
    default:
      break;
    }

  *node = expr;

  return NO_ERROR;

error:
  PT_ERRORmf (parser, expr, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_COLLATION_OP_ERROR, pt_show_binopcode (op));

error_exit:
  return ER_FAILED;
}

/*
 * pt_check_recursive_expr_collation () - checks the collation of a recursive
 *					  expression node
 *
 *   return: error code
 *   parser(in): parser context
 *   node(in): a parse tree expression node
 *
 */
static int
pt_check_recursive_expr_collation (PARSER_CONTEXT * parser, PT_NODE ** node)
{
  PT_NODE *expr = *node;
  PT_OP_TYPE op;
  int recurs_coll = -1;
  INTL_CODESET recurs_cs = INTL_CODESET_NONE;
  PT_COLL_COERC_LEV recurs_coerc_level = PT_COLLATION_NOT_APPLICABLE;
  bool need_arg_coerc = false;

  assert (expr != NULL);

  op = expr->info.expr.op;
  assert (op == PT_DECODE || op == PT_CASE);

  while (expr != NULL && PT_IS_RECURSIVE_EXPRESSION (expr) && op == expr->info.expr.op)
    {
      PT_NODE *arg1 = expr->info.expr.arg1;
      PT_NODE *arg2 = expr->info.expr.arg2;
      PT_COLL_INFER arg1_coll_infer, arg2_coll_infer;

      arg1_coll_infer.coll_id = arg2_coll_infer.coll_id = -1;

      if (pt_get_collation_info (arg1, &arg1_coll_infer))
	{
	  if (recurs_coll != -1 && recurs_coll != arg1_coll_infer.coll_id
	      && recurs_coerc_level == arg1_coll_infer.coerc_level)
	    {
	      goto error;
	    }
	  else
	    {
	      if (recurs_coll != -1)
		{
		  need_arg_coerc = true;
		}

	      if (recurs_coerc_level > arg1_coll_infer.coerc_level || recurs_coll == -1)
		{
		  recurs_coerc_level = arg1_coll_infer.coerc_level;
		  recurs_coll = arg1_coll_infer.coll_id;
		  recurs_cs = arg1_coll_infer.codeset;
		}
	    }
	}

      if (arg2 != NULL && (arg2->node_type != PT_EXPR || op != arg2->info.expr.op)
	  && pt_get_collation_info (arg2, &arg2_coll_infer))
	{
	  if (recurs_coll != -1 && recurs_coll != arg2_coll_infer.coll_id
	      && recurs_coerc_level == arg2_coll_infer.coerc_level)
	    {
	      goto error;
	    }
	  else
	    {
	      if (recurs_coll != -1)
		{
		  need_arg_coerc = true;
		}

	      if (recurs_coerc_level > arg2_coll_infer.coerc_level || recurs_coll == -1)
		{
		  recurs_coerc_level = arg2_coll_infer.coerc_level;
		  recurs_coll = arg2_coll_infer.coll_id;
		  recurs_cs = arg2_coll_infer.codeset;
		}
	    }
	}

      assert (PT_IS_RIGHT_RECURSIVE_EXPRESSION (expr));
      expr = arg2;
    }

  expr = *node;
  while (need_arg_coerc && expr != NULL && PT_IS_RECURSIVE_EXPRESSION (expr) && op == expr->info.expr.op)
    {
      PT_NODE *arg1 = expr->info.expr.arg1;
      PT_NODE *arg2 = expr->info.expr.arg2;
      PT_COLL_INFER arg1_coll_infer, arg2_coll_infer;

      arg1_coll_infer.coll_id = arg2_coll_infer.coll_id = -1;

      if (PT_HAS_COLLATION (arg1->type_enum) || arg1->type_enum == PT_TYPE_MAYBE)
	{
	  (void) pt_get_collation_info (arg1, &arg1_coll_infer);
	}

      if ((PT_HAS_COLLATION (arg1->type_enum) && arg1_coll_infer.coll_id != recurs_coll)
	  || arg1->type_enum == PT_TYPE_MAYBE)
	{
	  arg1 =
	    pt_coerce_node_collation (parser, arg1, recurs_coll, recurs_cs, arg1_coll_infer.can_force_cs, false,
				      PT_COLL_WRAP_TYPE_FOR_MAYBE (arg1->type_enum), PT_TYPE_NONE);
	  if (arg1 == NULL)
	    {
	      goto error;
	    }
	  expr->info.expr.arg1 = arg1;
	}

      if (arg2 != NULL)
	{
	  if (arg2->node_type != PT_EXPR || op != arg2->info.expr.op)
	    {
	      if (PT_HAS_COLLATION (arg2->type_enum) || arg2->type_enum == PT_TYPE_MAYBE)
		{
		  (void) pt_get_collation_info (arg2, &arg2_coll_infer);
		}

	      if ((PT_HAS_COLLATION (arg2->type_enum) && arg2_coll_infer.coll_id != recurs_coll)
		  || arg2->type_enum == PT_TYPE_MAYBE)
		{
		  arg2 =
		    pt_coerce_node_collation (parser, arg2, recurs_coll, recurs_cs, arg2_coll_infer.can_force_cs, false,
					      PT_COLL_WRAP_TYPE_FOR_MAYBE (arg2->type_enum), PT_TYPE_NONE);
		  if (arg2 == NULL)
		    {
		      goto error;
		    }
		  expr->info.expr.arg2 = arg2;
		}
	    }
	  else if (arg2->node_type == PT_EXPR && op == arg2->info.expr.op && PT_HAS_COLLATION (arg2->type_enum))
	    {
	      /* force collation on recursive expression node */
	      arg2 =
		pt_coerce_node_collation (parser, arg2, recurs_coll, recurs_cs, true, false,
					  PT_COLL_WRAP_TYPE_FOR_MAYBE (arg2->type_enum), PT_TYPE_NONE);
	      if (arg2 == NULL)
		{
		  goto error;
		}
	      expr->info.expr.arg2 = arg2;
	    }
	}

      assert (PT_IS_RIGHT_RECURSIVE_EXPRESSION (expr));
      expr = arg2;
    }

  expr = *node;
  if (recurs_coll != -1 && PT_HAS_COLLATION (expr->type_enum))
    {
      *node =
	pt_coerce_node_collation (parser, expr, recurs_coll, recurs_cs, true, false,
				  PT_COLL_WRAP_TYPE_FOR_MAYBE (expr->type_enum), PT_TYPE_NONE);

      if (*node == NULL)
	{
	  goto error;
	}
    }

  return NO_ERROR;

error:
  PT_ERRORmf (parser, expr, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_COLLATION_OP_ERROR, pt_show_binopcode (op));

  return ER_FAILED;
}

/*
* pt_node_to_enumeration_expr () - wrap node with PT_TO_ENUMERATION_VALUE
*				    expression
* return : new node or null
* parser (in) :
* data_type (in) :
* node (in) :
*/
static PT_NODE *
pt_node_to_enumeration_expr (PARSER_CONTEXT * parser, PT_NODE * data_type, PT_NODE * node)
{
  PT_NODE *expr = NULL;
  if (parser == NULL || data_type == NULL || node == NULL)
    {
      assert (false);
      return NULL;
    }

  if (PT_HAS_COLLATION (node->type_enum) && node->data_type != NULL)
    {
      if (!INTL_CAN_COERCE_CS (node->data_type->info.data_type.units, data_type->info.data_type.units))
	{
	  PT_ERRORmf2 (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_COERCE_UNSUPPORTED,
		       pt_short_print (parser, node), pt_show_type_enum (PT_TYPE_ENUMERATION));
	  return node;
	}
    }

  expr = parser_new_node (parser, PT_EXPR);
  if (expr == NULL)
    {
      PT_ERRORm (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_OUT_OF_MEMORY);
      return NULL;
    }

  expr->info.expr.arg1 = node;
  expr->type_enum = PT_TYPE_ENUMERATION;
  expr->data_type = parser_copy_tree (parser, data_type);
  expr->info.expr.op = PT_TO_ENUMERATION_VALUE;
  return expr;
}

/*
* pt_select_list_to_enumeration_expr () - wrap select list with
*					  PT_TO_ENUMERATION_VALUE expression
* return : new node or null
* parser (in) :
* data_type (in) :
* node (in) :
*/
static PT_NODE *
pt_select_list_to_enumeration_expr (PARSER_CONTEXT * parser, PT_NODE * data_type, PT_NODE * node)
{
  PT_NODE *new_node = NULL;

  if (node == NULL || data_type == NULL)
    {
      return node;
    }

  if (!PT_IS_QUERY_NODE_TYPE (node->node_type))
    {
      return node;
    }
  switch (node->node_type)
    {
    case PT_SELECT:
      {
	PT_NODE *item = NULL;
	PT_NODE *prev = NULL;
	PT_NODE *select_list = node->info.query.q.select.list;
	for (item = select_list; item != NULL; prev = item, item = item->next)
	  {
	    if (item->type_enum == PT_TYPE_ENUMERATION)
	      {
		/* nothing to do here */
		continue;
	      }
	    new_node = pt_node_to_enumeration_expr (parser, data_type, item);
	    if (new_node == NULL)
	      {
		return NULL;
	      }
	    new_node->next = item->next;
	    item->next = NULL;
	    item = new_node;
	    /* first node in the list */
	    if (prev == NULL)
	      {
		node->info.query.q.select.list = item;
	      }
	    else
	      {
		prev->next = item;
	      }
	  }
	break;
      }
    case PT_DIFFERENCE:
    case PT_INTERSECTION:
    case PT_UNION:
      new_node = pt_select_list_to_enumeration_expr (parser, data_type, node->info.query.q.union_.arg1);
      if (new_node == NULL)
	{
	  return NULL;
	}
      node->info.query.q.union_.arg1 = new_node;
      new_node = pt_select_list_to_enumeration_expr (parser, data_type, node->info.query.q.union_.arg2);
      if (new_node == NULL)
	{
	  return NULL;
	}
      node->info.query.q.union_.arg2 = new_node;
      break;
    default:
      break;
    }
  return node;
}

/*
* pt_is_enumeration_special_comparison () - check if the comparison is a
*     '=' comparison that involves ENUM types and constants or if it's a IN
*     'IN' comparison in which the left operator is an ENUM.
* return : true if it is a special ENUM comparison or false otherwise.
* arg1 (in) : left argument
* op (in)   : expression operator
* arg2 (in) : right argument
*/
static bool
pt_is_enumeration_special_comparison (PT_NODE * arg1, PT_OP_TYPE op, PT_NODE * arg2)
{
  PT_NODE *arg_tmp = NULL;

  if (arg1 == NULL || arg2 == NULL)
    {
      return false;
    }

  switch (op)
    {
    case PT_EQ:
    case PT_NE:
    case PT_NULLSAFE_EQ:
      if (arg1->type_enum != PT_TYPE_ENUMERATION)
	{
	  if (arg2->type_enum != PT_TYPE_ENUMERATION)
	    {
	      return false;
	    }

	  arg_tmp = arg1;
	  arg1 = arg2;
	  arg2 = arg_tmp;
	}
      else if (arg2->type_enum == PT_TYPE_ENUMERATION && arg1->data_type != NULL && arg2->data_type != NULL)
	{
	  if (pt_is_same_enum_data_type (arg1->data_type, arg2->data_type))
	    {
	      return true;
	    }
	}
      if (arg2->node_type == PT_EXPR)
	{
	  if (arg2->info.expr.op != PT_TO_ENUMERATION_VALUE)
	    {
	      return false;
	    }
	}
      else
	{
	  if (!PT_IS_CONST (arg2))
	    {
	      return false;
	    }
	}
      return true;
    case PT_IS_IN:
    case PT_IS_NOT_IN:
    case PT_EQ_SOME:
    case PT_NE_SOME:
    case PT_EQ_ALL:
    case PT_NE_ALL:
      return (arg1->type_enum == PT_TYPE_ENUMERATION);
    default:
      return false;
    }
}

/*
* pt_fix_enumeration_comparison () - fix comparisons for enumeration type
* return : modified node or NULL
* parser (in) :
* expr (in) :
*/
static PT_NODE *
pt_fix_enumeration_comparison (PARSER_CONTEXT * parser, PT_NODE * expr)
{
  PT_NODE *arg1 = NULL, *arg2 = NULL;
  PT_NODE *node = NULL, *save_next = NULL;
  PT_NODE *list = NULL, *list_prev = NULL, **list_start = NULL;
  PT_OP_TYPE op;
  if (expr == NULL || expr->node_type != PT_EXPR)
    {
      return expr;
    }
  op = expr->info.expr.op;
  arg1 = expr->info.expr.arg1;
  arg2 = expr->info.expr.arg2;
  if (arg1->type_enum == PT_TYPE_NULL || arg2->type_enum == PT_TYPE_NULL)
    {
      return expr;
    }

  switch (op)
    {
    case PT_EQ:
    case PT_NE:
    case PT_NULLSAFE_EQ:
      if (PT_IS_CONST (arg1))
	{
	  if (PT_IS_CONST (arg2))
	    {
	      /* const op const does not need special handling */
	      return expr;
	    }
	  /* switch arg1 with arg2 so that we have non cost operand on the left side */
	  node = arg1;
	  arg1 = arg2;
	  arg2 = node;
	}

      if (arg1->type_enum != PT_TYPE_ENUMERATION || !PT_IS_CONST (arg2))
	{
	  /* we're only handling enumeration comp const */
	  return expr;
	}
      if (pt_is_same_enum_data_type (arg1->data_type, arg2->data_type))
	{
	  return expr;
	}

      if (arg2->type_enum == PT_TYPE_ENUMERATION && arg2->data_type != NULL)
	{
	  TP_DOMAIN *domain = pt_data_type_to_db_domain (parser, arg2->data_type, NULL);
	  DB_VALUE *dbval = pt_value_to_db (parser, arg2);

	  if (domain == NULL)
	    {
	      return NULL;
	    }
	  if (dbval != NULL
	      && ((db_get_enum_string (dbval) == NULL && db_get_enum_short (dbval) == 0)
		  || ((db_get_enum_string (dbval) != NULL && db_get_enum_short (dbval) > 0)
		      && tp_domain_select (domain, dbval, 0, TP_EXACT_MATCH) != NULL)))
	    {
	      return expr;
	    }
	}
      break;
    case PT_IS_IN:
    case PT_IS_NOT_IN:
    case PT_EQ_SOME:
    case PT_NE_SOME:
    case PT_EQ_ALL:
    case PT_NE_ALL:
      break;
    default:
      return expr;
    }

  if (arg1->data_type == NULL || arg1->data_type->info.data_type.enumeration == NULL)
    {
      /* we don't know the actual enumeration type */
      return expr;
    }

  switch (op)
    {
    case PT_EQ:
    case PT_NE:
    case PT_NULLSAFE_EQ:
      node = pt_node_to_enumeration_expr (parser, arg1->data_type, arg2);
      if (node == NULL)
	{
	  return NULL;
	}
      arg2 = node;
      break;
    case PT_IS_IN:
    case PT_IS_NOT_IN:
    case PT_EQ_SOME:
    case PT_NE_SOME:
    case PT_EQ_ALL:
    case PT_NE_ALL:
      if (PT_IS_QUERY_NODE_TYPE (arg2->node_type))
	{
	  node = pt_select_list_to_enumeration_expr (parser, arg1->data_type, arg2);
	  if (node == NULL)
	    {
	      return NULL;
	    }
	  arg2 = node;
	  break;
	}
      /* not a subquery */
      switch (arg2->node_type)
	{
	case PT_VALUE:
	  assert (PT_IS_COLLECTION_TYPE (arg2->type_enum) || arg2->type_enum == PT_TYPE_EXPR_SET);
	  /* convert this value to a multiset */
	  node = parser_new_node (parser, PT_FUNCTION);
	  if (node == NULL)
	    {
	      PT_ERRORm (parser, expr, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_OUT_OF_MEMORY);
	      return NULL;
	    }
	  node->info.function.function_type = F_SET;
	  node->info.function.arg_list = arg2->info.value.data_value.set;
	  node->type_enum = arg2->type_enum;

	  arg2->info.value.data_value.set = NULL;
	  parser_free_tree (parser, arg2);
	  arg2 = node;

	  [[fallthrough]];

	case PT_FUNCTION:
	  list = arg2->info.function.arg_list;
	  list_start = &arg2->info.function.arg_list;
	  break;

	default:
	  return expr;
	}

      while (list != NULL)
	{
	  /* Skip nodes that already have been wrapped with PT_TO_ENUMERATION_VALUE expression or have the correct type
	   */
	  if ((list->node_type == PT_EXPR && list->info.expr.op == PT_TO_ENUMERATION_VALUE)
	      || (list->type_enum == PT_TYPE_ENUMERATION
		  && pt_is_same_enum_data_type (arg1->data_type, list->data_type)))
	    {
	      list_prev = list;
	      list = list->next;
	      continue;
	    }

	  save_next = list->next;
	  list->next = NULL;
	  node = pt_node_to_enumeration_expr (parser, arg1->data_type, list);
	  if (node == NULL)
	    {
	      return NULL;
	    }

	  node->next = save_next;
	  if (list_prev == NULL)
	    {
	      *list_start = node;
	    }
	  else
	    {
	      list_prev->next = node;
	    }
	  list_prev = node;
	  list = node->next;
	}
      if (arg2->data_type != NULL)
	{
	  parser_free_tree (parser, arg2->data_type);
	  arg2->data_type = NULL;
	}
      (void) pt_add_type_to_set (parser, arg2->info.function.arg_list, &arg2->data_type);
      break;

    default:
      break;
    }

  expr->info.expr.arg1 = arg1;
  expr->info.expr.arg2 = arg2;

  return expr;
}

/*
 * pt_get_common_arg_type_of_width_bucket () -
 *      get the common type of args that should have the same types
 *      width_bucket (arg1, arg2, arg3, arg4);
 *              arg2 and arg3 should be the same type
 *  return:
 *  parser(in):
 *  node(in):
 */
static PT_TYPE_ENUM
pt_get_common_arg_type_of_width_bucket (PARSER_CONTEXT * parser, PT_NODE * node)
{
  PT_TYPE_ENUM common_type = PT_TYPE_NONE;
  PT_NODE *arg1 = NULL;
  PT_NODE *arg2 = NULL;
  PT_NODE *arg3 = NULL;
  PT_NODE *between, *between_ge_lt;

  assert (node != NULL && node->node_type == PT_EXPR && node->info.expr.op == PT_WIDTH_BUCKET);

  arg1 = node->info.expr.arg1;
  assert (arg1 != NULL);

  between = node->info.expr.arg2;
  assert (between != NULL);
  if (between->node_type != PT_EXPR || between->info.expr.op != PT_BETWEEN)
    {
      return PT_TYPE_NONE;
    }

  between_ge_lt = between->info.expr.arg2;
  assert (between_ge_lt != NULL);
  if (between_ge_lt->node_type != PT_EXPR || between_ge_lt->info.expr.op != PT_BETWEEN_GE_LT)
    {
      return PT_TYPE_NONE;
    }

  arg2 = between_ge_lt->info.expr.arg1;
  arg3 = between_ge_lt->info.expr.arg2;
  if (arg2 == NULL || arg3 == NULL)
    {
      return PT_TYPE_NONE;
    }

  /* get the common type for arg2 and arg3 */
  common_type = pt_common_type (arg2->type_enum, arg3->type_enum);
  if (common_type == PT_TYPE_NONE)
    {
      /* if no common type for arg2 and arg3, try arg1_type */
      common_type = arg1->type_enum;
    }

  return common_type;
}

/*
 * pt_is_const_foldable_width_bucket () - check whether width_bucket function
 *                                        is constant foldable or not.
 *  return: true/false
 *  parser(in):
 *  expr(in):
 */
static bool
pt_is_const_foldable_width_bucket (PARSER_CONTEXT * parser, PT_NODE * expr)
{
  PT_NODE *opd1 = NULL, *opd2 = NULL, *opd3 = NULL;
  PT_NODE *between_ge_lt = NULL;
  PT_NODE *between_ge_lt_arg1 = NULL, *between_ge_lt_arg2 = NULL;

  assert (expr->info.expr.op == PT_WIDTH_BUCKET);

  opd1 = expr->info.expr.arg1;
  opd2 = expr->info.expr.arg2;
  opd3 = expr->info.expr.arg3;
  assert (opd1 != NULL && opd2 != NULL && opd3 != NULL && opd2->node_type == PT_EXPR
	  && opd2->info.expr.op == PT_BETWEEN);

  if (opd1->node_type == PT_VALUE && opd3->node_type == PT_VALUE)
    {
      between_ge_lt = opd2->info.expr.arg2;
      assert (between_ge_lt != NULL && between_ge_lt->node_type == PT_EXPR
	      && between_ge_lt->info.expr.op == PT_BETWEEN_GE_LT);

      between_ge_lt_arg1 = between_ge_lt->info.expr.arg1;
      assert (between_ge_lt_arg1 != NULL);

      if (between_ge_lt_arg1->node_type == PT_VALUE)
	{
	  between_ge_lt_arg2 = between_ge_lt->info.expr.arg2;
	  assert (between_ge_lt_arg2 != NULL);

	  if (between_ge_lt_arg2->node_type == PT_VALUE)
	    {
	      return true;
	    }
	}
    }

  return false;
}

/*
 * pt_wrap_type_for_collation () - Determines the string type (VARCHAR)
 *	    to be used for wrap with cast or set as expected domain
 *	    onto a "TYPE_MAYBE" argument node. It also determines the
 *	    collection type to use if common argument type is collection.
 *
 *  return: common type to use when wrapping with cast or setting expected
 *	    domain. If 'wrap_type_collection' is needed, this is the type
 *	    of collection component.
 *
 *  arg1(in):
 *  arg2(in):
 *  arg3(in):
 *  wrap_type_collection(out): collection type to use
 *
 *  Note: 
 */
static PT_TYPE_ENUM
pt_wrap_type_for_collation (const PT_NODE * arg1, const PT_NODE * arg2, const PT_NODE * arg3,
			    PT_TYPE_ENUM * wrap_type_collection)
{
  PT_TYPE_ENUM arg1_type = PT_TYPE_NONE, arg2_type = PT_TYPE_NONE, arg3_type = PT_TYPE_NONE;

  if (arg1)
    {
      arg1_type = arg1->type_enum;
    }

  if (arg2)
    {
      arg2_type = arg2->type_enum;
    }

  if (arg3)
    {
      arg3_type = arg3->type_enum;
    }

  if (wrap_type_collection != NULL)
    {
      *wrap_type_collection = PT_TYPE_NONE;
    }

  if (wrap_type_collection != NULL)
    {
      const PT_NODE *arg_collection = NULL;
      assert (!PT_IS_COLLECTION_TYPE (arg3_type));

      if (PT_IS_COLLECTION_TYPE (arg1_type))
	{
	  *wrap_type_collection = arg1_type;
	  arg_collection = arg1;
	}
      else if (PT_IS_COLLECTION_TYPE (arg2_type))
	{
	  *wrap_type_collection = arg2_type;
	  arg_collection = arg2;
	}

      if (arg_collection != NULL && arg_collection->data_type != NULL)
	{
	  PT_NODE *dt;
	  dt = arg_collection->data_type;

	  /* check if wrap with cast is necessary */
	  while (dt != NULL)
	    {
	      if (PT_IS_CHAR_STRING_TYPE (dt->type_enum))
		{
		  return dt->type_enum;
		}
	      dt = dt->next;
	    }
	}
      else if (arg_collection != NULL && arg_collection->expected_domain != NULL)
	{
	  TP_DOMAIN *dom;

	  dom = arg_collection->expected_domain->setdomain;
	  while (dom != NULL)
	    {
	      if (TP_IS_CHAR_TYPE (TP_DOMAIN_TYPE (dom)))
		{
		  return pt_db_to_type_enum (TP_DOMAIN_TYPE (dom));
		}
	    }
	}
    }

  return PT_TYPE_VARCHAR;
}

/*
 * pt_fix_arguments_collation_flag () - checks an expression node having
 *	      arguments inner-expression of PT_CAST and clears their collation
 *	      flag if expression's signature allows it.
 *
 *  return:
 *  expr(in):
 *
 * Note : When doing walk tree, the collation inference may wrap with cast
 *	  the result of expression using TP_DOMAIN_COLL_ENFORCE flag (when the
 *        collations of arguments can infer a common collation, but the type
 *	  cannot be strictly determined).
 *	  If such expression result is argument in an upper-level expression,
 *	  we atttempt promoting the cast domain to a normal one
 *	  (TP_DOMAIN_COLL_NORMAL).
 *	  Collation flag promoting is required for expressions which allow
 *	  only string type for a certain argument.
 *	  LOWER (? + col)   -> the argument of LOWER has the same type as
 *	  'col', and is CAST (? + col as type with TP_DOMAIN_COLL_ENFORCE)
 *	  This function, changes the CAST to a normal one.
 */
static void
pt_fix_arguments_collation_flag (PT_NODE * expr)
{
  EXPRESSION_DEFINITION def;
  int i;
  PT_TYPE_ENUM arg1_sig_type = PT_TYPE_NONE, arg2_sig_type = PT_TYPE_NONE, arg3_sig_type = PT_TYPE_NONE;
  PT_NODE *arg;

  assert (expr->node_type == PT_EXPR);

  if ((expr->info.expr.arg1 == NULL || expr->info.expr.arg1->node_type != PT_EXPR
       || expr->info.expr.arg1->info.expr.op != PT_CAST)
      && (expr->info.expr.arg2 == NULL || expr->info.expr.arg2->node_type != PT_EXPR
	  || expr->info.expr.arg2->info.expr.op != PT_CAST)
      && (expr->info.expr.arg3 == NULL || expr->info.expr.arg3->node_type != PT_EXPR
	  || expr->info.expr.arg3->info.expr.op != PT_CAST))
    {
      return;
    }

  if (!pt_get_expression_definition (expr->info.expr.op, &def))
    {
      return;
    }

  /* for each argument, determine a common type between signatures : if all signatures allows only data types having
   * collation, we can promote the collation flag, if not - the signature type (argx_sig_type) is set to TYPE_NULL, and
   * the collation flag is not promoted */
  for (i = 0; i < def.overloads_count; i++)
    {
      PT_TYPE_ENUM arg_curr_sig_type;

      if (expr->info.expr.arg1 != NULL)
	{
	  arg_curr_sig_type = pt_get_equivalent_type (def.overloads[i].arg1_type, expr->info.expr.arg1->type_enum);

	  if (arg1_sig_type == PT_TYPE_NONE)
	    {
	      arg1_sig_type = arg_curr_sig_type;
	    }
	  else if (!PT_HAS_COLLATION (arg_curr_sig_type))
	    {
	      arg1_sig_type = PT_TYPE_NULL;
	    }
	}

      if (expr->info.expr.arg2 != NULL)
	{
	  arg_curr_sig_type = pt_get_equivalent_type (def.overloads[i].arg2_type, expr->info.expr.arg2->type_enum);

	  if (arg2_sig_type == PT_TYPE_NONE)
	    {
	      arg2_sig_type = arg_curr_sig_type;
	    }
	  else if (!PT_HAS_COLLATION (arg_curr_sig_type))
	    {
	      arg2_sig_type = PT_TYPE_NULL;
	    }
	}

      if (expr->info.expr.arg3 != NULL)
	{
	  arg_curr_sig_type = pt_get_equivalent_type (def.overloads[i].arg3_type, expr->info.expr.arg3->type_enum);


	  if (arg3_sig_type == PT_TYPE_NONE)
	    {
	      arg3_sig_type = arg_curr_sig_type;
	    }
	  else if (!PT_HAS_COLLATION (arg_curr_sig_type))
	    {
	      arg3_sig_type = PT_TYPE_NULL;
	    }
	}
    }

  if (PT_HAS_COLLATION (arg1_sig_type) && expr->info.expr.arg1 != NULL)
    {
      arg = expr->info.expr.arg1;

      if (arg->node_type == PT_EXPR && arg->info.expr.op == PT_CAST && PT_HAS_COLLATION (arg->type_enum))
	{
	  if (arg->data_type != NULL && arg->data_type->info.data_type.collation_flag == TP_DOMAIN_COLL_ENFORCE)
	    {
	      arg->data_type->info.data_type.collation_flag = TP_DOMAIN_COLL_NORMAL;
	    }

	  if (arg->info.expr.cast_type != NULL
	      && arg->info.expr.cast_type->info.data_type.collation_flag == TP_DOMAIN_COLL_ENFORCE)
	    {
	      arg->info.expr.cast_type->info.data_type.collation_flag = TP_DOMAIN_COLL_NORMAL;
	    }
	}
    }

  if (PT_HAS_COLLATION (arg2_sig_type) && expr->info.expr.arg2 != NULL)
    {
      arg = expr->info.expr.arg2;

      if (arg->node_type == PT_EXPR && arg->info.expr.op == PT_CAST && PT_HAS_COLLATION (arg->type_enum))
	{
	  if (arg->data_type != NULL && arg->data_type->info.data_type.collation_flag == TP_DOMAIN_COLL_ENFORCE)
	    {
	      arg->data_type->info.data_type.collation_flag = TP_DOMAIN_COLL_NORMAL;
	    }

	  if (arg->info.expr.cast_type != NULL
	      && arg->info.expr.cast_type->info.data_type.collation_flag == TP_DOMAIN_COLL_ENFORCE)
	    {
	      arg->info.expr.cast_type->info.data_type.collation_flag = TP_DOMAIN_COLL_NORMAL;
	    }
	}
    }

  if (PT_HAS_COLLATION (arg3_sig_type) && expr->info.expr.arg3 != NULL)
    {
      arg = expr->info.expr.arg3;

      if (arg->node_type == PT_EXPR && arg->info.expr.op == PT_CAST && PT_HAS_COLLATION (arg->type_enum))
	{
	  if (arg->data_type != NULL && arg->data_type->info.data_type.collation_flag == TP_DOMAIN_COLL_ENFORCE)
	    {
	      arg->data_type->info.data_type.collation_flag = TP_DOMAIN_COLL_NORMAL;
	    }

	  if (arg->info.expr.cast_type != NULL
	      && arg->info.expr.cast_type->info.data_type.collation_flag == TP_DOMAIN_COLL_ENFORCE)
	    {
	      arg->info.expr.cast_type->info.data_type.collation_flag = TP_DOMAIN_COLL_NORMAL;
	    }
	}
    }
}

/* pt_hv_consistent_data_type_with_domain - update data type of HOST_VAR node
 *					    to be the same with expected domain
 *					    If data_type is not present, no
 *					    change is made.
 *  return: void
 *  node (in/out) :
 */
static void
pt_hv_consistent_data_type_with_domain (PARSER_CONTEXT * parser, PT_NODE * node)
{
  PT_NODE *p = NULL;

  assert (node != NULL);
  assert (node->expected_domain != NULL || pt_has_error (parser));

  if (node->node_type != PT_HOST_VAR)
    {
      return;
    }

  pt_update_host_var_data_type (parser, node);

  for (p = node->or_next; p != NULL; p = p->or_next)
    {
      pt_update_host_var_data_type (parser, p);
    }
}

/* pt_update_host_var_data_type - update data type of HOST_VAR node
 *                                to be the same with expected domain
 *                                If data_type is not present, no
 *                                change is made.
 *  return: void
 *  hv_node (in/out) :
 */
static void
pt_update_host_var_data_type (PARSER_CONTEXT * parser, PT_NODE * hv_node)
{
  PT_NODE *dt;
  TP_DOMAIN *dom;

  if (hv_node->node_type != PT_HOST_VAR || hv_node->data_type == NULL || hv_node->expected_domain == NULL)
    {
      return;
    }

  dt = hv_node->data_type;
  dom = hv_node->expected_domain;

  if (PT_IS_CHAR_STRING_TYPE (dt->type_enum) && TP_IS_CHAR_TYPE (TP_DOMAIN_TYPE (dom)))
    {
      dt->info.data_type.collation_id = dom->collation_id;
      dt->info.data_type.units = dom->codeset;
      dt->info.data_type.collation_flag = dom->collation_flag;
    }
  else if (dt->type_enum != pt_db_to_type_enum (TP_DOMAIN_TYPE (dom))
	   || (dt->type_enum == PT_TYPE_NUMERIC
	       && (dt->info.data_type.precision != dom->precision || dt->info.data_type.dec_precision != dom->scale)))
    {
      parser_free_node (parser, hv_node->data_type);
      hv_node->data_type = pt_domain_to_data_type (parser, dom);
      if (TP_IS_SET_TYPE (TP_DOMAIN_TYPE (dom)))
	{
	  /* a collection data type lists only its elements, the collection type is the node's */
	  hv_node->type_enum = pt_db_to_type_enum (TP_DOMAIN_TYPE (dom));
	}
    }
}

static bool
pt_cast_needs_wrap_for_collation (PT_NODE * node, const INTL_CODESET codeset)
{
  assert (node != NULL);
  assert (node->node_type == PT_EXPR);
  assert (node->info.expr.op == PT_CAST);

  if (node->info.expr.arg1 != NULL && node->info.expr.arg1->data_type != NULL && node->info.expr.cast_type != NULL
      && PT_HAS_COLLATION (node->info.expr.arg1->type_enum) && PT_HAS_COLLATION (node->info.expr.cast_type->type_enum)
      && node->info.expr.arg1->data_type->info.data_type.units != node->info.expr.cast_type->info.data_type.units
      && node->info.expr.cast_type->info.data_type.units != codeset)
    {
      return true;
    }

  return false;
}

//
// pt_to_variable_size_type () - convert fixed size types to the equivalent variable size types
//
// return         : if input type can have variable size, it returns the variable size. otherwise, returns input type
// type_enum (in) : any type
//
PT_TYPE_ENUM
pt_to_variable_size_type (PT_TYPE_ENUM type_enum)
{
  switch (type_enum)
    {
    case PT_TYPE_CHAR:
      return PT_TYPE_VARCHAR;
    case PT_TYPE_BIT:
      return PT_TYPE_VARBIT;
    default:
      return type_enum;
    }
}
